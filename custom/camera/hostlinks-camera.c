/* SPDX-License-Identifier: MIT */
/*
 * Native Camera2 (NDK) host bridge for iDroid's guest camera provider.
 *
 * Handles camera.sock modes 5/6/7 (back/ultra-wide/front NV12 preview+still),
 * mode 10 (negotiated zoom ratio), and emits the lens inventory JSON consumed
 * by `fwprep camera`. It intentionally leaves the hardware AVC encoder path
 * (mode 8) unsupported so iOS can fall back to its software encoder.
 */
#include "hostlinks.h"

#include <camera/NdkCameraCaptureSession.h>
#include <camera/NdkCameraDevice.h>
#include <camera/NdkCameraError.h>
#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraMetadata.h>
#include <camera/NdkCameraMetadataTags.h>
#include <camera/NdkCaptureRequest.h>
#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MAX_CAMERAS 16
#define MAX_SIZES 96
#define CAMERA_MAGIC_STREAM 0

static void ensure_binder_pool(unsigned threads) {
  void *h = dlopen("libbinder_ndk.so", RTLD_NOW | RTLD_GLOBAL);
  if (!h) h = dlopen("/system/lib64/libbinder_ndk.so", RTLD_NOW | RTLD_GLOBAL);
  if (!h) return;
  void (*set_max)(unsigned int) = dlsym(h, "ABinderProcess_setThreadPoolMaxThreadCount");
  void (*start)(void) = dlsym(h, "ABinderProcess_startThreadPool");
  if (set_max) set_max(threads);
  if (start) start();
}

struct SizeWH {
  int w, h;
};

struct CameraInfo {
  char id[32];
  int front;
  int has_wide_zoom;
  float zoom_min, zoom_max;
  int has_flash;
  int orientation;
  int burst;
  int ae_auto_flash;
  int ae_always_flash;
  float phys_w_mm, phys_h_mm;
  float focal, aperture, min_focus;
  struct SizeWH yuv[MAX_SIZES];
  int yuv_count;
  int preview_w, preview_h;
  int still_w, still_h;
};

struct CameraEnum {
  struct CameraInfo list[MAX_CAMERAS];
  int count;
  int front_idx, back_idx, wide_idx;
};

static int get_u8(const ACameraMetadata *m, uint32_t tag, const uint8_t **out, uint32_t *count) {
  ACameraMetadata_const_entry e;
  if (ACameraMetadata_getConstEntry(m, tag, &e) != ACAMERA_OK) return 0;
  if (out) *out = e.data.u8;
  if (count) *count = e.count;
  return 1;
}

static int get_i32(const ACameraMetadata *m, uint32_t tag, const int32_t **out, uint32_t *count) {
  ACameraMetadata_const_entry e;
  if (ACameraMetadata_getConstEntry(m, tag, &e) != ACAMERA_OK) return 0;
  if (out) *out = e.data.i32;
  if (count) *count = e.count;
  return 1;
}

static int get_f32(const ACameraMetadata *m, uint32_t tag, const float **out, uint32_t *count) {
  ACameraMetadata_const_entry e;
  if (ACameraMetadata_getConstEntry(m, tag, &e) != ACAMERA_OK) return 0;
  if (out) *out = e.data.f;
  if (count) *count = e.count;
  return 1;
}

static int has_size(const struct CameraInfo *c, int w, int h) {
  for (int i = 0; i < c->yuv_count; i++) {
    if (c->yuv[i].w == w && c->yuv[i].h == h) return 1;
  }
  return 0;
}

static int select_size_best(const struct CameraInfo *c, int max_long, int max_short,
                            int *out_w, int *out_h) {
  int best_idx = -1;
  long best_usable = 0, best_area = 0;
  for (int i = 0; i < c->yuv_count; i++) {
    int w = c->yuv[i].w, h = c->yuv[i].h;
    if (((w | h) & 1) != 0) continue;
    long long_side = w > h ? w : h;
    long short_side = w > h ? h : w;
    if (long_side > max_long || short_side > max_short) continue;
    long a = (long)w * h;
    long usable = (long)long_side < short_side * 4 / 3 ? (long)long_side : short_side * 4 / 3;
    long usable2 = (long)short_side < long_side * 3 / 4 ? short_side : long_side * 3 / 4;
    long u = usable * usable2;
    if (best_idx < 0 || u > best_usable || (u == best_usable && a < best_area)) {
      best_idx = i;
      best_usable = u;
      best_area = a;
    }
  }
  if (best_idx < 0) return 0;
  *out_w = c->yuv[best_idx].w;
  *out_h = c->yuv[best_idx].h;
  return 1;
}

static int memory_constrained(void) {
  FILE *f = fopen("/proc/meminfo", "r");
  if (!f) return 0;
  char line[256];
  long long kb = 0;
  while (fgets(line, sizeof line, f)) {
    if (sscanf(line, "MemTotal: %lld kB", &kb) == 1) break;
  }
  fclose(f);
  return kb > 0 && kb <= 9LL * 1024 * 1024;
}

static void load_camera_info(ACameraManager *manager, const char *id, struct CameraInfo *c) {
  memset(c, 0, sizeof *c);
  snprintf(c->id, sizeof c->id, "%s", id);
  c->zoom_min = c->zoom_max = 1.0f;
  c->focal = 0.0f;
  c->aperture = 0.0f;
  ACameraMetadata *m = NULL;
  if (ACameraManager_getCameraCharacteristics(manager, id, &m) != ACAMERA_OK || !m) return;
  const uint8_t *u8;
  uint32_t count;
  const int32_t *i32;
  const float *f32;
  if (get_u8(m, ACAMERA_LENS_FACING, &u8, &count) && count >= 1) {
    c->front = u8[0] == ACAMERA_LENS_FACING_FRONT;
  }
  if (get_u8(m, ACAMERA_FLASH_INFO_AVAILABLE, &u8, &count) && count >= 1) {
    c->has_flash = u8[0] != 0;
  }
  if (get_i32(m, ACAMERA_SENSOR_ORIENTATION, &i32, &count) && count >= 1) {
    c->orientation = i32[0];
  }
  if (get_f32(m, ACAMERA_SENSOR_INFO_PHYSICAL_SIZE, &f32, &count) && count >= 2) {
    c->phys_w_mm = f32[0];
    c->phys_h_mm = f32[1];
  }
  if (get_f32(m, ACAMERA_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, &f32, &count) && count >= 1) {
    c->focal = f32[0];
  }
  if (get_f32(m, ACAMERA_LENS_INFO_AVAILABLE_APERTURES, &f32, &count) && count >= 1) {
    c->aperture = f32[0];
  }
  if (get_f32(m, ACAMERA_LENS_INFO_MINIMUM_FOCUS_DISTANCE, &f32, &count) && count >= 1) {
    c->min_focus = f32[0];
  }
  if (get_f32(m, ACAMERA_CONTROL_ZOOM_RATIO_RANGE, &f32, &count) && count >= 2) {
    c->zoom_min = f32[0];
    c->zoom_max = f32[1];
    if (c->zoom_min < 0.95f && c->zoom_max >= c->zoom_min && c->zoom_max > 0.0f) {
      c->has_wide_zoom = 1;
    }
  }
  if (get_u8(m, ACAMERA_CONTROL_AE_AVAILABLE_MODES, &u8, &count)) {
    for (uint32_t i = 0; i < count; i++) {
      if (u8[i] == 2) c->ae_auto_flash = 1;
      if (u8[i] == 3) c->ae_always_flash = 1;
    }
  }
  if (get_u8(m, ACAMERA_REQUEST_AVAILABLE_CAPABILITIES, &u8, &count)) {
    for (uint32_t i = 0; i < count; i++) {
      if (u8[i] == ACAMERA_REQUEST_AVAILABLE_CAPABILITIES_BURST_CAPTURE) c->burst = 1;
    }
  }
  if (get_i32(m, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, &i32, &count)) {
    for (uint32_t i = 0; i + 3 < count; i += 4) {
      int32_t fmt = i32[i], w = i32[i + 1], h = i32[i + 2], input = i32[i + 3];
      if (fmt != AIMAGE_FORMAT_YUV_420_888 || input != ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT)
        continue;
      if (w <= 0 || h <= 0 || w > 4096 || h > 3072 || ((w | h) & 1) != 0) continue;
      int dup = 0;
      for (int k = 0; k < c->yuv_count; k++) {
        if (c->yuv[k].w == w && c->yuv[k].h == h) {
          dup = 1;
          break;
        }
      }
      if (!dup && c->yuv_count < MAX_SIZES) {
        c->yuv[c->yuv_count].w = w;
        c->yuv[c->yuv_count].h = h;
        c->yuv_count++;
      }
    }
  }
  ACameraMetadata_free(m);

  int constrained = memory_constrained();
  int pw = 0, ph = 0;
  if (!constrained && has_size(c, 1920, 1440)) {
    pw = 1920;
    ph = 1440;
  } else if (!select_size_best(c, 1920, 1080, &pw, &ph)) {
    if (!select_size_best(c, 4096, 3072, &pw, &ph)) {
      if (c->yuv_count > 0) {
        pw = c->yuv[0].w;
        ph = c->yuv[0].h;
      }
    }
  }
  c->preview_w = pw;
  c->preview_h = ph;
  int sw = pw, sh = ph;
  if (!constrained && c->burst) {
    int bw = 0, bh = 0;
    if (select_size_best(c, 4096, 3072, &bw, &bh)) {
      sw = bw;
      sh = bh;
    }
  }
  c->still_w = sw;
  c->still_h = sh;
}

static int enumerate_cameras(ACameraManager *manager, struct CameraEnum *out) {
  memset(out, 0, sizeof *out);
  out->front_idx = out->back_idx = out->wide_idx = -1;
  ACameraIdList *ids = NULL;
  if (ACameraManager_getCameraIdList(manager, &ids) != ACAMERA_OK || !ids) return 0;
  for (int i = 0; i < ids->numCameras && out->count < MAX_CAMERAS; i++) {
    struct CameraInfo c;
    load_camera_info(manager, ids->cameraIds[i], &c);
    if (c.yuv_count == 0 || c.preview_w <= 0) continue;
    int idx = out->count++;
    out->list[idx] = c;
    if (c.front) {
      if (out->front_idx < 0) out->front_idx = idx;
    } else {
      if (out->back_idx < 0) out->back_idx = idx;
      if (out->wide_idx < 0 && c.has_wide_zoom) out->wide_idx = idx;
    }
  }
  ACameraManager_deleteCameraIdList(ids);
  return out->count;
}

/* ---------- per-stream session ---------- */

struct FrameSlot {
  uint8_t *data;
  size_t cap;
};

struct StillNode {
  uint8_t *data;
  size_t len;
  struct StillNode *next;
};

struct CameraStream {
  int fd;
  int mode;
  struct CameraInfo info;
  float base_zoom;
  float current_zoom;
  int front;
  int rotate180;
  ACameraManager *manager;
  ACameraDevice *device;
  ACameraCaptureSession *session;
  AImageReader *preview_reader;
  AImageReader *still_reader;
  ANativeWindow *preview_window;
  ANativeWindow *still_window;
  ACaptureSessionOutputContainer *outputs;
  ACaptureSessionOutput *preview_output;
  ACaptureSessionOutput *still_output;
  ACameraOutputTarget *preview_target;
  ACameraOutputTarget *still_target;

  ACameraCaptureSession_stateCallbacks session_cb;
  ACameraDevice_StateCallbacks device_cb;

  pthread_mutex_t lock;
  pthread_cond_t cond;
  int session_ready;
  int session_closed;
  int camera_error;

  pthread_mutex_t api_lock;
  pthread_mutex_t q_lock;
  pthread_cond_t q_cond;
  int q_stop;
  int socket_dead;
  struct FrameSlot preview_free[2];
  struct FrameSlot preview_pending;
  int has_preview;
  struct StillNode *still_head, *still_tail;
  pthread_t sender;
  int sender_started;
  pthread_t poller;
  int poller_started;
  atomic_int frames_sent;

  int64_t pending_still_ts;
  int have_still_ts;
};

static void free_control_stream(struct CameraStream *s);
static struct CameraStream *g_active_stream = NULL;
static pthread_mutex_t g_active_lock = PTHREAD_MUTEX_INITIALIZER;

static int64_t mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int send_frame(int fd, const uint8_t *data, size_t len) {
  const uint8_t *p = data;
  size_t off = 0;
  while (off < len && !hl_stop) {
    ssize_t n = send(fd, p + off, len - off, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return -1;
    off += (size_t)n;
  }
  return off == len ? 0 : -1;
}

static void *sender_thread(void *arg) {
  struct CameraStream *s = arg;
  for (;;) {
    struct StillNode *still = NULL;
    struct FrameSlot preview = {0};
    int have_preview = 0;
    pthread_mutex_lock(&s->q_lock);
    while (!s->q_stop && !s->still_head && !s->has_preview) {
      pthread_cond_wait(&s->q_cond, &s->q_lock);
    }
    if (s->q_stop && !s->still_head && !s->has_preview) {
      pthread_mutex_unlock(&s->q_lock);
      break;
    }
    if (s->still_head) {
      still = s->still_head;
      s->still_head = still->next;
      if (!s->still_head) s->still_tail = NULL;
    } else if (s->has_preview) {
      preview = s->preview_pending;
      memset(&s->preview_pending, 0, sizeof s->preview_pending);
      s->has_preview = 0;
      have_preview = 1;
    }
    pthread_mutex_unlock(&s->q_lock);

    int rc = 0;
    if (still) {
      rc = send_frame(s->fd, still->data, still->len);
      free(still->data);
      free(still);
    } else if (have_preview) {
      rc = send_frame(s->fd, preview.data, preview.cap);
      pthread_mutex_lock(&s->q_lock);
      if (!s->preview_free[0].data) s->preview_free[0] = preview;
      else if (!s->preview_free[1].data) s->preview_free[1] = preview;
      else free(preview.data);
      pthread_mutex_unlock(&s->q_lock);
    }
    if (rc != 0) {
      pthread_mutex_lock(&s->q_lock);
      s->socket_dead = 1;
      pthread_cond_broadcast(&s->q_cond);
      pthread_mutex_unlock(&s->q_lock);
      break;
    }
    atomic_fetch_add(&s->frames_sent, 1);
  }
  return NULL;
}

static size_t nv12_size(int w, int h) {
  return (size_t)w * (size_t)h * 3 / 2;
}

static int convert_image(AImage *image, uint8_t *out, int tag, int64_t *ts_out, int rotate180) {
  int32_t w = 0, h = 0;
  if (AImage_getWidth(image, &w) != AMEDIA_OK || AImage_getHeight(image, &h) != AMEDIA_OK) return -1;
  uint8_t *y = NULL, *u = NULL, *v = NULL;
  int ylen = 0, ulen = 0, vlen = 0;
  if (AImage_getPlaneData(image, 0, &y, &ylen) != AMEDIA_OK ||
      AImage_getPlaneData(image, 1, &u, &ulen) != AMEDIA_OK ||
      AImage_getPlaneData(image, 2, &v, &vlen) != AMEDIA_OK)
    return -1;
  int32_t yr = 0, ur = 0, vr = 0, yp = 0, up = 0, vp = 0;
  if (AImage_getPlaneRowStride(image, 0, &yr) != AMEDIA_OK ||
      AImage_getPlaneRowStride(image, 1, &ur) != AMEDIA_OK ||
      AImage_getPlaneRowStride(image, 2, &vr) != AMEDIA_OK ||
      AImage_getPlanePixelStride(image, 0, &yp) != AMEDIA_OK ||
      AImage_getPlanePixelStride(image, 1, &up) != AMEDIA_OK ||
      AImage_getPlanePixelStride(image, 2, &vp) != AMEDIA_OK)
    return -1;
  (void)yp;
  int64_t ts = 0;
  AImage_getTimestamp(image, &ts);
  if (ts <= 0) ts = mono_ns();
  if (ts_out) *ts_out = ts;
  out[0] = (uint8_t)tag;
  hl_wr64(out + 1, (uint64_t)ts);
  uint8_t *dst = out + 9;
  /* Y plane */
  if (!rotate180) {
    if (yr == w) {
      memcpy(dst, y, (size_t)w * (size_t)h);
    } else {
      for (int row = 0; row < h; row++) {
        memcpy(dst + (size_t)row * (size_t)w, y + (size_t)row * (size_t)yr, (size_t)w);
      }
    }
  } else {
    for (int row = 0; row < h; row++) {
      const uint8_t *src = y + (size_t)row * (size_t)yr;
      uint8_t *dp = dst + (size_t)(h - 1 - row) * (size_t)w;
      for (int x = 0; x < w; x++) dp[w - 1 - x] = src[x];
    }
  }
  /* Interleaved CbCr (NV12) after the Y plane */
  uint8_t *uv = dst + (size_t)w * (size_t)h;
  int cw = w / 2, ch = h / 2;
  for (int row = 0; row < ch; row++) {
    const uint8_t *urp = u + (size_t)row * (size_t)ur;
    const uint8_t *vrp = v + (size_t)row * (size_t)vr;
    int out_row = rotate180 ? (ch - 1 - row) : row;
    uint8_t *dp = uv + (size_t)out_row * (size_t)w;
    for (int x = 0; x < cw; x++) {
      int ox = rotate180 ? (cw - 1 - x) : x;
      dp[ox * 2] = urp[(size_t)x * (size_t)up];
      dp[ox * 2 + 1] = vrp[(size_t)x * (size_t)vp];
    }
  }
  return 0;
}

static void enqueue_still(struct CameraStream *s, uint8_t *data, size_t len) {
  struct StillNode *n = malloc(sizeof *n);
  if (!n) {
    free(data);
    return;
  }
  n->data = data;
  n->len = len;
  n->next = NULL;
  pthread_mutex_lock(&s->q_lock);
  if (!s->q_stop) {
    if (s->still_tail) s->still_tail->next = n;
    else s->still_head = n;
    s->still_tail = n;
    pthread_cond_broadcast(&s->q_cond);
  } else {
    free(data);
    free(n);
  }
  pthread_mutex_unlock(&s->q_lock);
}

static void enqueue_preview(struct CameraStream *s, uint8_t *data, size_t len) {
  struct FrameSlot slot = {data, len};
  pthread_mutex_lock(&s->q_lock);
  if (s->q_stop) {
    if (!s->preview_free[0].data) s->preview_free[0] = slot;
    else if (!s->preview_free[1].data) s->preview_free[1] = slot;
    else free(data);
    pthread_mutex_unlock(&s->q_lock);
    return;
  }
  if (s->has_preview) {
    struct FrameSlot old = s->preview_pending;
    if (!s->preview_free[0].data) s->preview_free[0] = old;
    else if (!s->preview_free[1].data) s->preview_free[1] = old;
    else free(old.data);
  }
  s->preview_pending = slot;
  s->has_preview = 1;
  pthread_cond_broadcast(&s->q_cond);
  pthread_mutex_unlock(&s->q_lock);
}

static uint8_t *take_preview_buffer(struct CameraStream *s);
static void process_preview_image(struct CameraStream *s, AImage *image) {
  size_t need = 9 + nv12_size(s->info.preview_w, s->info.preview_h);
  int is_still = 0;
  if (!s->still_reader) {
    int64_t ts = 0;
    AImage_getTimestamp(image, &ts);
    pthread_mutex_lock(&s->lock);
    if (s->have_still_ts && ts == s->pending_still_ts) {
      s->have_still_ts = 0;
      is_still = 1;
    }
    pthread_mutex_unlock(&s->lock);
  }
  uint8_t *buf = is_still ? malloc(need) : take_preview_buffer(s);
  if (buf && convert_image(image, buf, is_still ? 1 : 0, NULL, s->rotate180) == 0) {
    if (is_still) enqueue_still(s, buf, need);
    else enqueue_preview(s, buf, need);
  } else {
    free(buf);
  }
}

static void *image_poller(void *arg) {
  struct CameraStream *s = arg;
  for (;;) {
    pthread_mutex_lock(&s->q_lock);
    int stop = s->q_stop;
    pthread_mutex_unlock(&s->q_lock);
    if (stop || hl_stop) break;
    int got = 0;
    if (s->preview_reader) {
      AImage *img = NULL;
      if (s->still_reader) {
        if (AImageReader_acquireLatestImage(s->preview_reader, &img) == AMEDIA_OK && img) {
          process_preview_image(s, img);
          AImage_delete(img);
          got = 1;
        }
      } else {
        for (int n = 0; n < 4; n++) {
          img = NULL;
          if (AImageReader_acquireNextImage(s->preview_reader, &img) != AMEDIA_OK || !img) break;
          process_preview_image(s, img);
          AImage_delete(img);
          got = 1;
        }
      }
    }
    if (s->still_reader) {
      AImage *img = NULL;
      if (AImageReader_acquireNextImage(s->still_reader, &img) == AMEDIA_OK && img) {
        size_t need = 9 + nv12_size(s->info.still_w, s->info.still_h);
        uint8_t *buf = malloc(need);
        if (buf && convert_image(img, buf, 1, NULL, s->rotate180) == 0) enqueue_still(s, buf, need);
        else free(buf);
        AImage_delete(img);
        got = 1;
      }
    }
    if (!got) usleep(4000);
  }
  return NULL;
}

static uint8_t *take_preview_buffer(struct CameraStream *s) {
  uint8_t *buf = NULL;
  pthread_mutex_lock(&s->q_lock);
  if (s->preview_free[0].data) {
    buf = s->preview_free[0].data;
    s->preview_free[0].data = NULL;
  } else if (s->preview_free[1].data) {
    buf = s->preview_free[1].data;
    s->preview_free[1].data = NULL;
  }
  pthread_mutex_unlock(&s->q_lock);
  return buf;
}

static void session_on_ready(void *context, ACameraCaptureSession *session) {
  (void)session;
  struct CameraStream *s = context;
  pthread_mutex_lock(&s->lock);
  s->session_ready = 1;
  pthread_cond_broadcast(&s->cond);
  pthread_mutex_unlock(&s->lock);
}

static void session_on_closed(void *context, ACameraCaptureSession *session) {
  (void)session;
  struct CameraStream *s = context;
  pthread_mutex_lock(&s->lock);
  s->session_closed = 1;
  pthread_cond_broadcast(&s->cond);
  pthread_mutex_unlock(&s->lock);
}

static void session_on_active(void *context, ACameraCaptureSession *session) {
  (void)context;
  (void)session;
}

static void device_on_disconnected(void *context, ACameraDevice *device) {
  (void)device;
  struct CameraStream *s = context;
  pthread_mutex_lock(&s->lock);
  s->camera_error = 1;
  pthread_cond_broadcast(&s->cond);
  pthread_mutex_unlock(&s->lock);
}

static void device_on_error(void *context, ACameraDevice *device, int error) {
  (void)device;
  fprintf(stderr, "camera: device error %d\n", error);
  struct CameraStream *s = context;
  pthread_mutex_lock(&s->lock);
  s->camera_error = 1;
  pthread_cond_broadcast(&s->cond);
  pthread_mutex_unlock(&s->lock);
}

static int make_preview_request(struct CameraStream *s, ACaptureRequest **out) {
  ACaptureRequest *req = NULL;
  if (ACameraDevice_createCaptureRequest(s->device, TEMPLATE_PREVIEW, &req) != ACAMERA_OK || !req)
    return -1;
  if (ACaptureRequest_addTarget(req, s->preview_target) != ACAMERA_OK) {
    ACaptureRequest_free(req);
    return -1;
  }
  if (s->current_zoom > 0.0f) {
    float z = s->current_zoom;
    ACaptureRequest_setEntry_float(req, ACAMERA_CONTROL_ZOOM_RATIO, 1, &z);
  }
  uint8_t ae_on = 1;
  ACaptureRequest_setEntry_u8(req, ACAMERA_CONTROL_AE_MODE, 1, &ae_on);
  *out = req;
  return 0;
}

static int set_repeating_locked(struct CameraStream *s) {
  ACaptureRequest *req = NULL;
  if (make_preview_request(s, &req) != 0) return -1;
  camera_status_t rc = ACameraCaptureSession_setRepeatingRequest(
      s->session, NULL, 1, &req, NULL);
  ACaptureRequest_free(req);
  return rc == ACAMERA_OK ? 0 : -1;
}

static void capture_on_started(void *context, ACameraCaptureSession *session,
                               const ACaptureRequest *request, int64_t timestamp) {
  (void)session;
  (void)request;
  struct CameraStream *s = context;
  if (!s || s->still_reader) return;
  pthread_mutex_lock(&s->lock);
  s->pending_still_ts = timestamp;
  s->have_still_ts = 1;
  pthread_mutex_unlock(&s->lock);
}

static void capture_on_failed(void *context, ACameraCaptureSession *session,
                              ACaptureRequest *request, ACameraCaptureFailure *failure) {
  (void)session;
  (void)request;
  (void)failure;
  struct CameraStream *s = context;
  if (s) {
    pthread_mutex_lock(&s->lock);
    s->have_still_ts = 0;
    pthread_mutex_unlock(&s->lock);
    fprintf(stderr, "camera: still capture failed\n");
  }
}

static void submit_still(struct CameraStream *s, int flash_mode) {
  pthread_mutex_lock(&s->api_lock);
  if (!s->session || !s->device) {
    pthread_mutex_unlock(&s->api_lock);
    return;
  }
  ACaptureRequest *req = NULL;
  if (ACameraDevice_createCaptureRequest(s->device, TEMPLATE_STILL_CAPTURE, &req) != ACAMERA_OK || !req) {
    pthread_mutex_unlock(&s->api_lock);
    return;
  }
  const ACameraOutputTarget *target = s->still_reader ? s->still_target : s->preview_target;
  ACaptureRequest_addTarget(req, target);
  uint8_t ae = 1;       /* ON */
  uint8_t flash = 0;    /* OFF */
  if (s->info.has_flash && !s->front) {
    if (flash_mode == 3) {
      if (s->info.ae_always_flash) ae = 3;   /* ON_ALWAYS_FLASH */
      else {
        ae = 1;
        flash = 1;  /* SINGLE */
      }
    } else if (flash_mode == 4) {
      if (s->info.ae_auto_flash) ae = 2;     /* ON_AUTO_FLASH */
    }
  }
  ACaptureRequest_setEntry_u8(req, ACAMERA_CONTROL_AE_MODE, 1, &ae);
  ACaptureRequest_setEntry_u8(req, ACAMERA_FLASH_MODE, 1, &flash);
  if (s->current_zoom > 0.0f) {
    float z = s->current_zoom;
    ACaptureRequest_setEntry_float(req, ACAMERA_CONTROL_ZOOM_RATIO, 1, &z);
  }
  ACameraCaptureSession_captureCallbacks cb;
  memset(&cb, 0, sizeof cb);
  cb.context = s;
  cb.onCaptureStarted = capture_on_started;
  cb.onCaptureFailed = capture_on_failed;
  int seq = 0;
  camera_status_t rc = ACameraCaptureSession_capture(s->session, &cb, 1, &req, &seq);
  ACaptureRequest_free(req);
  if (rc != ACAMERA_OK) {
    fprintf(stderr, "camera: still capture submit failed (%d)\n", (int)rc);
  }
  pthread_mutex_unlock(&s->api_lock);
}

static void apply_zoom(void *session_ptr, float guest_zoom) {
  struct CameraStream *s = session_ptr;
  if (!s || s->front || !isfinite(guest_zoom) || guest_zoom <= 0.0f) return;
  float base = s->base_zoom > 0.0f ? s->base_zoom : 1.0f;
  float target = base * guest_zoom;
  if (target < s->info.zoom_min) target = s->info.zoom_min;
  if (target > s->info.zoom_max) target = s->info.zoom_max;
  pthread_mutex_lock(&s->api_lock);
  if (s->session && s->device) {
    s->current_zoom = target;
    set_repeating_locked(s);
  }
  pthread_mutex_unlock(&s->api_lock);
}

static void cleanup_stream(struct CameraStream *s) {
  pthread_mutex_lock(&g_active_lock);
  if (g_active_stream == s) g_active_stream = NULL;
  pthread_mutex_unlock(&g_active_lock);

  pthread_mutex_lock(&s->q_lock);
  s->q_stop = 1;
  pthread_cond_broadcast(&s->q_cond);
  pthread_mutex_unlock(&s->q_lock);
  shutdown(s->fd, SHUT_RDWR);
  if (s->sender_started) pthread_join(s->sender, NULL);
  if (s->poller_started) pthread_join(s->poller, NULL);

  pthread_mutex_lock(&s->api_lock);
  if (s->session) {
    ACameraCaptureSession_stopRepeating(s->session);
    ACameraCaptureSession_close(s->session);
    s->session = NULL;
  }
  if (s->device) {
    ACameraDevice_close(s->device);
    s->device = NULL;
  }
  pthread_mutex_unlock(&s->api_lock);

  if (s->preview_reader) {
    AImageReader_delete(s->preview_reader);
    s->preview_reader = NULL;
  }
  if (s->still_reader) {
    AImageReader_delete(s->still_reader);
    s->still_reader = NULL;
  }
  if (s->preview_window) { ANativeWindow_release(s->preview_window); s->preview_window = NULL; }
  if (s->still_window) { ANativeWindow_release(s->still_window); s->still_window = NULL; }
  if (s->preview_window) { ANativeWindow_release(s->preview_window); s->preview_window = NULL; }
  if (s->still_window) { ANativeWindow_release(s->still_window); s->still_window = NULL; }
  if (s->outputs) {
    ACaptureSessionOutputContainer_free(s->outputs);
    s->outputs = NULL;
  }
  if (s->preview_output) {
    ACaptureSessionOutput_free(s->preview_output);
    s->preview_output = NULL;
  }
  if (s->still_output) {
    ACaptureSessionOutput_free(s->still_output);
    s->still_output = NULL;
  }
  if (s->preview_target) {
    ACameraOutputTarget_free(s->preview_target);
    s->preview_target = NULL;
  }
  if (s->still_target) {
    ACameraOutputTarget_free(s->still_target);
    s->still_target = NULL;
  }
  pthread_mutex_lock(&s->q_lock);
  free(s->preview_free[0].data);
  free(s->preview_free[1].data);
  free(s->preview_pending.data);
  while (s->still_head) {
    struct StillNode *n = s->still_head;
    s->still_head = n->next;
    free(n->data);
    free(n);
  }
  pthread_mutex_unlock(&s->q_lock);
  close(s->fd);
  if (s->manager) ACameraManager_delete(s->manager);
  pthread_mutex_destroy(&s->lock);
  pthread_cond_destroy(&s->cond);
  pthread_mutex_destroy(&s->api_lock);
  pthread_mutex_destroy(&s->q_lock);
  pthread_cond_destroy(&s->q_cond);
  free(s);
}

static int create_readers_and_session(struct CameraStream *s, int with_still) {
  s->outputs = NULL;
  s->preview_output = s->still_output = NULL;
  s->preview_target = s->still_target = NULL;
  if (AImageReader_newWithUsage(s->info.preview_w, s->info.preview_h, AIMAGE_FORMAT_YUV_420_888,
                                AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, 3,
                                &s->preview_reader) != AMEDIA_OK ||
      !s->preview_reader) {
    fprintf(stderr, "camera: preview reader failed\n");
    return -1;
  }
  AImageReader_getWindow(s->preview_reader, &s->preview_window);
  if (s->preview_window) ANativeWindow_acquire(s->preview_window);
  if (with_still) {
    if (AImageReader_newWithUsage(s->info.still_w, s->info.still_h, AIMAGE_FORMAT_YUV_420_888,
                                  AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, 2,
                                  &s->still_reader) != AMEDIA_OK ||
        !s->still_reader) {
      fprintf(stderr, "camera: still reader failed, using preview stream\n");
      with_still = 0;
      s->still_reader = NULL;
    } else {
      AImageReader_getWindow(s->still_reader, &s->still_window);
      if (s->still_window) ANativeWindow_acquire(s->still_window);

    }
  }
  if (ACaptureSessionOutputContainer_create(&s->outputs) != ACAMERA_OK) return -1;
  if (ACaptureSessionOutput_create(s->preview_window, &s->preview_output) != ACAMERA_OK) return -1;
  ACaptureSessionOutputContainer_add(s->outputs, s->preview_output);
  if (with_still) {
    if (ACaptureSessionOutput_create(s->still_window, &s->still_output) != ACAMERA_OK) return -1;
    ACaptureSessionOutputContainer_add(s->outputs, s->still_output);
  }
  if (ACameraOutputTarget_create(s->preview_window, &s->preview_target) != ACAMERA_OK) return -1;
  if (with_still) {
    if (ACameraOutputTarget_create(s->still_window, &s->still_target) != ACAMERA_OK) return -1;
  }
  pthread_mutex_lock(&s->lock);
  s->session_ready = 0;
  s->session_closed = 0;
  pthread_mutex_unlock(&s->lock);
  memset(&s->session_cb, 0, sizeof s->session_cb);
  s->session_cb.context = s;
  s->session_cb.onReady = session_on_ready;
  s->session_cb.onClosed = session_on_closed;
  s->session_cb.onActive = session_on_active;
  /* The NDK createCaptureSession call is synchronous: it returns once the
   * configured session is installed (the state callbacks only report later
   * ready/active/closed transitions). */
  camera_status_t rc = ACameraDevice_createCaptureSession(s->device, s->outputs, &s->session_cb, &s->session);
  if (rc != ACAMERA_OK || !s->session) {
    fprintf(stderr, "camera: createCaptureSession failed (%d)\n", (int)rc);
    s->session = NULL;
    return -1;
  }
  pthread_mutex_lock(&s->lock);
  s->session_ready = 1;
  pthread_mutex_unlock(&s->lock);
  return 0;
}

static void reset_session_resources(struct CameraStream *s) {
  if (s->session) {
    ACameraCaptureSession_close(s->session);
    s->session = NULL;
  }
  if (s->preview_reader) {
    AImageReader_delete(s->preview_reader);
    s->preview_reader = NULL;
  }
  if (s->still_reader) {
    AImageReader_delete(s->still_reader);
    s->still_reader = NULL;
  }
  if (s->outputs) {
    ACaptureSessionOutputContainer_free(s->outputs);
    s->outputs = NULL;
  }
  if (s->preview_output) {
    ACaptureSessionOutput_free(s->preview_output);
    s->preview_output = NULL;
  }
  if (s->still_output) {
    ACaptureSessionOutput_free(s->still_output);
    s->still_output = NULL;
  }
  if (s->preview_target) {
    ACameraOutputTarget_free(s->preview_target);
    s->preview_target = NULL;
  }
  if (s->still_target) {
    ACameraOutputTarget_free(s->still_target);
    s->still_target = NULL;
  }
  s->preview_window = s->still_window = NULL;
}

static int read_u8_timeout(int fd, uint8_t *out, int timeout_ms) {
  for (int elapsed = 0; elapsed <= timeout_ms; elapsed += 100) {
    if (hl_stop) return -1;
    int ready = hl_poll_in(fd, 100);
    if (ready < 0) return -1;
    if (ready > 0) {
      ssize_t n = recv(fd, out, 1, 0);
      if (n == 1) return 0;
      if (n == 0) return -1;
      if (errno == EINTR) continue;
      return -1;
    }
  }
  return 1;  /* timeout, still alive */
}

static int read_exact_timeout(int fd, uint8_t *out, size_t len, int timeout_ms) {
  for (size_t i = 0; i < len; i++) {
    int r = read_u8_timeout(fd, out + i, timeout_ms);
    if (r != 0) return -1;
  }
  return 0;
}

static void *handle_stream_connection(void *arg) {
  struct CameraStream *s = arg;
  int mode = s->mode;
  struct CameraEnum cams;
  if (!enumerate_cameras(s->manager, &cams)) {
    cleanup_stream(s);
    return NULL;
  }
  int idx = -1;
  if (mode == 5) idx = cams.back_idx;
  else if (mode == 6) idx = cams.wide_idx;
  else if (mode == 7) idx = cams.front_idx;
  if (idx < 0) {
    fprintf(stderr, "camera: no camera for mode %d\n", mode);
    cleanup_stream(s);
    return NULL;
  }
  s->info = cams.list[idx];
  s->front = s->info.front;
  s->rotate180 = ((s->info.orientation + 270) % 360) == 180;
  if (mode == 6) s->base_zoom = s->info.has_wide_zoom ? s->info.zoom_min : 1.0f;
  else s->base_zoom = 1.0f;
  s->current_zoom = s->base_zoom;

  memset(&s->device_cb, 0, sizeof s->device_cb);
  s->device_cb.context = s;
  s->device_cb.onDisconnected = device_on_disconnected;
  s->device_cb.onError = device_on_error;
  camera_status_t rc = ACameraManager_openCamera(s->manager, s->info.id, &s->device_cb, &s->device);
  if (rc != ACAMERA_OK || !s->device) {
    fprintf(stderr, "camera: openCamera %s failed (%d)\n", s->info.id, (int)rc);
    s->device = NULL;
    cleanup_stream(s);
    return NULL;
  }
  fprintf(stderr, "camera: mode=%d id=%s preview=%dx%d still=%dx%d flash=%d\n",
          mode, s->info.id, s->info.preview_w, s->info.preview_h,
          s->info.still_w, s->info.still_h, s->info.has_flash);

  int separate_still = s->info.still_w != s->info.preview_w || s->info.still_h != s->info.preview_h;
  if (create_readers_and_session(s, separate_still) != 0) {
    if (separate_still) {
      reset_session_resources(s);
      s->still_reader = NULL;
      if (create_readers_and_session(s, 0) != 0) {
        cleanup_stream(s);
        return NULL;
      }
    } else {
      cleanup_stream(s);
      return NULL;
    }
  }
  int have_still = s->still_reader != NULL;
  int wire_still_w = have_still ? s->info.still_w : s->info.preview_w;
  int wire_still_h = have_still ? s->info.still_h : s->info.preview_h;
  /* Header: preview wire dimensions, then still wire dimensions. */
  uint8_t header[16];
  hl_wr32(header, (uint32_t)s->info.preview_w);
  hl_wr32(header + 4, (uint32_t)s->info.preview_h);
  hl_wr32(header + 8, (uint32_t)wire_still_w);
  hl_wr32(header + 12, (uint32_t)wire_still_h);
  if (send_frame(s->fd, header, sizeof header) != 0) {
    cleanup_stream(s);
    return NULL;
  }

  size_t psize = 9 + nv12_size(s->info.preview_w, s->info.preview_h);
  for (int i = 0; i < 2; i++) {
    s->preview_free[i].data = malloc(psize);
    s->preview_free[i].cap = s->preview_free[i].data ? psize : 0;
  }
  atomic_store(&s->frames_sent, 0);
  if (pthread_create(&s->sender, NULL, sender_thread, s) == 0) s->sender_started = 1;
  if (pthread_create(&s->poller, NULL, image_poller, s) == 0) s->poller_started = 1;

  pthread_mutex_lock(&g_active_lock);
  g_active_stream = s;
  pthread_mutex_unlock(&g_active_lock);

  pthread_mutex_lock(&s->api_lock);
  int repeat_ok = set_repeating_locked(s);
  pthread_mutex_unlock(&s->api_lock);
  if (repeat_ok != 0) {
    fprintf(stderr, "camera: setRepeatingRequest failed\n");
    cleanup_stream(s);
    return NULL;
  }

  for (;;) {
    uint8_t cmd = 0;
    int r = read_u8_timeout(s->fd, &cmd, 500);
    if (r < 0) break;
    if (r > 0) continue;
    if (cmd == 6) {
      uint8_t fps[2];
      if (read_exact_timeout(s->fd, fps, 2, 500) != 0) break;
      continue;
    }
    if (cmd >= 128) {
      uint8_t pt[4];
      if (read_exact_timeout(s->fd, pt, 4, 500) != 0) break;
      continue;
    }
    if (cmd == 5) continue;           /* scene metadata opt-in: not sent */
    if (cmd == 2 || cmd >= 64) continue;  /* metering/bias: accepted but ignored */
    if (cmd == 1 || cmd == 3 || cmd == 4) {
      submit_still(s, cmd);
      continue;
    }
    fprintf(stderr, "camera: unknown command %u; closing stream\n", cmd);
    break;
  }
  fprintf(stderr, "camera: mode=%d stream ended after %d frames\n", mode,
          atomic_load(&s->frames_sent));
  cleanup_stream(s);
  return NULL;
}

static void *handle_zoom_connection(void *arg) {
  struct CameraStream *s = arg;
  int fd = s->fd;
  struct CameraStream *active = NULL;
  int active_front = 1;
  float base = 1.0f, max_guest = 1.0f;
  pthread_mutex_lock(&g_active_lock);
  active = g_active_stream;
  if (active) {
    active_front = active->front;
    base = active->base_zoom > 0.0f ? active->base_zoom : 1.0f;
    max_guest = active->info.zoom_max / base;
  }
  pthread_mutex_unlock(&g_active_lock);
  float handshake = 1.0f;
  if (!active || active_front) {
    uint32_t bits;
    memcpy(&bits, &handshake, 4);
    uint8_t out[4] = {bits & 0xff, (bits >> 8) & 0xff, (bits >> 16) & 0xff, (bits >> 24) & 0xff};
    send_frame(fd, out, 4);
    close(fd);
    free_control_stream(s);
    return NULL;
  }
  if (!isfinite(max_guest) || max_guest < 1.0f) max_guest = 1.0f;
  uint32_t bits;
  memcpy(&bits, &max_guest, 4);
  uint8_t out[4] = {bits & 0xff, (bits >> 8) & 0xff, (bits >> 16) & 0xff, (bits >> 24) & 0xff};
  send_frame(fd, out, 4);
  for (;;) {
    uint8_t tag = 0;
    int r = read_u8_timeout(fd, &tag, 1000);
    if (r != 0) break;
    if (tag != 1) break;
    uint8_t raw[4];
    if (read_exact_timeout(fd, raw, 4, 1000) != 0) break;
    uint32_t b = hl_rd32(raw);
    float z;
    memcpy(&z, &b, 4);
    pthread_mutex_lock(&g_active_lock);
    struct CameraStream *cur = g_active_stream;
    if (!cur) {
      pthread_mutex_unlock(&g_active_lock);
      break;
    }
    apply_zoom(cur, z);
    pthread_mutex_unlock(&g_active_lock);
  }
  close(fd);
  free_control_stream(s);
  return NULL;
}

static void *connection_thread(void *arg) {
  struct CameraStream *s = arg;
  uint8_t mode = 0;
  if (hl_read_full(s->fd, &mode, 1) != 1) {
    close(s->fd);
    free_control_stream(s);
    return NULL;
  }
  s->mode = mode;
  if (mode == 5 || mode == 6 || mode == 7) {
    return handle_stream_connection(s);
  }
  if (mode == 10) {
    return handle_zoom_connection(s);
  }
  /* Mode 8/9 encoders: decline promptly so the guest can fall back to software. */
  close(s->fd);
  free_control_stream(s);
  return NULL;
}

static void free_control_stream(struct CameraStream *s) {
  if (s->manager) ACameraManager_delete(s->manager);
  pthread_mutex_destroy(&s->lock);
  pthread_cond_destroy(&s->cond);
  pthread_mutex_destroy(&s->api_lock);
  pthread_mutex_destroy(&s->q_lock);
  pthread_cond_destroy(&s->q_cond);
  free(s);
}

static struct CameraStream *alloc_stream(int fd, ACameraManager *manager) {
  struct CameraStream *s = calloc(1, sizeof *s);
  if (!s) return NULL;
  s->fd = fd;
  s->manager = manager;
  pthread_mutex_init(&s->lock, NULL);
  pthread_cond_init(&s->cond, NULL);
  pthread_mutex_init(&s->api_lock, NULL);
  pthread_mutex_init(&s->q_lock, NULL);
  pthread_cond_init(&s->q_cond, NULL);
  return s;
}

int hostlinks_camera_bridge(const char *socket_path) {
  ensure_binder_pool(4);
  if (!socket_path || !socket_path[0] || strlen(socket_path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
    fprintf(stderr, "camera: invalid socket path\n");
    return 2;
  }
  unlink(socket_path);
  int ls = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (ls < 0) {
    fprintf(stderr, "camera: socket failed: %s\n", strerror(errno));
    return 1;
  }
  struct sockaddr_un sa;
  memset(&sa, 0, sizeof sa);
  sa.sun_family = AF_UNIX;
  snprintf(sa.sun_path, sizeof sa.sun_path, "%s", socket_path);
  if (bind(ls, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(ls, 8) != 0) {
    fprintf(stderr, "camera: bind/listen %s failed: %s\n", socket_path, strerror(errno));
    close(ls);
    return 1;
  }
  chmod(socket_path, 0600);
  fprintf(stderr, "camera: bridge listening on %s\n", socket_path);
  struct pollfd p = {ls, POLLIN, 0};
  while (!hl_stop) {
    int rc = poll(&p, 1, 500);
    if (rc <= 0) continue;
    int fd = accept4(ls, NULL, NULL, SOCK_CLOEXEC);
    if (fd < 0) continue;
    struct ucred peer;
    socklen_t plen = sizeof peer;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &plen) != 0 || peer.uid != getuid()) {
      close(fd);
      continue;
    }
    ACameraManager *manager = ACameraManager_create();
    if (!manager) {
      close(fd);
      continue;
    }
    struct CameraStream *s = alloc_stream(fd, manager);
    if (!s) {
      ACameraManager_delete(manager);
      close(fd);
      continue;
    }
    pthread_t t;
    if (pthread_create(&t, NULL, connection_thread, s) != 0) {
      ACameraManager_delete(manager);
      close(fd);
      free(s);
      continue;
    }
    pthread_detach(t);
  }
  close(ls);
  unlink(socket_path);
  fprintf(stderr, "camera: bridge stopped\n");
  return 0;
}

/* ---------- camera inventory JSON for fwprep camera ---------- */

static double effective_pixel_size_um(const struct CameraInfo *c, int w, int h) {
  if (c->phys_w_mm <= 0.0 || c->phys_h_mm <= 0.0 || w <= 0 || h <= 0) return 0.0;
  double lp = c->phys_w_mm > c->phys_h_mm ? c->phys_w_mm : c->phys_h_mm;
  double sp = c->phys_w_mm > c->phys_h_mm ? c->phys_h_mm : c->phys_w_mm;
  double lpx = w > h ? w : h;
  double spx = w > h ? h : w;
  double a = lp / lpx, b = sp / spx;
  return 1000.0 * (a < b ? a : b);
}

int hostlinks_camera_capabilities(const char *json_path) {
  ensure_binder_pool(2);
  if (!json_path || !json_path[0]) return 2;
  ACameraManager *manager = ACameraManager_create();
  if (!manager) {
    fprintf(stderr, "camera: cannot connect to camera service\n");
    return 1;
  }
  struct CameraEnum cams;
  int count = enumerate_cameras(manager, &cams);
  if (count <= 0 || cams.back_idx < 0) {
    fprintf(stderr, "camera: no usable cameras found\n");
    ACameraManager_delete(manager);
    return 1;
  }
  char tmp[600];
  snprintf(tmp, sizeof tmp, "%s.tmp.%ld", json_path, (long)getpid());
  FILE *f = fopen(tmp, "w");
  if (!f) {
    fprintf(stderr, "camera: cannot write %s: %s\n", json_path, strerror(errno));
    ACameraManager_delete(manager);
    return 1;
  }
  fprintf(f, "{\n");
  int first = 1;
  if (cams.front_idx >= 0) {
    const struct CameraInfo *c = &cams.list[cams.front_idx];
    double px = effective_pixel_size_um(c, c->still_w, c->still_h);
    fprintf(f, "%s  \"Front Camera\": {\"width\": %d, \"height\": %d", first ? "" : ",", c->still_w, c->still_h);
    first = 0;
    if (px > 0.0) fprintf(f, ", \"PixelSize\": %.4f", px);
    if (c->focal > 0.0f) fprintf(f, ", \"FocalLength\": %.4f", c->focal);
    if (c->aperture > 0.0f) fprintf(f, ", \"LensFNumber\": %.4f", c->aperture);
    fprintf(f, ", \"hasAutoFocus\": %s}", c->min_focus > 0.0f ? "true" : "false");
  }
  {
    const struct CameraInfo *c = &cams.list[cams.back_idx];
    double px = effective_pixel_size_um(c, c->still_w, c->still_h);
    fprintf(f, "%s  \"Back Camera\": {\"width\": %d, \"height\": %d", first ? "" : ",", c->still_w, c->still_h);
    first = 0;
    if (px > 0.0) fprintf(f, ", \"PixelSize\": %.4f", px);
    if (c->focal > 0.0f) fprintf(f, ", \"FocalLength\": %.4f", c->focal);
    if (c->aperture > 0.0f) fprintf(f, ", \"LensFNumber\": %.4f", c->aperture);
    fprintf(f, ", \"hasAutoFocus\": %s}", c->min_focus > 0.0f ? "true" : "false");
  }
  if (cams.wide_idx >= 0) {
    const struct CameraInfo *c = &cams.list[cams.wide_idx];
    double px = effective_pixel_size_um(c, c->still_w, c->still_h);
    float focal = c->focal * (c->has_wide_zoom ? c->zoom_min : 1.0f);
    fprintf(f, ",\n  \"Back Ultra Wide Camera\": {\"width\": %d, \"height\": %d", c->still_w, c->still_h);
    if (px > 0.0) fprintf(f, ", \"PixelSize\": %.4f", px);
    if (focal > 0.0f) fprintf(f, ", \"FocalLength\": %.4f", focal);
    if (c->aperture > 0.0f) fprintf(f, ", \"LensFNumber\": %.4f", c->aperture);
    fprintf(f, ", \"hasAutoFocus\": %s}", c->min_focus > 0.0f ? "true" : "false");
  }
  fprintf(f, "\n}\n");
  fclose(f);
  ACameraManager_delete(manager);
  if (rename(tmp, json_path) != 0) {
    unlink(tmp);
    return 1;
  }
  fprintf(stderr, "camera: capabilities written to %s (cameras=%d)\n", json_path, count);
  return 0;
}
