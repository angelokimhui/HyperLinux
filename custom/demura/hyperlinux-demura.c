// SPDX-License-Identifier: MIT
// Hyper iOS root-side panel relay for iDroid iKernel on Xiaomi 15 (dada).
//
// Runs outside the Android app/zygote (detached root supervisor) while HyperOS's framework,
// SurfaceFlinger and composer are stopped for a takeover session. It:
//   - connects to iKernel's host panel link on 127.0.0.1:27042 (IDFB RGBA frames, IDPW),
//   - scales each frame into a KMS dumb framebuffer and presents it atomically through the
//     Qualcomm MSM DRM/KMS driver on /dev/dri/card0 (DSI panel, dual-SSPP split planes),
//   - reads the touchscreen and volume/power keys from evdev (read-only, never grabbing),
//   - forwards touch as IDTM+IDTC and keys as IDKY records to iKernel,
//   - writes logs/return.request when Volume Up + Volume Down are held for ~1.5 s.
//
// Clean-room implementation of the hostlink protocol described in iDroid's kernel/hostlink.h
// and of KMS atomic modesetting; no iDroid or OneiOS source is copied. DRM UAPI structs are
// embedded so the file builds with only the Android NDK (no libdrm needed).

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "hyperios-panel expects a little-endian target"
#endif

// ---------------------------------------------------------------------------
// DRM UAPI (minimal subset; layouts match Linux include/uapi/drm/drm.h and drm_mode.h)
// ---------------------------------------------------------------------------
#define DRM_DISPLAY_MODE_LEN 32
#define DRM_PROP_NAME_LEN 32
#define HIO_IOWR(nr, type) _IOWR('d', (nr), type)
#define HIO_IOW(nr, type) _IOW('d', (nr), type)
#define HIO_IO(nr) _IO('d', (nr))

#define DRM_IOCTL_SET_CLIENT_CAP HIO_IOW(0x0d, struct drm_set_client_cap)
#define DRM_IOCTL_SET_MASTER HIO_IO(0x1e)
#define DRM_IOCTL_DROP_MASTER HIO_IO(0x1f)
#define DRM_IOCTL_PRIME_HANDLE_TO_FD HIO_IOWR(0x2d, struct drm_prime_handle)
#define DRM_IOCTL_MODE_GETFB2 HIO_IOWR(0xCE, struct drm_mode_fb_cmd2)
#define DRM_IOCTL_MODE_GETRESOURCES HIO_IOWR(0xA0, struct drm_mode_card_res)
#define DRM_IOCTL_MODE_GETENCODER HIO_IOWR(0xA6, struct drm_mode_get_encoder)
#define DRM_IOCTL_MODE_GETCONNECTOR HIO_IOWR(0xA7, struct drm_mode_get_connector)
#define DRM_IOCTL_MODE_GETPROPERTY HIO_IOWR(0xAA, struct drm_mode_get_property)
#define DRM_IOCTL_MODE_GETPROPBLOB HIO_IOWR(0xAC, struct drm_mode_get_blob)
#define DRM_IOCTL_MODE_PAGE_FLIP HIO_IOWR(0xB0, struct drm_mode_crtc_page_flip)
#define DRM_IOCTL_MODE_CREATE_DUMB HIO_IOWR(0xB2, struct drm_mode_create_dumb)
#define DRM_IOCTL_MODE_MAP_DUMB HIO_IOWR(0xB3, struct drm_mode_map_dumb)
#define DRM_IOCTL_MODE_DESTROY_DUMB HIO_IOWR(0xB4, struct drm_mode_destroy_dumb)
#define DRM_IOCTL_MODE_GETPLANERESOURCES HIO_IOWR(0xB5, struct drm_mode_get_plane_res)
#define DRM_IOCTL_MODE_GETPLANE HIO_IOWR(0xB6, struct drm_mode_get_plane)
#define DRM_IOCTL_MODE_ADDFB2 HIO_IOWR(0xB8, struct drm_mode_fb_cmd2)
#define DRM_IOCTL_MODE_OBJ_GETPROPERTIES HIO_IOWR(0xB9, struct drm_mode_obj_get_properties)
#define DRM_IOCTL_MODE_ATOMIC HIO_IOWR(0xBC, struct drm_mode_atomic)
#define DRM_IOCTL_MODE_CREATEPROPBLOB HIO_IOWR(0xBD, struct drm_mode_create_blob)
#define DRM_IOCTL_MODE_DESTROYPROPBLOB HIO_IOWR(0xBE, struct drm_mode_destroy_blob)
#define DRM_IOCTL_MODE_RMFB HIO_IOWR(0xAF, uint32_t)

#define DRM_CLIENT_CAP_UNIVERSAL_PLANES 2
#define DRM_CLIENT_CAP_ATOMIC 3
#define DRM_MODE_OBJECT_CRTC 0xcccccccc
#define DRM_MODE_OBJECT_CONNECTOR 0xc0c0c0c0
#define DRM_MODE_OBJECT_PLANE 0xeeeeeeee
#define DRM_MODE_CONNECTOR_DSI 16
#define DRM_MODE_TYPE_PREFERRED 0x8
#define DRM_PLANE_TYPE_OVERLAY 0
#define DRM_PLANE_TYPE_PRIMARY 1
#define DRM_PLANE_TYPE_CURSOR 2
#define DRM_MODE_PROP_RANGE (1 << 1)
#define DRM_MODE_PROP_IMMUTABLE (1 << 2)
#define DRM_MODE_PROP_ENUM (1 << 3)
#define DRM_MODE_PROP_BLOB (1 << 4)
#define DRM_MODE_PROP_BITMASK (1 << 5)
#define DRM_MODE_ATOMIC_TEST_ONLY 0x0100
#define DRM_MODE_ATOMIC_NONBLOCK 0x0200
#define DRM_MODE_ATOMIC_ALLOW_MODESET 0x0400
#define DRM_MODE_PAGE_FLIP_EVENT 0x01
#define DRM_EVENT_FLIP_COMPLETE 0x02
#define DRM_FORMAT_XRGB8888 0x34325258u
#define DRM_FORMAT_ABGR8888 0x34324241u

struct hio_drm_event {
  uint32_t type;
  uint32_t length;
};

struct drm_mode_modeinfo {
  uint32_t clock;
  uint16_t hdisplay, hsync_start, hsync_end, htotal, hskew;
  uint16_t vdisplay, vsync_start, vsync_end, vtotal, vscan;
  uint32_t vrefresh;
  uint32_t flags;
  uint32_t type;
  char name[DRM_DISPLAY_MODE_LEN];
};
struct drm_mode_card_res {
  uint64_t fb_id_ptr, crtc_id_ptr, connector_id_ptr, encoder_id_ptr;
  uint32_t count_fbs, count_crtcs, count_connectors, count_encoders;
  uint32_t min_width, max_width, min_height, max_height;
};
struct drm_mode_get_encoder {
  uint32_t encoder_id, encoder_type, crtc_id, possible_crtcs, possible_clones;
};
struct drm_mode_get_connector {
  uint64_t encoders_ptr, modes_ptr, props_ptr, prop_values_ptr;
  uint32_t count_modes, count_props, count_encoders;
  uint32_t encoder_id, connector_id, connector_type, connector_type_id;
  uint32_t connection, mm_width, mm_height, subpixel, pad;
};
struct drm_mode_property_enum {
  uint64_t value;
  char name[DRM_PROP_NAME_LEN];
};
struct drm_mode_get_property {
  uint64_t values_ptr, enum_blob_ptr;
  uint32_t prop_id, flags;
  char name[DRM_PROP_NAME_LEN];
  uint32_t count_values, count_enum_blobs;
};
struct drm_mode_get_blob {
  uint32_t blob_id, length;
  uint64_t data;
};
struct drm_mode_create_blob {
  uint64_t data;
  uint32_t length, blob_id;
};
struct drm_mode_destroy_blob {
  uint32_t blob_id;
};
struct drm_mode_create_dumb {
  uint32_t height, width, bpp, flags, handle, pitch;
  uint64_t size;
};
struct drm_mode_map_dumb {
  uint32_t handle, pad;
  uint64_t offset;
};
struct drm_mode_destroy_dumb {
  uint32_t handle;
};
struct drm_mode_fb_cmd2 {
  uint32_t fb_id, width, height, pixel_format, flags;
  uint32_t handles[4], pitches[4], offsets[4];
  uint64_t modifier[4];
};
struct drm_mode_obj_get_properties {
  uint64_t props_ptr, prop_values_ptr;
  uint32_t count_props, obj_id, obj_type;
};
struct drm_mode_atomic {
  uint32_t flags, count_objs;
  uint64_t objs_ptr, count_props_ptr, props_ptr, prop_values_ptr, reserved, user_data;
};
struct drm_mode_get_plane_res {
  uint64_t plane_id_ptr;
  uint32_t count_planes;
};
struct drm_mode_get_plane {
  uint32_t plane_id, crtc_id, fb_id, possible_crtcs, gamma_size, count_format_types;
  uint64_t format_type_ptr;
};
struct drm_set_client_cap {
  uint64_t capability, value;
};
struct drm_prime_handle {
  uint32_t handle, flags;
  int32_t fd;
};
struct drm_mode_crtc_page_flip {
  uint32_t crtc_id, fb_id, flags, reserved;
  uint64_t user_data;
};

static int xioctl(int fd, unsigned long req, void* arg) {
  int r;
  do r = ioctl(fd, req, arg); while (r < 0 && errno == EINTR);
  return r;
}

static uint64_t mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t mono_ms(void) {
  return mono_ns() / 1000000ull;
}

static uint64_t mono_us(void) {
  return mono_ns() / 1000ull;
}

// ---------------------------------------------------------------------------
// KMS state and helpers
// ---------------------------------------------------------------------------
typedef struct {
  uint32_t id;
  uint64_t val;
  uint32_t flags;
  char name[64];
} DProp;

typedef struct {
  uint32_t id;
  uint64_t val;
  char name[64];
} SavedProp;

typedef struct {
  uint32_t id, crtc_id, fb_id, possible_crtcs;
  uint64_t type;
  int xrgb, virt, pipe_idx;
  int orig_crtc_bound;
  uint32_t fb_prop, crtc_prop;
  uint32_t src_x_prop, src_y_prop, src_w_prop, src_h_prop;
  uint32_t dst_x_prop, dst_y_prop, dst_w_prop, dst_h_prop;
  uint32_t zpos_prop, alpha_prop, blend_prop, multirect_prop, rotation_prop;
  uint64_t alpha_max, blend_opaque, multirect_none, rotation_0;
  uint64_t orig_src_x, orig_src_y, orig_src_w, orig_src_h;
  uint64_t orig_dst_x, orig_dst_y, orig_dst_w, orig_dst_h;
  uint64_t orig_zpos, orig_alpha, orig_blend, orig_rotation, orig_multirect;
  int has_multirect;
} Plane;

typedef struct {
  uint32_t handle, fb_id, pitch;
  uint64_t size;
  uint32_t* map;
  int width, height;
  uint32_t format;
} KmsFb;

// Demura HFC (hardware frequency/correction) layer: SDM composites the panel's demura
// correction buffer through 1-2 "skip_blending" planes; the SDE demura block fetches its
// HFC table from that plane, so re-applying CRTC demura properties without it leaves the
// main demura correction disabled.
typedef struct {
  uint32_t plane_id;
  uint64_t src_x, src_y, src_w, src_h;
  uint32_t dst_x, dst_y, dst_w, dst_h;
  uint64_t zpos, alpha, rotation, blend_op, multirect_mode;
  int has_multirect;
} HfcPlane;

typedef struct {
  int loaded;
  int nplanes;
  HfcPlane planes[2];
  uint32_t fb_w, fb_h, pitch, format, data_size;
  uint8_t* pixels;
} HfcData;

static HfcData g_hfc;
static uint32_t g_demura_primary_id = 0;

typedef struct {
  int fd;
  uint32_t conn, enc, crtc;
  int crtc_idx;
  struct drm_mode_modeinfo mode;
  DProp cprops[64];
  int ncp;
  DProp rprops[64];
  int nrp;
  uint32_t conn_crtc_prop, conn_ft_prop;
  uint64_t conn_ft_val;
  uint32_t crtc_active_prop, crtc_mode_prop;
  SavedProp saved_cp[32];
  int nsaved_cp;
  Plane planes[64];
  int nplanes;
  Plane* left;
  Plane* right;
  int split;
  uint32_t mode_blob;
  KmsFb fb[3];
  int fb_count;
  int front, back;
  int panel_w, panel_h;
  int fb_w, fb_h;
  uint32_t fb_format;
  uint32_t src_split;
  int include_norm;
  int fast_panel;
  int initial_front_pending;
  int fb_next;
  int fb_pending[3];
  int pending_q[4];
  int pending_n;
  int display_ready;
  uint64_t blend_skip_val;
  int hfc_ready;
  Plane* hfc_planes[2];
  KmsFb hfc_fb;
} Kms;

static DProp* prop_find(DProp* p, int n, const char* name) {
  for (int i = 0; i < n; i++) {
    if (!strcmp(p[i].name, name)) return &p[i];
  }
  return NULL;
}

static int get_obj_props(int fd, uint32_t obj, uint32_t type, DProp* out, int max) {
  uint32_t ids[128];
  uint64_t vals[128];
  struct drm_mode_obj_get_properties op;
  memset(&op, 0, sizeof op);
  op.props_ptr = (uintptr_t)ids;
  op.prop_values_ptr = (uintptr_t)vals;
  op.count_props = 128;
  op.obj_id = obj;
  op.obj_type = type;
  if (xioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &op) < 0) return -1;
  int n = op.count_props < 128 ? (int)op.count_props : 128;
  int o = 0;
  for (int i = 0; i < n && o < max; i++) {
    struct drm_mode_get_property gp;
    memset(&gp, 0, sizeof gp);
    gp.prop_id = ids[i];
    if (xioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &gp) < 0) continue;
    out[o].id = ids[i];
    out[o].val = vals[i];
    out[o].flags = gp.flags;
    snprintf(out[o].name, sizeof out[o].name, "%.*s", (int)sizeof gp.name, gp.name);
    o++;
  }
  return o;
}

static int prop_enum_lookup(int fd, uint32_t prop_id, const char* want, uint64_t* value, int* flags_out) {
  struct drm_mode_get_property gp;
  memset(&gp, 0, sizeof gp);
  gp.prop_id = prop_id;
  if (xioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &gp) < 0) return 0;
  if (flags_out) *flags_out = (int)gp.flags;
  if (!(gp.flags & (DRM_MODE_PROP_ENUM | DRM_MODE_PROP_BITMASK)) || gp.count_enum_blobs == 0 ||
      gp.count_enum_blobs > 64) {
    return 0;
  }
  struct drm_mode_property_enum enums[64];
  memset(enums, 0, sizeof enums);
  struct drm_mode_get_property gp2;
  memset(&gp2, 0, sizeof gp2);
  gp2.prop_id = prop_id;
  gp2.enum_blob_ptr = (uintptr_t)enums;
  gp2.count_enum_blobs = 64;
  if (xioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &gp2) < 0) return 0;
  int n = gp2.count_enum_blobs < 64 ? (int)gp2.count_enum_blobs : 64;
  for (int i = 0; i < n; i++) {
    if (!strncmp(enums[i].name, want, sizeof enums[i].name)) {
      *value = (gp2.flags & DRM_MODE_PROP_BITMASK) ? (1ull << enums[i].value) : enums[i].value;
      return 1;
    }
  }
  return 0;
}

static uint64_t prop_range_max(int fd, uint32_t prop_id) {
  struct drm_mode_get_property gp;
  uint64_t vals[8];
  memset(vals, 0, sizeof vals);
  memset(&gp, 0, sizeof gp);
  gp.prop_id = prop_id;
  gp.values_ptr = (uintptr_t)vals;
  gp.count_values = 8;
  if (xioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &gp) < 0) return 0;
  if ((gp.flags & DRM_MODE_PROP_RANGE) && gp.count_values >= 2) return vals[1];
  return 0;
}

static int read_blob_text(int fd, uint32_t blob_id, char* out, int outsz) {
  if (outsz <= 0) return 0;
  out[0] = 0;
  if (!blob_id) return 0;
  struct drm_mode_get_blob gb;
  memset(&gb, 0, sizeof gb);
  gb.blob_id = blob_id;
  if (xioctl(fd, DRM_IOCTL_MODE_GETPROPBLOB, &gb) < 0 || gb.length == 0 || gb.length > 65535) return 0;
  char* buf = calloc(1, gb.length + 1);
  if (!buf) return 0;
  struct drm_mode_get_blob gb2;
  memset(&gb2, 0, sizeof gb2);
  gb2.blob_id = blob_id;
  gb2.length = gb.length;
  gb2.data = (uintptr_t)buf;
  if (xioctl(fd, DRM_IOCTL_MODE_GETPROPBLOB, &gb2) < 0) {
    free(buf);
    return 0;
  }
  int n = gb2.length < (uint32_t)outsz - 1 ? (int)gb2.length : outsz - 1;
  int o = 0;
  for (int i = 0; i < n; i++) {
    unsigned char c = (unsigned char)buf[i];
    if (c == 0) {
      if (o > 0 && out[o - 1] == '|') break;
      continue;
    }
    out[o++] = (c == '\n' || c == '\r') ? '|' : (char)c;
  }
  out[o] = 0;
  free(buf);
  return o;
}

static int is_calib_prop(const char* name) {
  if (!strncmp(name, "SDE_DEMURA_", 11)) {
    return strcmp(name, "SDE_DEMURA_BOOT_PLANE_V1") != 0;
  }
  if (!strncmp(name, "SDE_DSPP_", 9)) {
    return !strstr(name, "LTM") && !strstr(name, "HIST") && !strstr(name, "RC_MASK");
  }
  if (!strncmp(name, "SDE_SPR_", 8)) {
    return strcmp(name, "SDE_SPR_UDC_CFG_V2") != 0;
  }
  return 0;
}

// Saved calibration entries (opaque DRM property blobs + range values) captured from the
// live HyperOS CRTC before its display services stop, then re-applied by the relay.
typedef struct {
  char name[64];
  int is_blob;
  uint32_t len;
  uint8_t* data;
  uint64_t u64;
} CalibEntry;

typedef struct {
  CalibEntry entries[32];
  int count;
} CalibSet;

static CalibSet g_calib;

static int read_blob_bytes(int fd, uint32_t blob_id, uint8_t** out, uint32_t* out_len) {
  *out = NULL;
  *out_len = 0;
  if (!blob_id) return 0;
  struct drm_mode_get_blob gb;
  memset(&gb, 0, sizeof gb);
  gb.blob_id = blob_id;
  if (xioctl(fd, DRM_IOCTL_MODE_GETPROPBLOB, &gb) < 0 || gb.length == 0 || gb.length > 65535) return 0;
  uint8_t* buf = malloc(gb.length);
  if (!buf) return 0;
  struct drm_mode_get_blob gb2;
  memset(&gb2, 0, sizeof gb2);
  gb2.blob_id = blob_id;
  gb2.length = gb.length;
  gb2.data = (uintptr_t)buf;
  if (xioctl(fd, DRM_IOCTL_MODE_GETPROPBLOB, &gb2) < 0) {
    free(buf);
    return 0;
  }
  *out = buf;
  *out_len = gb2.length;
  return 1;
}

static void calib_free(void) {
  for (int i = 0; i < g_calib.count; i++) free(g_calib.entries[i].data);
  memset(&g_calib, 0, sizeof g_calib);
}

static void put_le32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint32_t get_le32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void put_le64(uint8_t* p, uint64_t v) {
  put_le32(p, (uint32_t)v);
  put_le32(p + 4, (uint32_t)(v >> 32));
}
static uint64_t get_le64(const uint8_t* p) {
  return (uint64_t)get_le32(p) | ((uint64_t)get_le32(p + 4) << 32);
}

static int write_all_fd(int fd, const void* buf, size_t len) {
  const uint8_t* p = buf;
  size_t done = 0;
  while (done < len) {
    ssize_t w = write(fd, p + done, len - done);
    if (w < 0) {
      if (errno == EINTR) continue;
      return 0;
    }
    done += (size_t)w;
  }
  return 1;
}

static int read_file_all(const char* path, uint8_t** out, size_t* out_len) {
  *out = NULL;
  *out_len = 0;
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 0;
  struct stat st;
  if (fstat(fd, &st) < 0 || st.st_size <= 0 || st.st_size > 80 * 1024 * 1024) {
    close(fd);
    return 0;
  }
  size_t len = (size_t)st.st_size;
  uint8_t* buf = malloc(len);
  if (!buf) { close(fd); return 0; }
  size_t got = 0;
  while (got < len) {
    ssize_t r = read(fd, buf + got, len - got);
    if (r < 0) {
      if (errno == EINTR) continue;
      free(buf); close(fd); return 0;
    }
    if (r == 0) break;
    got += (size_t)r;
  }
  close(fd);
  if (got != len) { free(buf); return 0; }
  *out = buf;
  *out_len = len;
  return 1;
}

static int calib_load(const char* path) {
  calib_free();
  uint8_t* buf = NULL;
  size_t len = 0;
  if (!read_file_all(path, &buf, &len)) return 0;
  if (len < 12 || memcmp(buf, "HCAL", 4) != 0 || get_le32(buf + 4) != 1) {
    free(buf);
    return 0;
  }
  uint32_t count = get_le32(buf + 8);
  size_t off = 12;
  int loaded = 0;
  for (uint32_t i = 0; i < count && loaded < 32; i++) {
    if (off + 4 > len) break;
    uint32_t nlen = get_le32(buf + off); off += 4;
    if (nlen == 0 || nlen >= sizeof g_calib.entries[0].name || off + nlen + 8 > len) break;
    CalibEntry* e = &g_calib.entries[loaded];
    memset(e, 0, sizeof *e);
    memcpy(e->name, buf + off, nlen);
    e->name[nlen] = 0;
    off += nlen;
    e->is_blob = (int)get_le32(buf + off); off += 4;
    uint32_t dlen = get_le32(buf + off); off += 4;
    if (off + dlen > len) break;
    if (e->is_blob) {
      if (dlen == 0 || dlen > 65535) break;
      e->data = malloc(dlen);
      if (!e->data) break;
      memcpy(e->data, buf + off, dlen);
      e->len = dlen;
    } else {
      if (dlen != 8) break;
      e->u64 = get_le64(buf + off);
    }
    off += dlen;
    loaded++;
  }
  g_calib.count = loaded;
  free(buf);
  return loaded;
}

static int caps_key_int(const char* caps, const char* key, int* out) {
  size_t klen = strlen(key);
  const char* p = caps;
  while (p && *p) {
    const char* line_end = strchr(p, '|');
    size_t len = line_end ? (size_t)(line_end - p) : strlen(p);
    if (len > klen && !strncmp(p, key, klen) && p[klen] == '=') {
      int v = atoi(p + klen + 1);
      *out = v;
      return 1;
    }
    p = line_end ? line_end + 1 : NULL;
  }
  return 0;
}

static int kms_create_fb_geom(Kms* k, KmsFb* fb, uint32_t width, uint32_t alloc_width, uint32_t height,
                              uint32_t format) {
  struct drm_mode_create_dumb cd;
  memset(&cd, 0, sizeof cd);
  cd.width = alloc_width;
  cd.height = height;
  cd.bpp = 32;
  if (xioctl(k->fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd) < 0) {
    fprintf(stderr, "panel: CREATE_DUMB failed: %s\n", strerror(errno));
    return 0;
  }
  struct drm_mode_map_dumb md;
  memset(&md, 0, sizeof md);
  md.handle = cd.handle;
  if (xioctl(k->fd, DRM_IOCTL_MODE_MAP_DUMB, &md) < 0) {
    fprintf(stderr, "panel: MAP_DUMB failed: %s\n", strerror(errno));
    return 0;
  }
  uint32_t* map = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, k->fd, md.offset);
  if (map == MAP_FAILED) {
    fprintf(stderr, "panel: dumb mmap failed: %s\n", strerror(errno));
    return 0;
  }
  struct drm_mode_fb_cmd2 fbc;
  memset(&fbc, 0, sizeof fbc);
  // The ADDFB2 width is the visible panel-link width; the larger dumb pitch gives
  // headroom for direct receives of the guest's aligned rows.
  fbc.width = width;
  fbc.height = cd.height;
  fbc.pixel_format = format;
  fbc.handles[0] = cd.handle;
  fbc.pitches[0] = cd.pitch;
  if (xioctl(k->fd, DRM_IOCTL_MODE_ADDFB2, &fbc) < 0) {
    fprintf(stderr, "panel: ADDFB2 failed (%ux%u alloc=%ux%u fmt=0x%x pitch=%u): %s\n", width, cd.height,
            cd.width, cd.height, format, cd.pitch, strerror(errno));
    munmap(map, cd.size);
    return 0;
  }
  memset(map, 0, cd.size);
  fb->handle = cd.handle;
  fb->fb_id = fbc.fb_id;
  fb->pitch = cd.pitch;
  fb->size = cd.size;
  fb->map = map;
  fb->width = (int)width;
  fb->height = (int)cd.height;
  fb->format = format;
  return 1;
}

static int kms_create_fb(Kms* k, KmsFb* fb, uint32_t width, uint32_t height, uint32_t format) {
  return kms_create_fb_geom(k, fb, width, width, height, format);
}

static void kms_destroy_fb(Kms* k, KmsFb* fb) {
  if (fb->map && fb->map != MAP_FAILED) munmap(fb->map, fb->size);
  if (fb->handle) {
    struct drm_mode_destroy_dumb dd;
    memset(&dd, 0, sizeof dd);
    dd.handle = fb->handle;
    xioctl(k->fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
  }
  memset(fb, 0, sizeof *fb);
}

static int kms_open(Kms* k) {
  memset(k, 0, sizeof *k);
  k->fd = -1;
  k->front = 0;
  k->back = 1;
  k->fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
  if (k->fd < 0) {
    fprintf(stderr, "panel: open /dev/dri/card0: %s\n", strerror(errno));
    return 0;
  }
  struct drm_set_client_cap cap;
  cap.capability = DRM_CLIENT_CAP_UNIVERSAL_PLANES;
  cap.value = 1;
  if (xioctl(k->fd, DRM_IOCTL_SET_CLIENT_CAP, &cap) < 0) {
    fprintf(stderr, "panel: SET_CLIENT_CAP(UNIVERSAL_PLANES): %s\n", strerror(errno));
    return 0;
  }
  cap.capability = DRM_CLIENT_CAP_ATOMIC;
  cap.value = 1;
  if (xioctl(k->fd, DRM_IOCTL_SET_CLIENT_CAP, &cap) < 0) {
    fprintf(stderr, "panel: SET_CLIENT_CAP(ATOMIC): %s\n", strerror(errno));
    return 0;
  }

  struct drm_mode_card_res res;
  memset(&res, 0, sizeof res);
  if (xioctl(k->fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
    fprintf(stderr, "panel: GETRESOURCES: %s\n", strerror(errno));
    return 0;
  }
  uint32_t crtcs[32], conns[32], encs[32], fbs[32];
  memset(crtcs, 0, sizeof crtcs);
  memset(conns, 0, sizeof conns);
  memset(encs, 0, sizeof encs);
  memset(fbs, 0, sizeof fbs);
  res.fb_id_ptr = (uintptr_t)fbs;
  res.crtc_id_ptr = (uintptr_t)crtcs;
  res.connector_id_ptr = (uintptr_t)conns;
  res.encoder_id_ptr = (uintptr_t)encs;
  if (res.count_crtcs > 32 || res.count_connectors > 32 || res.count_encoders > 32 || res.count_fbs > 64 ||
      xioctl(k->fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
    fprintf(stderr, "panel: GETRESOURCES(fill) failed: %s\n", strerror(errno));
    return 0;
  }
  int ncrtc = (int)res.count_crtcs;
  int nconn = (int)res.count_connectors;

  // Pick the connected DSI connector and its preferred mode.
  for (int i = 0; i < nconn && !k->conn; i++) {
    struct drm_mode_get_connector c;
    memset(&c, 0, sizeof c);
    c.connector_id = conns[i];
    if (xioctl(k->fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) < 0) continue;
    struct drm_mode_modeinfo* modes = calloc(c.count_modes ? c.count_modes : 1, sizeof *modes);
    uint32_t* dp = calloc(c.count_props ? c.count_props : 1, sizeof *dp);
    uint64_t* dv = calloc(c.count_props ? c.count_props : 1, sizeof *dv);
    uint32_t* de = calloc(c.count_encoders ? c.count_encoders : 1, sizeof *de);
    if (!modes || !dp || !dv || !de) {
      free(modes); free(dp); free(dv); free(de);
      continue;
    }
    c.modes_ptr = (uintptr_t)modes;
    c.props_ptr = (uintptr_t)dp;
    c.prop_values_ptr = (uintptr_t)dv;
    c.encoders_ptr = (uintptr_t)de;
    if (xioctl(k->fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) == 0 && c.connector_type == DRM_MODE_CONNECTOR_DSI &&
        c.connection == 1 && c.count_modes > 0) {
      k->conn = c.connector_id;
      k->enc = c.encoder_id;
      for (uint32_t m = 0; m < c.count_modes; m++) {
        if (modes[m].type & DRM_MODE_TYPE_PREFERRED) {
          k->mode = modes[m];
          break;
        }
      }
      if (!k->mode.hdisplay) k->mode = modes[0];
    }
    free(modes); free(dp); free(dv); free(de);
  }
  if (!k->conn || !k->enc || !k->mode.hdisplay) {
    fprintf(stderr, "panel: no connected DSI connector/mode found\n");
    return 0;
  }
  struct drm_mode_get_encoder e;
  memset(&e, 0, sizeof e);
  e.encoder_id = k->enc;
  if (xioctl(k->fd, DRM_IOCTL_MODE_GETENCODER, &e) < 0 || !e.crtc_id) {
    fprintf(stderr, "panel: GETENCODER failed: %s\n", strerror(errno));
    return 0;
  }
  k->crtc = e.crtc_id;
  k->crtc_idx = -1;
  for (int i = 0; i < ncrtc; i++) {
    if (crtcs[i] == k->crtc) k->crtc_idx = i;
  }
  if (k->crtc_idx < 0) {
    fprintf(stderr, "panel: CRTC %u not in resource list\n", k->crtc);
    return 0;
  }
  k->panel_w = k->mode.hdisplay;
  k->panel_h = k->mode.vdisplay;
  k->ncp = get_obj_props(k->fd, k->conn, DRM_MODE_OBJECT_CONNECTOR, k->cprops, 64);
  k->nrp = get_obj_props(k->fd, k->crtc, DRM_MODE_OBJECT_CRTC, k->rprops, 64);
  DProp* p;
  p = prop_find(k->cprops, k->ncp, "CRTC_ID");
  if (!p) { fprintf(stderr, "panel: connector has no CRTC_ID\n"); return 0; }
  k->conn_crtc_prop = p->id;
  p = prop_find(k->rprops, k->nrp, "ACTIVE");
  if (!p) { fprintf(stderr, "panel: CRTC has no ACTIVE\n"); return 0; }
  k->crtc_active_prop = p->id;
  p = prop_find(k->rprops, k->nrp, "MODE_ID");
  if (!p) { fprintf(stderr, "panel: CRTC has no MODE_ID\n"); return 0; }
  k->crtc_mode_prop = p->id;
  p = prop_find(k->cprops, k->ncp, "frame_trigger_mode");
  if (p) {
    uint64_t v = 0;
    if (prop_enum_lookup(k->fd, p->id, "default", &v, NULL)) {
      k->conn_ft_prop = p->id;
      k->conn_ft_val = v;
    }
  }

  // Preserve the panel's factory calibration blocks (demura/IGC/GC/gamut/SPR) that the
  // HyperOS composer/display-feature pipeline leaves attached to this CRTC. A bare
  // reset + mode set does not re-apply them, which shows up as visible OLED mura/burn-in
  // and uncalibrated colour. Re-setting the same property values in the activation commit
  // makes SDE mark them dirty and load the LUTs again.
  k->nsaved_cp = 0;
  if (g_calib.count > 0) {
    // Prefer the calibration snapshot captured before HyperOS's display services stopped.
    for (int i = 0; i < g_calib.count && k->nsaved_cp < 32; i++) {
      CalibEntry* e = &g_calib.entries[i];
      DProp* rp = prop_find(k->rprops, k->nrp, e->name);
      if (!rp || (rp->flags & DRM_MODE_PROP_IMMUTABLE)) {
        fprintf(stderr, "panel: calib prop %s not found on CRTC; skipped\n", e->name);
        continue;
      }
      uint64_t val = e->u64;
      if (e->is_blob) {
        struct drm_mode_create_blob cb;
        memset(&cb, 0, sizeof cb);
        cb.data = (uintptr_t)e->data;
        cb.length = e->len;
        if (xioctl(k->fd, DRM_IOCTL_MODE_CREATEPROPBLOB, &cb) < 0 || !cb.blob_id) {
          fprintf(stderr, "panel: calib blob %s (%u bytes) create failed: %s\n", e->name, e->len, strerror(errno));
          continue;
        }
        val = cb.blob_id;
      }
      k->saved_cp[k->nsaved_cp].id = rp->id;
      k->saved_cp[k->nsaved_cp].val = val;
      snprintf(k->saved_cp[k->nsaved_cp].name, sizeof k->saved_cp[k->nsaved_cp].name, "%.63s", e->name);
      k->nsaved_cp++;
    }
  } else {
    for (int i = 0; i < k->nrp && k->nsaved_cp < 32; i++) {
      DProp* rp = &k->rprops[i];
      if (rp->flags & DRM_MODE_PROP_IMMUTABLE) continue;
      if (!rp->val) continue;
      if (!is_calib_prop(rp->name)) continue;
      k->saved_cp[k->nsaved_cp].id = rp->id;
      k->saved_cp[k->nsaved_cp].val = rp->val;
      snprintf(k->saved_cp[k->nsaved_cp].name, sizeof k->saved_cp[k->nsaved_cp].name, "%.63s", rp->name);
      k->nsaved_cp++;
    }
  }

  uint32_t plane_ids[128];
  memset(plane_ids, 0, sizeof plane_ids);
  struct drm_mode_get_plane_res pres;
  memset(&pres, 0, sizeof pres);
  pres.plane_id_ptr = (uintptr_t)plane_ids;
  pres.count_planes = 128;
  if (xioctl(k->fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pres) < 0) {
    fprintf(stderr, "panel: GETPLANERESOURCES: %s\n", strerror(errno));
    return 0;
  }
  int nplanes = pres.count_planes < 128 ? (int)pres.count_planes : 128;
  uint32_t crtc_bit = 1u << k->crtc_idx;
  for (int i = 0; i < nplanes && k->nplanes < 64; i++) {
    struct drm_mode_get_plane gp;
    memset(&gp, 0, sizeof gp);
    gp.plane_id = plane_ids[i];
    if (xioctl(k->fd, DRM_IOCTL_MODE_GETPLANE, &gp) < 0) continue;
    if (!(gp.possible_crtcs & crtc_bit)) continue;
    Plane pl;
    memset(&pl, 0, sizeof pl);
    pl.id = gp.plane_id;
    pl.crtc_id = gp.crtc_id;
    pl.fb_id = gp.fb_id;
    pl.possible_crtcs = gp.possible_crtcs;
    pl.orig_crtc_bound = gp.crtc_id == k->crtc;
    uint32_t fmt[128];
    memset(fmt, 0, sizeof fmt);
    struct drm_mode_get_plane gp2;
    memset(&gp2, 0, sizeof gp2);
    gp2.plane_id = pl.id;
    gp2.format_type_ptr = (uintptr_t)fmt;
    gp2.count_format_types = 128;
    if (xioctl(k->fd, DRM_IOCTL_MODE_GETPLANE, &gp2) == 0) {
      int nf = gp2.count_format_types < 128 ? (int)gp2.count_format_types : 128;
      for (int f = 0; f < nf; f++) {
        if (fmt[f] == DRM_FORMAT_XRGB8888) pl.xrgb = 1;
      }
    }
    DProp pprops[64];
    int npp = get_obj_props(k->fd, pl.id, DRM_MODE_OBJECT_PLANE, pprops, 64);
    DProp* q;
    q = prop_find(pprops, npp, "type"); pl.type = q ? q->val : 0;
    q = prop_find(pprops, npp, "FB_ID"); pl.fb_prop = q ? q->id : 0;
    q = prop_find(pprops, npp, "CRTC_ID"); pl.crtc_prop = q ? q->id : 0;
    q = prop_find(pprops, npp, "SRC_X"); pl.src_x_prop = q ? q->id : 0; if (q) pl.orig_src_x = q->val;
    q = prop_find(pprops, npp, "SRC_Y"); pl.src_y_prop = q ? q->id : 0; if (q) pl.orig_src_y = q->val;
    q = prop_find(pprops, npp, "SRC_W"); pl.src_w_prop = q ? q->id : 0; if (q) pl.orig_src_w = q->val;
    q = prop_find(pprops, npp, "SRC_H"); pl.src_h_prop = q ? q->id : 0; if (q) pl.orig_src_h = q->val;
    q = prop_find(pprops, npp, "CRTC_X"); pl.dst_x_prop = q ? q->id : 0; if (q) pl.orig_dst_x = q->val;
    q = prop_find(pprops, npp, "CRTC_Y"); pl.dst_y_prop = q ? q->id : 0; if (q) pl.orig_dst_y = q->val;
    q = prop_find(pprops, npp, "CRTC_W"); pl.dst_w_prop = q ? q->id : 0; if (q) pl.orig_dst_w = q->val;
    q = prop_find(pprops, npp, "CRTC_H"); pl.dst_h_prop = q ? q->id : 0; if (q) pl.orig_dst_h = q->val;
    q = prop_find(pprops, npp, "zpos"); pl.zpos_prop = q ? q->id : 0; if (q) pl.orig_zpos = q->val;
    q = prop_find(pprops, npp, "alpha");
    if (q) {
      pl.alpha_prop = q->id; pl.orig_alpha = q->val;
      uint64_t m = prop_range_max(k->fd, q->id);
      pl.alpha_max = m ? m : q->val;
    }
    q = prop_find(pprops, npp, "blend_op");
    if (q) {
      pl.blend_prop = q->id; pl.orig_blend = q->val;
      uint64_t v = 0;
      if (!prop_enum_lookup(k->fd, q->id, "opaque", &v, NULL)) v = q->val;
      pl.blend_opaque = v;
      uint64_t skip = 0;
      if (prop_enum_lookup(k->fd, q->id, "skip_blending", &skip, NULL)) k->blend_skip_val = skip;
    }
    q = prop_find(pprops, npp, "multirect_mode");
    if (q) {
      pl.multirect_prop = q->id;
      pl.has_multirect = 1;
      pl.orig_multirect = q->val;
      uint64_t v = 0;
      if (prop_enum_lookup(k->fd, q->id, "none", &v, NULL)) pl.multirect_none = v;
    }
    q = prop_find(pprops, npp, "rotation");
    if (q) {
      pl.rotation_prop = q->id; pl.orig_rotation = q->val;
      uint64_t v = 0;
      if (!prop_enum_lookup(k->fd, q->id, "rotate-0", &v, NULL)) v = 1;
      pl.rotation_0 = v;
    }
    char caps[1024];
    caps[0] = 0;
    q = prop_find(pprops, npp, "capabilities");
    if (q) read_blob_text(k->fd, (uint32_t)q->val, caps, sizeof caps);
    pl.virt = strstr(caps, "primary_smart_plane_id=") != NULL;
    if (!caps_key_int(caps, "pipe_idx", &pl.pipe_idx)) pl.pipe_idx = -1;
    int usable = pl.fb_prop && pl.crtc_prop && pl.src_x_prop && pl.src_y_prop && pl.src_w_prop && pl.src_h_prop &&
                 pl.dst_x_prop && pl.dst_y_prop && pl.dst_w_prop && pl.dst_h_prop && pl.xrgb &&
                 pl.type != DRM_PLANE_TYPE_CURSOR;
    if (usable) k->planes[k->nplanes++] = pl;
  }
  k->fb_w = k->panel_w;
  k->fb_h = k->panel_h;
  k->fb_format = DRM_FORMAT_XRGB8888;
  k->fb_count = 2;
  k->src_split = (uint32_t)k->panel_w / 2;
  k->include_norm = 1;
  return 1;
}

static void kms_close(Kms* k);

// Create the relay's own HFC framebuffer from the captured snapshot and resolve the two
// skip-blending planes (real SSPP_DMA + its SmartDMA virtual partner) on the live CRTC.
static int kms_setup_hfc(Kms* k) {
  if (!g_hfc.loaded || g_hfc.nplanes < 1) return 0;
  for (int i = 0; i < g_hfc.nplanes; i++) {
    Plane* found = NULL;
    for (int j = 0; j < k->nplanes; j++) {
      if (k->planes[j].id == g_hfc.planes[i].plane_id) { found = &k->planes[j]; break; }
    }
    if (!found) {
      fprintf(stderr, "panel: HFC plane %u from snapshot not present; demura disabled\n", g_hfc.planes[i].plane_id);
      return 0;
    }
    k->hfc_planes[i] = found;
  }
  struct drm_mode_create_dumb cd;
  memset(&cd, 0, sizeof cd);
  cd.width = g_hfc.fb_w;
  cd.height = g_hfc.fb_h;
  cd.bpp = 32;
  if (xioctl(k->fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd) < 0) {
    fprintf(stderr, "panel: HFC CREATE_DUMB failed: %s\n", strerror(errno));
    return 0;
  }
  struct drm_mode_map_dumb md;
  memset(&md, 0, sizeof md);
  md.handle = cd.handle;
  if (xioctl(k->fd, DRM_IOCTL_MODE_MAP_DUMB, &md) < 0) {
    fprintf(stderr, "panel: HFC MAP_DUMB failed: %s\n", strerror(errno));
    return 0;
  }
  uint8_t* map = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, k->fd, md.offset);
  if (map == MAP_FAILED) {
    fprintf(stderr, "panel: HFC dumb mmap failed: %s\n", strerror(errno));
    return 0;
  }
  memset(map, 0, cd.size);
  size_t copy = g_hfc.pitch < cd.pitch ? g_hfc.pitch : cd.pitch;
  for (uint32_t y = 0; y < g_hfc.fb_h; y++) {
    memcpy(map + (size_t)y * cd.pitch, g_hfc.pixels + (size_t)y * g_hfc.pitch, copy);
  }
  struct drm_mode_fb_cmd2 fbc;
  memset(&fbc, 0, sizeof fbc);
  fbc.width = g_hfc.fb_w;
  fbc.height = g_hfc.fb_h;
  fbc.pixel_format = g_hfc.format;
  fbc.handles[0] = cd.handle;
  fbc.pitches[0] = cd.pitch;
  if (xioctl(k->fd, DRM_IOCTL_MODE_ADDFB2, &fbc) < 0) {
    fprintf(stderr, "panel: HFC ADDFB2 failed (format 0x%x %ux%u pitch %u->%u): %s\n", g_hfc.format, g_hfc.fb_w,
            g_hfc.fb_h, g_hfc.pitch, cd.pitch, strerror(errno));
    munmap(map, cd.size);
    return 0;
  }
  k->hfc_fb.handle = cd.handle;
  k->hfc_fb.fb_id = fbc.fb_id;
  k->hfc_fb.pitch = cd.pitch;
  k->hfc_fb.size = cd.size;
  k->hfc_fb.map = (uint32_t*)map;
  k->hfc_ready = 1;
  fprintf(stderr, "panel: HFC fb=%u %ux%u format=0x%x pitch=%u (%d skip planes)\n", fbc.fb_id, g_hfc.fb_w,
          g_hfc.fb_h, g_hfc.format, cd.pitch, g_hfc.nplanes);
  return 1;
}

// Diagnostic/capture mode: run while HyperOS display services are still alive (read-only on
// DRM, no master needed) and snapshot the active CRTC calibration properties to a file.
static int save_calib(const char* path) {
  Kms kms;
  if (!kms_open(&kms)) {
    if (kms.fd >= 0) close(kms.fd);
    return 1;
  }
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) {
    fprintf(stderr, "panel: cannot write calib %s: %s\n", path, strerror(errno));
    kms_close(&kms);
    return 1;
  }
  uint8_t hdr[12];
  memcpy(hdr, "HCAL", 4);
  put_le32(hdr + 4, 1);
  int count = 0;
  // Header count is patched after entries are written.
  if (!write_all_fd(fd, hdr, sizeof hdr)) {
    close(fd); unlink(path); kms_close(&kms); return 1;
  }
  for (int i = 0; i < kms.nsaved_cp; i++) {
    DProp* rp = NULL;
    for (int j = 0; j < kms.nrp; j++) {
      if (kms.rprops[j].id == kms.saved_cp[i].id) { rp = &kms.rprops[j]; break; }
    }
    if (!rp) continue;
    int is_blob = (rp->flags & DRM_MODE_PROP_BLOB) != 0;
    uint8_t* data = NULL;
    uint32_t dlen = 0;
    uint64_t u64 = kms.saved_cp[i].val;
    if (is_blob) {
      if (!read_blob_bytes(kms.fd, (uint32_t)rp->val, &data, &dlen)) {
        fprintf(stderr, "panel: calib blob %s read failed; skipped\n", rp->name);
        continue;
      }
    } else {
      u64 = kms.saved_cp[i].val;
    }
    size_t nlen = strlen(rp->name);
    if (nlen > 63) nlen = 63;
    uint8_t nb[4], ib[4], lb[4];
    put_le32(nb, (uint32_t)nlen);
    put_le32(ib, (uint32_t)(is_blob ? 1 : 0));
    put_le32(lb, is_blob ? dlen : 8);
    int ok = write_all_fd(fd, nb, 4) && write_all_fd(fd, rp->name, nlen) &&
             write_all_fd(fd, ib, 4) && write_all_fd(fd, lb, 4);
    if (ok) {
      if (is_blob) {
        ok = write_all_fd(fd, data, dlen);
      } else {
        uint8_t vb[8];
        put_le64(vb, u64);
        ok = write_all_fd(fd, vb, 8);
      }
    }
    free(data);
    if (!ok) {
      fprintf(stderr, "panel: calib write failed: %s\n", strerror(errno));
      close(fd);
      kms_close(&kms);
      return 1;
    }
    count++;
    fprintf(stderr, "panel: calib saved %s (%s %u bytes)\n", rp->name, is_blob ? "blob" : "value",
            is_blob ? dlen : 8);
  }
  if (lseek(fd, 8, SEEK_SET) >= 0) {
    uint8_t cb[4];
    put_le32(cb, (uint32_t)count);
    ssize_t ig = write(fd, cb, 4);
    (void)ig;
  }
  close(fd);
  fprintf(stderr, "panel: calibration snapshot saved to %s (%d props)\n", path, count);
  kms_close(&kms);
  return 0;
}

static void hfc_free(void) {
  free(g_hfc.pixels);
  memset(&g_hfc, 0, sizeof g_hfc);
}

// Capture the panel's demura HFC layer: the skip-blending plane framebuffer (ARGB8888,
// 256x2670 on this phone) and the exact plane rectangles/blend props from the live composer.
static int save_hfc(const char* path) {
  Kms kms;
  if (!kms_open(&kms)) {
    if (kms.fd >= 0) close(kms.fd);
    return 1;
  }
  Plane* skips[2] = { NULL, NULL };
  int ns = 0;
  for (int i = 0; i < kms.nplanes && ns < 2; i++) {
    Plane* pl = &kms.planes[i];
    if (!pl->blend_prop || !kms.blend_skip_val || pl->orig_blend != kms.blend_skip_val) continue;
    if (!pl->fb_id || !pl->orig_crtc_bound) continue;
    skips[ns++] = pl;
  }
  if (ns == 0) {
    fprintf(stderr, "panel: no active demura skip-blending plane found (is the screen on?)\n");
    kms_close(&kms);
    return 1;
  }
  if (ns == 2 && skips[0]->virt && !skips[1]->virt) {
    Plane* t = skips[0]; skips[0] = skips[1]; skips[1] = t;
  }
  uint32_t fb_id = skips[0]->fb_id;
  struct drm_mode_fb_cmd2 fb;
  memset(&fb, 0, sizeof fb);
  fb.fb_id = fb_id;
  if (xioctl(kms.fd, DRM_IOCTL_MODE_GETFB2, &fb) < 0) {
    fprintf(stderr, "panel: HFC GETFB2(%u) failed: %s\n", fb_id, strerror(errno));
    kms_close(&kms);
    return 1;
  }
  uint64_t data_size = (uint64_t)fb.pitches[0] * (uint64_t)fb.height;
  if (fb.width == 0 || fb.height == 0 || fb.width > 4096 || fb.height > 4096 ||
      data_size == 0 || data_size > 64u * 1024u * 1024u || !fb.handles[0]) {
    fprintf(stderr, "panel: HFC FB %u has unexpected geometry %ux%u pitch=%u\n", fb_id, fb.width, fb.height,
            fb.pitches[0]);
    kms_close(&kms);
    return 1;
  }
  struct drm_prime_handle ph;
  memset(&ph, 0, sizeof ph);
  ph.handle = fb.handles[0];
  ph.flags = O_RDWR | O_CLOEXEC;
  ph.fd = -1;
  if (xioctl(kms.fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph) < 0 || ph.fd < 0) {
    fprintf(stderr, "panel: HFC PRIME_HANDLE_TO_FD failed: %s\n", strerror(errno));
    kms_close(&kms);
    return 1;
  }
  void* map = mmap(NULL, (size_t)data_size, PROT_READ, MAP_SHARED, ph.fd, 0);
  if (map == MAP_FAILED) {
    fprintf(stderr, "panel: HFC mmap failed: %s\n", strerror(errno));
    close(ph.fd);
    kms_close(&kms);
    return 1;
  }
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) {
    fprintf(stderr, "panel: cannot write HFC snapshot %s: %s\n", path, strerror(errno));
    munmap(map, (size_t)data_size);
    close(ph.fd);
    kms_close(&kms);
    return 1;
  }
  uint8_t hdr[24];
  memcpy(hdr, "HHFC", 4);
  put_le32(hdr + 4, 1);
  put_le32(hdr + 8, fb.width);
  put_le32(hdr + 12, fb.height);
  put_le32(hdr + 16, fb.pitches[0]);
  put_le32(hdr + 20, fb.pixel_format);
  int ok = write_all_fd(fd, hdr, sizeof hdr);
  uint8_t nbuf[8];
  put_le32(nbuf, (uint32_t)ns);
  put_le32(nbuf + 4, (uint32_t)data_size);
  ok = ok && write_all_fd(fd, nbuf, sizeof nbuf);
  for (int i = 0; i < ns && ok; i++) {
    HfcPlane hp;
    memset(&hp, 0, sizeof hp);
    Plane* pl = skips[i];
    hp.plane_id = pl->id;
    hp.src_x = pl->orig_src_x; hp.src_y = pl->orig_src_y;
    hp.src_w = pl->orig_src_w; hp.src_h = pl->orig_src_h;
    hp.dst_x = (uint32_t)pl->orig_dst_x; hp.dst_y = (uint32_t)pl->orig_dst_y;
    hp.dst_w = (uint32_t)pl->orig_dst_w; hp.dst_h = (uint32_t)pl->orig_dst_h;
    hp.zpos = pl->orig_zpos; hp.alpha = pl->orig_alpha; hp.rotation = pl->orig_rotation;
    hp.blend_op = pl->orig_blend; hp.multirect_mode = pl->orig_multirect;
    hp.has_multirect = pl->has_multirect;
    uint8_t eb[4 + 4 * 8 + 4 * 4 + 5 * 8];
    memset(eb, 0, sizeof eb);
    size_t o = 0;
    put_le32(eb + o, hp.plane_id); o += 4;
    put_le64(eb + o, hp.src_x); o += 8; put_le64(eb + o, hp.src_y); o += 8;
    put_le64(eb + o, hp.src_w); o += 8; put_le64(eb + o, hp.src_h); o += 8;
    put_le32(eb + o, hp.dst_x); o += 4; put_le32(eb + o, hp.dst_y); o += 4;
    put_le32(eb + o, hp.dst_w); o += 4; put_le32(eb + o, hp.dst_h); o += 4;
    put_le64(eb + o, hp.zpos); o += 8; put_le64(eb + o, hp.alpha); o += 8;
    put_le64(eb + o, hp.rotation); o += 8; put_le64(eb + o, hp.blend_op); o += 8;
    put_le64(eb + o, hp.has_multirect ? hp.multirect_mode : UINT64_MAX); o += 8;
    ok = write_all_fd(fd, eb, o);
    fprintf(stderr, "panel: HFC plane %u %s src=%llu,%llu %llux%llu dst=%ux%u+%u+%u blend=%llu multirect=%s%llu\n",
            pl->id, pl->virt ? "virt" : "real", (unsigned long long)hp.src_x, (unsigned long long)hp.src_y,
            (unsigned long long)(hp.src_w >> 16), (unsigned long long)(hp.src_h >> 16), hp.dst_w, hp.dst_h,
            hp.dst_x, hp.dst_y, (unsigned long long)hp.blend_op, hp.has_multirect ? "" : "none/",
            (unsigned long long)(hp.has_multirect ? hp.multirect_mode : 0));
  }
  if (ok) ok = write_all_fd(fd, map, (size_t)data_size);
  close(fd);
  munmap(map, (size_t)data_size);
  close(ph.fd);
  kms_close(&kms);
  if (!ok) {
    fprintf(stderr, "panel: HFC snapshot write failed: %s\n", strerror(errno));
    return 1;
  }
  fprintf(stderr, "panel: HFC snapshot saved to %s (fb %ux%u pitch=%u format=0x%x, %llu bytes, %d planes)\n",
          path, fb.width, fb.height, fb.pitches[0], fb.pixel_format, (unsigned long long)data_size, ns);
  return 0;
}

static int hfc_load(const char* path) {
  hfc_free();
  uint8_t* buf = NULL;
  size_t len = 0;
  if (!read_file_all(path, &buf, &len)) {
    fprintf(stderr, "panel: HFC snapshot read failed: %s\n", path);
    return 0;
  }
  if (len < 32 || memcmp(buf, "HHFC", 4) != 0 || get_le32(buf + 4) != 1) {
    fprintf(stderr, "panel: HFC snapshot header invalid (%zu bytes)\n", len);
    free(buf);
    return 0;
  }
  g_hfc.fb_w = get_le32(buf + 8);
  g_hfc.fb_h = get_le32(buf + 12);
  g_hfc.pitch = get_le32(buf + 16);
  g_hfc.format = get_le32(buf + 20);
  uint32_t nplanes = get_le32(buf + 24);
  uint32_t data_size = get_le32(buf + 28);
  size_t off = 32;
  if (g_hfc.fb_w == 0 || g_hfc.fb_h == 0 || g_hfc.fb_w > 4096 || g_hfc.fb_h > 4096 || g_hfc.pitch < g_hfc.fb_w * 4u ||
      !g_hfc.format || nplanes == 0 || nplanes > 2 || data_size == 0 ||
      data_size != g_hfc.pitch * g_hfc.fb_h || data_size > 64u * 1024u * 1024u) {
    fprintf(stderr, "panel: HFC snapshot geometry invalid (%ux%u pitch=%u fmt=0x%x planes=%u data=%u len=%zu)\n",
            g_hfc.fb_w, g_hfc.fb_h, g_hfc.pitch, g_hfc.format, nplanes, data_size, len);
    free(buf);
    return 0;
  }
  for (uint32_t i = 0; i < nplanes; i++) {
    if (off + 4 + 4 * 8 + 4 * 4 + 5 * 8 > len) { free(buf); return 0; }
    HfcPlane* hp = &g_hfc.planes[i];
    memset(hp, 0, sizeof *hp);
    hp->plane_id = get_le32(buf + off); off += 4;
    hp->src_x = get_le64(buf + off); off += 8; hp->src_y = get_le64(buf + off); off += 8;
    hp->src_w = get_le64(buf + off); off += 8; hp->src_h = get_le64(buf + off); off += 8;
    hp->dst_x = get_le32(buf + off); off += 4; hp->dst_y = get_le32(buf + off); off += 4;
    hp->dst_w = get_le32(buf + off); off += 4; hp->dst_h = get_le32(buf + off); off += 4;
    hp->zpos = get_le64(buf + off); off += 8; hp->alpha = get_le64(buf + off); off += 8;
    hp->rotation = get_le64(buf + off); off += 8; hp->blend_op = get_le64(buf + off); off += 8;
    uint64_t mm = get_le64(buf + off); off += 8;
    if (mm != UINT64_MAX) { hp->has_multirect = 1; hp->multirect_mode = mm; }
  }
  if (off + data_size > len) {
    fprintf(stderr, "panel: HFC snapshot truncated (need %zu, have %zu)\n", off + (size_t)data_size, len);
    free(buf);
    return 0;
  }
  g_hfc.pixels = malloc(data_size);
  if (!g_hfc.pixels) { free(buf); return 0; }
  memcpy(g_hfc.pixels, buf + off, data_size);
  g_hfc.data_size = data_size;
  g_hfc.nplanes = (int)nplanes;
  g_hfc.loaded = 1;
  free(buf);
  return 1;
}

static void kms_close(Kms* k) {
  if (k->mode_blob) {
    struct drm_mode_destroy_blob db;
    memset(&db, 0, sizeof db);
    db.blob_id = k->mode_blob;
    xioctl(k->fd, DRM_IOCTL_MODE_DESTROYPROPBLOB, &db);
    k->mode_blob = 0;
  }
  for (int i = 0; i < 3; i++) if (k->fb[i].handle) kms_destroy_fb(k, &k->fb[i]);
  if (k->hfc_fb.handle) kms_destroy_fb(k, &k->hfc_fb);
  if (k->fd >= 0) close(k->fd);
  k->fd = -1;
}

// Arrays builder for atomic commits.
typedef struct {
  uint32_t objs[64];
  uint32_t counts[64];
  uint32_t props[512];
  uint64_t vals[512];
  int no, np;
} AtomicArrays;

static void aa_reset(AtomicArrays* a) { memset(a, 0, sizeof *a); }

static int aa_obj(AtomicArrays* a, uint32_t obj, int nprops, const uint32_t* p, const uint64_t* v) {
  if (a->no >= 64 || a->np + nprops > 512) return 0;
  a->objs[a->no] = obj;
  a->counts[a->no] = (uint32_t)nprops;
  a->no++;
  for (int i = 0; i < nprops; i++) {
    a->props[a->np] = p[i];
    a->vals[a->np] = v[i];
    a->np++;
  }
  return 1;
}

typedef struct {
  uint32_t props[64];
  uint64_t vals[64];
  int n;
} PairList;

static void pl_add(PairList* l, uint32_t prop, uint64_t val) {
  if (l->n < 64) { l->props[l->n] = prop; l->vals[l->n] = val; l->n++; }
}

static void plane_props_rect(Plane* pl, uint32_t crtc, uint32_t fb,
                             uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh,
                             uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh,
                             int normalize, int zpos_right, PairList* out) {
  out->n = 0;
  pl_add(out, pl->fb_prop, fb);
  pl_add(out, pl->crtc_prop, crtc);
  pl_add(out, pl->src_x_prop, (uint64_t)sx << 16);
  pl_add(out, pl->src_y_prop, (uint64_t)sy << 16);
  pl_add(out, pl->src_w_prop, (uint64_t)sw << 16);
  pl_add(out, pl->src_h_prop, (uint64_t)sh << 16);
  pl_add(out, pl->dst_x_prop, dx);
  pl_add(out, pl->dst_y_prop, dy);
  pl_add(out, pl->dst_w_prop, dw);
  pl_add(out, pl->dst_h_prop, dh);
  if (normalize) {
    if (pl->zpos_prop) pl_add(out, pl->zpos_prop, (uint64_t)zpos_right);
    if (pl->alpha_prop) pl_add(out, pl->alpha_prop, pl->alpha_max);
    if (pl->blend_prop) pl_add(out, pl->blend_prop, pl->blend_opaque);
    if (pl->multirect_prop) pl_add(out, pl->multirect_prop, pl->multirect_none);
    if (pl->rotation_prop) pl_add(out, pl->rotation_prop, pl->rotation_0);
  }
}

static int append_present_planes(Kms* k, Plane* left, Plane* right, int split, int zpos_right,
                                 uint32_t fb, uint32_t lsrc, int include_norm, AtomicArrays* a) {
  PairList pl;
  if (split && right) {
    uint32_t half = (uint32_t)k->panel_w / 2;
    if (lsrc < 1) lsrc = 1;
    if (lsrc >= (uint32_t)k->fb_w) lsrc = (uint32_t)k->fb_w / 2;
    // Keep both halves at the same scale: split the destination at the same fraction
    // of the panel width as the source split, so an even source split (needed by the
    // SDE scaler) does not shift or duplicate the centre column.
    uint32_t dst_left = (uint32_t)(((uint64_t)k->panel_w * lsrc + (uint32_t)k->fb_w / 2) /
                                   (uint32_t)k->fb_w);
    if (dst_left < 1) dst_left = 1;
    if (dst_left >= (uint32_t)k->panel_w) dst_left = (uint32_t)k->panel_w - 1;
    if (dst_left == 0) dst_left = half;
    uint32_t dst_right = (uint32_t)k->panel_w - dst_left;
    plane_props_rect(left, k->crtc, fb, 0, 0, lsrc, (uint32_t)k->fb_h, 0, 0, dst_left,
                     (uint32_t)k->panel_h, include_norm, 0, &pl);
    if (!aa_obj(a, left->id, pl.n, pl.props, pl.vals)) return 0;
    plane_props_rect(right, k->crtc, fb, lsrc, 0, (uint32_t)k->fb_w - lsrc, (uint32_t)k->fb_h,
                     dst_left, 0, dst_right, (uint32_t)k->panel_h, include_norm, zpos_right, &pl);
    if (!aa_obj(a, right->id, pl.n, pl.props, pl.vals)) return 0;
  } else {
    plane_props_rect(left, k->crtc, fb, 0, 0, (uint32_t)k->fb_w, (uint32_t)k->fb_h, 0, 0,
                     (uint32_t)k->panel_w, (uint32_t)k->panel_h, include_norm, 0, &pl);
    if (!aa_obj(a, left->id, pl.n, pl.props, pl.vals)) return 0;
  }
  return 1;
}

static int is_hfc_plane(Kms* k, Plane* p) {
  if (!k->hfc_ready) return 0;
  for (int i = 0; i < g_hfc.nplanes; i++) {
    if (k->hfc_planes[i] == p) return 1;
  }
  return 0;
}

static int append_hfc_planes(Kms* k, AtomicArrays* a) {
  if (!k->hfc_ready) return 1;
  for (int i = 0; i < g_hfc.nplanes; i++) {
    Plane* pl = k->hfc_planes[i];
    HfcPlane* hp = &g_hfc.planes[i];
    if (!pl) return 0;
    PairList l;
    memset(&l, 0, sizeof l);
    pl_add(&l, pl->fb_prop, k->hfc_fb.fb_id);
    pl_add(&l, pl->crtc_prop, k->crtc);
    pl_add(&l, pl->src_x_prop, hp->src_x);
    pl_add(&l, pl->src_y_prop, hp->src_y);
    pl_add(&l, pl->src_w_prop, hp->src_w);
    pl_add(&l, pl->src_h_prop, hp->src_h);
    pl_add(&l, pl->dst_x_prop, hp->dst_x);
    pl_add(&l, pl->dst_y_prop, hp->dst_y);
    pl_add(&l, pl->dst_w_prop, hp->dst_w);
    pl_add(&l, pl->dst_h_prop, hp->dst_h);
    if (pl->zpos_prop) pl_add(&l, pl->zpos_prop, hp->zpos);
    if (pl->alpha_prop) pl_add(&l, pl->alpha_prop, hp->alpha);
    if (pl->rotation_prop) pl_add(&l, pl->rotation_prop, hp->rotation);
    if (pl->blend_prop) pl_add(&l, pl->blend_prop, hp->blend_op);
    if (pl->multirect_prop && hp->has_multirect) pl_add(&l, pl->multirect_prop, hp->multirect_mode);
    if (!aa_obj(a, pl->id, l.n, l.props, l.vals)) return 0;
  }
  return 1;
}

static int atomic_ioctl(Kms* k, AtomicArrays* a, uint32_t flags) {
  struct drm_mode_atomic at;
  memset(&at, 0, sizeof at);
  at.flags = flags;
  at.count_objs = (uint32_t)a->no;
  at.objs_ptr = (uintptr_t)a->objs;
  at.count_props_ptr = (uintptr_t)a->counts;
  at.props_ptr = (uintptr_t)a->props;
  at.prop_values_ptr = (uintptr_t)a->vals;
  return xioctl(k->fd, DRM_IOCTL_MODE_ATOMIC, &at);
}

// Combined modeset (connector + crtc + planes, disabling other planes bound to our CRTC).
static int build_combined_geom(Kms* k, Plane* left, Plane* right, int split, int zpos_right, uint32_t fb,
                               uint32_t blob, int include_cp, uint32_t lsrc, int include_norm,
                               AtomicArrays* a) {
  aa_reset(a);
  uint32_t cp[2]; uint64_t cv[2]; int cn = 0;
  cp[cn] = k->conn_crtc_prop; cv[cn] = k->crtc; cn++;
  if (k->conn_ft_prop) { cp[cn] = k->conn_ft_prop; cv[cn] = k->conn_ft_val; cn++; }
  if (!aa_obj(a, k->conn, cn, cp, cv)) return 0;
  uint32_t rp[64]; uint64_t rv[64]; int rn = 0;
  rp[rn] = k->crtc_active_prop; rv[rn] = 1; rn++;
  rp[rn] = k->crtc_mode_prop; rv[rn] = blob; rn++;
  if (include_cp) {
    for (int i = 0; i < k->nsaved_cp && rn < 64; i++) {
      rp[rn] = k->saved_cp[i].id;
      rv[rn] = k->saved_cp[i].val;
      rn++;
    }
  }
  if (!aa_obj(a, k->crtc, rn, rp, rv)) return 0;
  if (!append_present_planes(k, left, right, split, zpos_right, fb, lsrc, include_norm, a)) return 0;
  if (!append_hfc_planes(k, a)) return 0;
  for (int i = 0; i < k->nplanes; i++) {
    Plane* o = &k->planes[i];
    if (o == left || (split && o == right) || is_hfc_plane(k, o)) continue;
    if (!o->orig_crtc_bound) continue;
    uint32_t p[2] = { o->fb_prop, o->crtc_prop };
    uint64_t v[2] = { 0, 0 };
    if (!aa_obj(a, o->id, 2, p, v)) return 0;
  }
  return 1;
}

static int build_combined(Kms* k, Plane* left, Plane* right, int split, int zpos_right, uint32_t fb, uint32_t blob,
                          int include_cp, AtomicArrays* a) {
  return build_combined_geom(k, left, right, split, zpos_right, fb, blob, include_cp, k->src_split,
                             k->include_norm, a);
}

static int build_reset(Kms* k, Plane* left, Plane* right, int split, AtomicArrays* a) {
  aa_reset(a);
  uint32_t cp[1] = { k->conn_crtc_prop }; uint64_t cv[1] = { 0 };
  if (!aa_obj(a, k->conn, 1, cp, cv)) return 0;
  uint32_t rp[2] = { k->crtc_active_prop, k->crtc_mode_prop };
  uint64_t rv[2] = { 0, 0 };
  if (!aa_obj(a, k->crtc, 2, rp, rv)) return 0;
  for (int i = 0; i < k->nplanes; i++) {
    Plane* o = &k->planes[i];
    int involved = o->orig_crtc_bound || o == left || (split && o == right) || is_hfc_plane(k, o);
    if (!involved) continue;
    uint32_t p[2] = { o->fb_prop, o->crtc_prop };
    uint64_t v[2] = { 0, 0 };
    if (!aa_obj(a, o->id, 2, p, v)) return 0;
  }
  return 1;
}

static int build_mode_only(Kms* k, uint32_t blob, int include_cp, AtomicArrays* a) {
  aa_reset(a);
  uint32_t cp[2]; uint64_t cv[2]; int cn = 0;
  cp[cn] = k->conn_crtc_prop; cv[cn] = k->crtc; cn++;
  if (k->conn_ft_prop) { cp[cn] = k->conn_ft_prop; cv[cn] = k->conn_ft_val; cn++; }
  if (!aa_obj(a, k->conn, cn, cp, cv)) return 0;
  uint32_t rp[64]; uint64_t rv[64]; int rn = 0;
  rp[rn] = k->crtc_active_prop; rv[rn] = 1; rn++;
  rp[rn] = k->crtc_mode_prop; rv[rn] = blob; rn++;
  if (include_cp) {
    for (int i = 0; i < k->nsaved_cp && rn < 64; i++) {
      rp[rn] = k->saved_cp[i].id;
      rv[rn] = k->saved_cp[i].val;
      rn++;
    }
  }
  return aa_obj(a, k->crtc, rn, rp, rv);
}

static int build_attach_geom(Kms* k, Plane* left, Plane* right, int split, int zpos_right, uint32_t fb,
                             int include_cp, uint32_t lsrc, int include_norm, AtomicArrays* a) {
  aa_reset(a);
  if (!append_present_planes(k, left, right, split, zpos_right, fb, lsrc, include_norm, a)) return 0;
  if (!append_hfc_planes(k, a)) return 0;
  // Apply the panel calibration (demura + colour blocks) in the same commit that attaches
  // the skip-blending HFC planes: SDE builds its skip_blend_planes map from this commit first,
  // then applies demura properties, validating the HFC plane geometry against the blob.
  if (include_cp && k->nsaved_cp > 0) {
    uint32_t rp[64]; uint64_t rv[64]; int rn = 0;
    for (int i = 0; i < k->nsaved_cp && rn < 64; i++) {
      rp[rn] = k->saved_cp[i].id;
      rv[rn] = k->saved_cp[i].val;
      rn++;
    }
    if (!aa_obj(a, k->crtc, rn, rp, rv)) return 0;
  }
  return 1;
}

// Candidate pairs in preference order: physical overlay pairs (highest pipe_idx first), then
// primary+overlay, then primary pairs, then single-plane fallbacks.
typedef struct {
  Plane* left;
  Plane* right; // NULL for single-plane
  int split;
  int zpos_right;
} Candidate;

static int build_candidates(Kms* k, Candidate* out, int max) {
  Plane* overlays[16]; int no = 0;
  Plane* primaries[16]; int npr = 0;
  for (int i = 0; i < k->nplanes; i++) {
    Plane* p = &k->planes[i];
    if (p->virt) continue;
    if (p->type == DRM_PLANE_TYPE_OVERLAY && no < 16) overlays[no++] = p;
    if (p->type == DRM_PLANE_TYPE_PRIMARY && npr < 16) primaries[npr++] = p;
  }
  // sort overlays by pipe_idx descending
  for (int i = 0; i < no; i++) {
    for (int j = i + 1; j < no; j++) {
      if (overlays[j]->pipe_idx > overlays[i]->pipe_idx) {
        Plane* t = overlays[i]; overlays[i] = overlays[j]; overlays[j] = t;
      }
    }
  }
  for (int i = 0; i < npr; i++) {
    for (int j = i + 1; j < npr; j++) {
      if (primaries[j]->pipe_idx < primaries[i]->pipe_idx) {
        Plane* t = primaries[i]; primaries[i] = primaries[j]; primaries[j] = t;
      }
    }
  }
  int n = 0;
#define ADD(L, R, SPLIT, ZR) do { if (n < max) { out[n].left = (L); out[n].right = (R); out[n].split = (SPLIT); out[n].zpos_right = (ZR); n++; } } while (0)
#define ADD_PRIMARY_PAIRS() do { \
    for (int i = 0; i < npr; i++) \
      for (int j = i + 1; j < npr; j++) { \
        ADD(primaries[i], primaries[j], 1, 0); \
        ADD(primaries[j], primaries[i], 1, 0); \
      } \
  } while (0)
#define ADD_PRIMARY_PAIRS_DISTINCT() do { \
    for (int i = 0; i < npr; i++) \
      for (int j = i + 1; j < npr; j++) { \
        if (primaries[i]->pipe_idx == primaries[j]->pipe_idx) continue; \
        ADD(primaries[i], primaries[j], 1, 0); \
        ADD(primaries[j], primaries[i], 1, 0); \
      } \
  } while (0)
#define ADD_PRIMARY_OVERLAY() do { \
    for (int i = 0; i < npr; i++) \
      for (int j = 0; j < no; j++) { \
        ADD(primaries[i], overlays[j], 1, 0); \
        ADD(overlays[j], primaries[i], 1, 0); \
      } \
  } while (0)
#define ADD_OVERLAY_PAIRS() do { \
    for (int i = 0; i < no; i++) \
      for (int j = i + 1; j < no; j++) { \
        ADD(overlays[i], overlays[j], 1, 0); \
        ADD(overlays[j], overlays[i], 1, 0); \
      } \
  } while (0)
  if (k->fast_panel) {
    // A single full-width plane avoids any centre split seam. Try it first; the SDE
    // split-plane pair stays as the fallback for pipes that cannot scale 1170->1200 in one.
    for (int i = 0; i < npr; i++) ADD(primaries[i], NULL, 0, 0);
    for (int i = 0; i < no; i++) ADD(overlays[i], NULL, 0, 0);
    ADD_PRIMARY_PAIRS_DISTINCT();
    ADD_PRIMARY_OVERLAY();
    ADD_OVERLAY_PAIRS();
  } else {
    ADD_OVERLAY_PAIRS();
    ADD_PRIMARY_OVERLAY();
    ADD_PRIMARY_PAIRS();
    for (int i = 0; i < no; i++) ADD(overlays[i], NULL, 0, 0);
    for (int i = 0; i < npr; i++) ADD(primaries[i], NULL, 0, 0);
  }
#undef ADD
#undef ADD_PRIMARY_PAIRS
#undef ADD_PRIMARY_PAIRS_DISTINCT
#undef ADD_PRIMARY_OVERLAY
#undef ADD_OVERLAY_PAIRS
  return n;
}

static int geometry_candidates(Kms* k, Candidate* c, uint32_t* lsrcs, int* norms, int max) {
  int n = 0;
  if (k->fast_panel && c->split && c->right) {
    uint32_t base = (uint32_t)k->fb_w / 2;
    uint32_t up = (base + 1u) & ~1u;
    uint32_t down = base & ~1u;
    uint32_t ls[6] = {up, down, base, up, down, base};
    int ns[6] = {1, 1, 1, 0, 0, 0};
    for (int i = 0; i < 6 && n < max; i++) {
      if (ls[i] < 1 || ls[i] >= (uint32_t)k->fb_w) continue;
      lsrcs[n] = ls[i];
      norms[n] = ns[i];
      n++;
    }
  } else {
    uint32_t lsrc = c->split ? (uint32_t)k->fb_w / 2 : 1;
    if (c->split && (lsrc < 1 || lsrc >= (uint32_t)k->fb_w)) lsrc = 1;
    lsrcs[n] = lsrc;
    norms[n] = c->split ? 1 : 0;
    n++;
  }
  return n;
}

static int kms_modeset(Kms* k) {
  if (xioctl(k->fd, DRM_IOCTL_SET_MASTER, 0) < 0) {
    fprintf(stderr, "panel: SET_MASTER failed: %s (composer/SurfaceFlinger still holds DRM?)\n", strerror(errno));
    return 0;
  }
  for (int fi = 0; fi < k->fb_count; fi++) {
    uint32_t alloc_w = (uint32_t)k->fb_w;
    if (k->fast_panel) {
      // Match the guest IOSurface's 256-byte-aligned row stride (1170x4 -> 4864) so
      // the panel link can receive a frame straight from the held front surface.
      alloc_w = (((uint32_t)k->fb_w * 4u + 255u) & ~255u) / 4u;
    }
    if (!kms_create_fb_geom(k, &k->fb[fi], (uint32_t)k->fb_w, alloc_w, (uint32_t)k->fb_h, k->fb_format))
      return 0;
  }
  if (k->fast_panel) {
    fprintf(stderr, "panel: fast panel buffers %dx%d fmt=XRGB8888 raw-BGRA x%d pitch=%u (SDE hardware scaler)\n",
            k->fb_w, k->fb_h, k->fb_count, k->fb[0].pitch);
  }
  struct drm_mode_create_blob cb;
  memset(&cb, 0, sizeof cb);
  cb.data = (uintptr_t)&k->mode;
  cb.length = sizeof k->mode;
  if (xioctl(k->fd, DRM_IOCTL_MODE_CREATEPROPBLOB, &cb) < 0 || !cb.blob_id) {
    fprintf(stderr, "panel: CREATEPROPBLOB failed: %s\n", strerror(errno));
    return 0;
  }
  k->mode_blob = cb.blob_id;
  fprintf(stderr, "panel: KMS connector=%u crtc=%u mode=\"%s\" %dx%d@%u planes=%d calib_props=%d hfc=%s\n", k->conn,
          k->crtc, k->mode.name, k->panel_w, k->panel_h, k->mode.vrefresh, k->nplanes, k->nsaved_cp,
          k->hfc_ready ? "yes" : "no");
  for (int i = 0; i < k->nsaved_cp; i++) {
    fprintf(stderr, "panel: calib %s=%llu\n", k->saved_cp[i].name, (unsigned long long)k->saved_cp[i].val);
  }

  Candidate cands[96];
  int nc = build_candidates(k, cands, 96);
  // We are the only DRM master here, so follow the atomic sequence proven by Qualcomm SDE
  // bring-up: reset the CRTC (disable old planes/connector), activate the mode alone, then
  // attach the paired planes to the new framebuffer. Each step is TEST_ONLY-checked first.
  int committed = 0;
  AtomicArrays a;
  for (int i = 0; i < nc && !committed; i++) {
    int zrs[2] = { cands[i].zpos_right, 1 };
    int nz = cands[i].split ? 2 : 1;
    for (int zi = 0; zi < nz && !committed; zi++) {
      Candidate c = cands[i];
      c.zpos_right = c.split ? zrs[zi] : 0;
      // Reset CRTC state (safe to repeat for each candidate).
      build_reset(k, c.left, c.right, c.split, &a);
      if (atomic_ioctl(k, &a, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET) != 0) {
        fprintf(stderr, "panel: candidate %s L=%u R=%u: reset TEST_ONLY failed: %s\n", c.split ? "split" : "single",
                c.left->id, c.right ? c.right->id : 0, strerror(errno));
        continue;
      }
      if (atomic_ioctl(k, &a, DRM_MODE_ATOMIC_ALLOW_MODESET) != 0) {
        fprintf(stderr, "panel: candidate %s L=%u R=%u: reset commit failed: %s\n", c.split ? "split" : "single",
                c.left->id, c.right ? c.right->id : 0, strerror(errno));
        continue;
      }
      // Activate the mode without color-processing/demura properties first: the HFC skip
      // planes are not attached yet, so demura cannot be armed in this commit.
      build_mode_only(k, k->mode_blob, 0, &a);
      if (atomic_ioctl(k, &a, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET) != 0 ||
          atomic_ioctl(k, &a, DRM_MODE_ATOMIC_ALLOW_MODESET) != 0) {
        fprintf(stderr, "panel: candidate %s L=%u R=%u: mode-only failed: %s\n", c.split ? "split" : "single",
                c.left->id, c.right ? c.right->id : 0, strerror(errno));
        continue;
      }
      fprintf(stderr, "panel: mode-only committed\n");
      // Attach main split planes + HFC skip planes + calibration properties in one commit
      // so SDE sees the valid skip_blend_planes map when it applies demura.
      uint32_t lsrc_opts[8];
      int norm_opts[8];
      int ngeom = geometry_candidates(k, &c, lsrc_opts, norm_opts, 8);
      for (int gi = 0; gi < ngeom && !committed; gi++) {
        int cp_mode = k->nsaved_cp > 0;
        int attach_ok = 0;
        while (!attach_ok) {
          build_attach_geom(k, c.left, c.right, c.split, c.zpos_right, k->fb[0].fb_id, cp_mode,
                            lsrc_opts[gi], norm_opts[gi], &a);
          errno = 0;
          if (atomic_ioctl(k, &a, DRM_MODE_ATOMIC_TEST_ONLY) == 0) {
            attach_ok = 1;
            break;
          }
          int attach_err = errno;
          if (cp_mode) {
            fprintf(stderr, "panel: attach with calib props TEST_ONLY failed: %s; retrying without calibration\n",
                    strerror(attach_err));
            cp_mode = 0;
            continue;
          }
          fprintf(stderr, "panel: candidate %s L=%u R=%u zr=%d geom=%u/%d: attach TEST_ONLY failed: %s\n",
                  c.split ? "split" : "single", c.left->id, c.right ? c.right->id : 0, c.zpos_right,
                  lsrc_opts[gi], norm_opts[gi], strerror(attach_err));
          break;
        }
        if (!attach_ok) continue;
        if (atomic_ioctl(k, &a, 0) != 0) {
          fprintf(stderr, "panel: candidate %s L=%u R=%u zr=%d geom=%u/%d: attach commit failed: %s\n",
                  c.split ? "split" : "single", c.left->id, c.right ? c.right->id : 0, c.zpos_right,
                  lsrc_opts[gi], norm_opts[gi], strerror(errno));
          continue;
        }
        fprintf(stderr, "panel: modeset ok (%s L=%u R=%u zr=%d geom=%u/%d calib=%s hfc=%s)\n",
                c.split ? "split" : "single", c.left->id, c.right ? c.right->id : 0, c.zpos_right,
                lsrc_opts[gi], norm_opts[gi], cp_mode ? "yes" : "no", k->hfc_ready ? "yes" : "no");
        k->left = c.left;
        k->right = c.right;
        k->split = c.split;
        k->src_split = lsrc_opts[gi];
        k->include_norm = norm_opts[gi];
        committed = 1;
      }
    }
  }
  if (!committed) {
    // Fallback: combined modeset commit for the preferred candidate(s).
    for (int i = 0; i < nc && !committed; i++) {
      Candidate c = cands[i];
      uint32_t lsrc_opts[8];
      int norm_opts[8];
      int ngeom = geometry_candidates(k, &c, lsrc_opts, norm_opts, 8);
      for (int gi = 0; gi < ngeom && !committed; gi++) {
        for (int cp_mode = k->nsaved_cp > 0 ? 1 : 0; cp_mode >= 0 && !committed; cp_mode--) {
          build_combined_geom(k, c.left, c.right, c.split, c.zpos_right, k->fb[0].fb_id, k->mode_blob, cp_mode,
                              lsrc_opts[gi], norm_opts[gi], &a);
          if (atomic_ioctl(k, &a, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET) != 0) continue;
          if (atomic_ioctl(k, &a, DRM_MODE_ATOMIC_ALLOW_MODESET) != 0) continue;
          fprintf(stderr, "panel: combined modeset ok (%s L=%u R=%u geom=%u/%d calib=%s)\n",
                  c.split ? "split" : "single", c.left->id, c.right ? c.right->id : 0,
                  lsrc_opts[gi], norm_opts[gi], cp_mode ? "yes" : "no");
          k->left = c.left;
          k->right = c.right;
          k->split = c.split;
          k->src_split = lsrc_opts[gi];
          k->include_norm = norm_opts[gi];
          committed = 1;
        }
      }
    }
  }
  if (!committed) {
    fprintf(stderr, "panel: no atomic modeset candidate succeeded\n");
    return 0;
  }
  k->front = 0;
  k->back = 1;
  k->fb_next = k->fast_panel ? 1 : 0;
  k->pending_n = 0;
  memset(k->fb_pending, 0, sizeof k->fb_pending);
  k->initial_front_pending = k->fast_panel;
  if (k->fast_panel) k->fb_pending[0] = 1;  // fb[0] is on glass until the first flip event
  k->display_ready = 1;
  return 1;
}

static int kms_test_only_check(Kms* k) {
  // Safe diagnostic: creates a dummy framebuffer and runs only ATOMIC_TEST_ONLY (no SET_MASTER,
  // no commits, no modeset). It never changes what is on screen.
  if (!kms_create_fb(k, &k->fb[0], (uint32_t)k->fb_w, (uint32_t)k->fb_h, k->fb_format)) return 1;
  struct drm_mode_create_blob cb;
  memset(&cb, 0, sizeof cb);
  cb.data = (uintptr_t)&k->mode;
  cb.length = sizeof k->mode;
  if (xioctl(k->fd, DRM_IOCTL_MODE_CREATEPROPBLOB, &cb) < 0 || !cb.blob_id) {
    fprintf(stderr, "check: CREATEPROPBLOB failed: %s\n", strerror(errno));
    kms_destroy_fb(k, &k->fb[0]);
    return 1;
  }
  k->mode_blob = cb.blob_id;
  fprintf(stderr, "check: connector=%u crtc=%u mode=\"%s\" %dx%d@%u planes=%d (TEST_ONLY only)\n", k->conn,
          k->crtc, k->mode.name, k->panel_w, k->panel_h, k->mode.vrefresh, k->nplanes);
  for (int i = 0; i < k->nplanes; i++) {
    Plane* p = &k->planes[i];
    fprintf(stderr, "check: plane %u type=%llu virt=%d pipe=%d orig_crtc=%d orig_dst=%llux%llu+%llu+%llu\n", p->id,
            (unsigned long long)p->type, p->virt, p->pipe_idx, p->orig_crtc_bound,
            (unsigned long long)p->orig_dst_w, (unsigned long long)p->orig_dst_h,
            (unsigned long long)p->orig_dst_x, (unsigned long long)p->orig_dst_y);
  }
  Candidate cands[96];
  int nc = build_candidates(k, cands, 96);
  int ok = 0;
  for (int i = 0; i < nc; i++) {
    Candidate c = cands[i];
    AtomicArrays a;
    build_combined(k, c.left, c.right, c.split, 0, k->fb[0].fb_id, k->mode_blob, 1, &a);
    errno = 0;
    int r = atomic_ioctl(k, &a, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET);
    int e = errno;
    fprintf(stderr, "check: %s L=%u R=%u zr=0 -> %s%s%s\n", c.split ? "split" : "single", c.left->id,
            c.right ? c.right->id : 0, r == 0 ? "OK" : "FAIL", r == 0 ? "" : " ", r == 0 ? "" : strerror(e));
    if (r == 0) ok = 1;
    if (c.split) {
      build_combined(k, c.left, c.right, 1, 1, k->fb[0].fb_id, k->mode_blob, 1, &a);
      errno = 0;
      r = atomic_ioctl(k, &a, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET);
      e = errno;
      fprintf(stderr, "check: split L=%u R=%u zr=1 -> %s%s%s\n", c.left->id, c.right->id, r == 0 ? "OK" : "FAIL",
              r == 0 ? "" : " ", r == 0 ? "" : strerror(e));
      if (r == 0) ok = 1;
    }
  }
  fprintf(stderr, "check: result=%s\n", ok ? "some-candidate-ok" : "no-candidate-ok");
  kms_destroy_fb(k, &k->fb[0]);
  return ok ? 0 : 2;
}

// ---------------------------------------------------------------------------
// Panel link protocol
// ---------------------------------------------------------------------------
#define PL_MAGIC_FRAME 0x42464449u      // IDFB: packed rows
#define PL_MAGIC_RAW 0x46504449u        // IDPF: ask patched iKernel for raw BGRA8 frames
#define PL_MAGIC_RAW_FRAME 0x52464449u  // IDFR: raw BGRA8 rows padded to fb pitch
#define PL_MAGIC_POWER 0x57504449u  // IDPW
#define PL_MAGIC_TIME 0x4D544449u   // IDTM
#define PL_MAGIC_TOUCH 0x43544449u  // IDTC
#define PL_MAGIC_KEY 0x594B4449u    // IDKY
#define PL_MAX_FRAME_BYTES (64u * 1024u * 1024u)

static uint32_t rd32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void wr32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void wr64(uint8_t* p, uint64_t v) {
  wr32(p, (uint32_t)v);
  wr32(p + 4, (uint32_t)(v >> 32));
}

static int read_full(int fd, void* buf, size_t len) {
  uint8_t* p = buf;
  size_t got = 0;
  while (got < len) {
    ssize_t r = recv(fd, p + got, len - got, 0);
    if (r < 0) {
      if (errno == EINTR) continue;
      return 0;
    }
    if (r == 0) return 0;
    got += (size_t)r;
  }
  return 1;
}

// Receive packed rows straight into a strided mmap framebuffer (no staging copy).
static int read_full_strided(int fd, uint8_t* dst, size_t row_bytes, uint32_t rows, size_t pitch) {
  enum { kMaxIov = 256 };
  struct iovec iov[kMaxIov];
  uint32_t y = 0;
  while (y < rows) {
    int n = 0;
    while (y < rows && n < kMaxIov) {
      iov[n].iov_base = dst + (size_t)y * pitch;
      iov[n].iov_len = row_bytes;
      n++;
      y++;
    }
    int idx = 0;
    while (idx < n) {
      struct msghdr msg;
      memset(&msg, 0, sizeof msg);
      msg.msg_iov = &iov[idx];
      msg.msg_iovlen = (size_t)(n - idx);
      ssize_t r;
      do r = recvmsg(fd, &msg, MSG_WAITALL);
      while (r < 0 && errno == EINTR);
      if (r <= 0) return 0;
      size_t left = (size_t)r;
      while (idx < n && left >= iov[idx].iov_len) {
        left -= iov[idx].iov_len;
        idx++;
      }
      if (idx < n && left > 0) {
        iov[idx].iov_base = (uint8_t*)iov[idx].iov_base + left;
        iov[idx].iov_len -= left;
      }
    }
  }
  return 1;
}

static int write_all(int fd, const void* buf, size_t len) {
  const uint8_t* p = buf;
  size_t sent = 0;
  while (sent < len) {
    ssize_t r = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
    if (r < 0) {
      if (errno == EINTR) continue;
      return 0;
    }
    sent += (size_t)r;
  }
  return 1;
}

// Scale RGBA frame (src_w x src_h) into the XRGB8888 dumb framebuffer (panel_w x panel_h),
// preserving the guest aspect ratio (letterboxed/pillarboxed in black when the aspects differ).
static void scale_rgba_to_xrgb(const uint8_t* src, int src_w, int src_h, uint32_t* dst, int dst_w, int dst_h,
                               int dst_pitch_px, int swap_rb) {
  if (src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) return;
  int out_w, out_h;
  if ((uint64_t)src_w * (uint64_t)dst_h >= (uint64_t)dst_w * (uint64_t)src_h) {
    // width-limited
    out_w = dst_w;
    out_h = (int)(((uint64_t)src_h * (uint64_t)dst_w + (uint64_t)src_w / 2u) / (uint64_t)src_w);
    if (out_h > dst_h) out_h = dst_h;
  } else {
    // height-limited
    out_h = dst_h;
    out_w = (int)(((uint64_t)src_w * (uint64_t)dst_h + (uint64_t)src_h / 2u) / (uint64_t)src_h);
    if (out_w > dst_w) out_w = dst_w;
  }
  if (out_w < 1) out_w = 1;
  if (out_h < 1) out_h = 1;
  int off_x = (dst_w - out_w) / 2;
  int off_y = (dst_h - out_h) / 2;
  int* xmap = malloc(sizeof(int) * (size_t)out_w);
  int* ymap = malloc(sizeof(int) * (size_t)out_h);
  if (!xmap || !ymap) { free(xmap); free(ymap); return; }
  for (int x = 0; x < out_w; x++) {
    int sx = (int)(((int64_t)x * src_w) / out_w);
    if (sx >= src_w) sx = src_w - 1;
    xmap[x] = sx;
  }
  for (int y = 0; y < out_h; y++) {
    int sy = (int)(((int64_t)y * src_h) / out_h);
    if (sy >= src_h) sy = src_h - 1;
    ymap[y] = sy;
  }
  for (int y = 0; y < out_h; y++) {
    const uint32_t* srow = (const uint32_t*)(src + (size_t)ymap[y] * (size_t)src_w * 4u);
    uint32_t* drow = dst + (size_t)(off_y + y) * (size_t)dst_pitch_px + off_x;
    for (int x = 0; x < out_w; x++) {
      uint32_t in = srow[xmap[x]]; // bytes R,G,B,A in memory
      drow[x] = swap_rb
          ? (((in & 0x000000FFu) << 16) | (in & 0x0000FF00u) | ((in & 0x00FF0000u) >> 16))
          : in;
    }
  }
  free(xmap);
  free(ymap);
}

static int kms_flip(Kms* k) {
  uint32_t fb = k->fb[k->back].fb_id;
  AtomicArrays a;
  aa_reset(&a);
  if (k->split && k->right) {
    uint32_t p2[2] = { k->left->fb_prop, k->right->fb_prop };
    uint64_t v2[2] = { fb, fb };
    if (!aa_obj(&a, k->left->id, 1, p2, v2)) return 0;
    if (!aa_obj(&a, k->right->id, 1, p2 + 1, v2 + 1)) return 0;
  } else {
    uint32_t p1[1] = { k->left->fb_prop };
    uint64_t v1[1] = { fb };
    if (!aa_obj(&a, k->left->id, 1, p1, v1)) return 0;
  }
  // Blocking atomic commit without ALLOW_MODESET; returns once the flip has completed, so
  // the old front buffer is safe to reuse as the next back buffer.
  if (atomic_ioctl(k, &a, 0) < 0) {
    fprintf(stderr, "panel: atomic flip failed: %s\n", strerror(errno));
    return 0;
  }
  int t = k->front;
  k->front = k->back;
  k->back = t;
  return 1;
}

// Read queued DRM events (nonblocking poll timeout) and retire completed flips in order.
static int kms_reap_flips(Kms* k, int timeout_ms) {
  struct pollfd pfd = { .fd = k->fd, .events = POLLIN };
  int pr;
  do pr = poll(&pfd, 1, timeout_ms);
  while (pr < 0 && errno == EINTR);
  if (pr <= 0 || !(pfd.revents & POLLIN)) return 0;
  char buf[512];
  ssize_t n;
  do n = read(k->fd, buf, sizeof buf);
  while (n < 0 && errno == EINTR);
  if (n < (ssize_t)sizeof(struct hio_drm_event)) return 0;
  int reaped = 0;
  size_t off = 0;
  while (off + sizeof(struct hio_drm_event) <= (size_t)n) {
    struct hio_drm_event ev;
    memcpy(&ev, buf + off, sizeof ev);
    if (ev.length < sizeof ev || off + ev.length > (size_t)n) break;
    if (ev.type == DRM_EVENT_FLIP_COMPLETE && k->pending_n > 0) {
      int idx = k->pending_q[0];
      for (int i = 1; i < k->pending_n; i++) k->pending_q[i - 1] = k->pending_q[i];
      k->pending_n--;
      if (idx >= 0 && idx < k->fb_count) k->fb_pending[idx] = 0;
      reaped++;
    }
    off += ev.length;
  }
  if (reaped > 0 && k->initial_front_pending) {
    k->initial_front_pending = 0;
    k->fb_pending[0] = 0;  // the first flip completed: the modeset's fb[0] is off the glass
  }
  return reaped;
}

static int kms_acquire_fb(Kms* k) {
  int idx = k->fb_next;
  int waited = 0;
  while (k->fb_pending[idx]) {
    if (!kms_reap_flips(k, 100)) {
      waited += 100;
      if (waited >= 2000) {
        fprintf(stderr, "panel: fast panel: timed out waiting for a flip event\n");
        return -1;
      }
    }
  }
  k->fb_next = (idx + 1) % k->fb_count;
  return idx;
}

static int kms_flip_fast(Kms* k, int idx) {
  uint32_t fb = k->fb[idx].fb_id;
  AtomicArrays a;
  aa_reset(&a);
  if (k->split && k->right) {
    uint32_t p2[2] = { k->left->fb_prop, k->right->fb_prop };
    uint64_t v2[2] = { fb, fb };
    if (!aa_obj(&a, k->left->id, 1, p2, v2)) return 0;
    if (!aa_obj(&a, k->right->id, 1, p2 + 1, v2 + 1)) return 0;
  } else {
    uint32_t p1[1] = { k->left->fb_prop };
    uint64_t v1[1] = { fb };
    if (!aa_obj(&a, k->left->id, 1, p1, v1)) return 0;
  }
  if (k->pending_n >= 4) {
    fprintf(stderr, "panel: fast panel flip queue full\n");
    return 0;
  }
  if (atomic_ioctl(k, &a, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT) < 0) {
    fprintf(stderr, "panel: fast panel atomic flip failed: %s\n", strerror(errno));
    return 0;
  }
  k->pending_q[k->pending_n++] = idx;
  k->fb_pending[idx] = 1;
  return 1;
}

static void kms_wait_flips(Kms* k) {
  int waited = 0;
  while (k->pending_n > 0) {
    if (kms_reap_flips(k, 100)) {
      waited = 0;
      continue;
    }
    waited += 100;
    if (waited >= 1000) break;
  }
}

// Backlight: HyperOS stops the panel backlight when display services stop, so a takeover
// must restore it. The kernel exposes /sys/class/backlight/panel0-backlight (max 8191).
static char g_backlight_dir[256];
static int g_backlight_max;

static void backlight_init(void) {
  g_backlight_dir[0] = 0;
  g_backlight_max = 0;
  const char* preferred = "/sys/class/backlight/panel0-backlight";
  int maxv = 0;
  char path[320];
  snprintf(path, sizeof path, "%s/max_brightness", preferred);
  FILE* f = fopen(path, "r");
  if (f) {
    if (fscanf(f, "%d", &maxv) != 1) maxv = 0;
    fclose(f);
    if (maxv > 0) {
      snprintf(g_backlight_dir, sizeof g_backlight_dir, "%s", preferred);
      g_backlight_max = maxv;
      return;
    }
  }
  DIR* d = opendir("/sys/class/backlight");
  if (!d) return;
  struct dirent* e;
  while ((e = readdir(d)) != NULL) {
    if (e->d_name[0] == '.') continue;
    snprintf(path, sizeof path, "/sys/class/backlight/%s/max_brightness", e->d_name);
    f = fopen(path, "r");
    if (!f) continue;
    maxv = 0;
    if (fscanf(f, "%d", &maxv) != 1) maxv = 0;
    fclose(f);
    if (maxv > 0) {
      snprintf(g_backlight_dir, sizeof g_backlight_dir, "/sys/class/backlight/%s", e->d_name);
      g_backlight_max = maxv;
      break;
    }
  }
  closedir(d);
}

static void backlight_set_pct(int pct) {
  if (!g_backlight_max || !g_backlight_dir[0]) return;
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  int val = (int)(((long)g_backlight_max * pct + 50) / 100);
  if (pct > 0 && val < 1) val = 1;
  char path[320];
  snprintf(path, sizeof path, "%s/brightness", g_backlight_dir);
  int fd = open(path, O_WRONLY | O_CLOEXEC);
  if (fd < 0) return;
  char buf[32];
  int n = snprintf(buf, sizeof buf, "%d\n", val);
  ssize_t ignored = write(fd, buf, (size_t)n);
  (void)ignored;
  close(fd);
}

static void touch_return_request(const char* path) {
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd >= 0) {
    const char* msg = "return\n";
    ssize_t ignored = write(fd, msg, strlen(msg));
    (void)ignored;
    close(fd);
  }
}

// ---------------------------------------------------------------------------
// Evdev input thread
// ---------------------------------------------------------------------------
typedef struct {
  int sock;
  char return_file[512];
  pthread_mutex_t* lock;
  int touch_fd, up_fd, down_fd, power_fd;
  int max_x, max_y;
  volatile sig_atomic_t* stop;
} InputCtx;

static int ev_has_bit(const uint8_t* bits, int bit) {
  return (bits[bit / 8] >> (bit % 8)) & 1;
}

static int open_evdev(const char* path) {
  return open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
}

static int find_input_devices(InputCtx* ctx) {
  ctx->touch_fd = ctx->up_fd = ctx->down_fd = ctx->power_fd = -1;
  for (int i = 0; i < 32; i++) {
    char path[64];
    snprintf(path, sizeof path, "/dev/input/event%d", i);
    int fd = open_evdev(path);
    if (fd < 0) continue;
    char name[256];
    memset(name, 0, sizeof name);
    if (ioctl(fd, EVIOCGNAME(sizeof name - 1), name) < 0) name[0] = 0;
    uint8_t evbits[(EV_MAX + 7) / 8 + 1];
    uint8_t keybits[(KEY_MAX + 7) / 8 + 1];
    memset(evbits, 0, sizeof evbits);
    memset(keybits, 0, sizeof keybits);
    int has_keys = 0;
    if (ioctl(fd, EVIOCGBIT(0, sizeof evbits), evbits) >= 0 && ev_has_bit(evbits, EV_KEY) &&
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keybits), keybits) >= 0) {
      has_keys = 1;
    }
    int has_u = ev_has_bit(evbits, EV_KEY) && has_keys && ev_has_bit(keybits, KEY_VOLUMEUP);
    int has_d = ev_has_bit(evbits, EV_KEY) && has_keys && ev_has_bit(keybits, KEY_VOLUMEDOWN);
    int has_p = ev_has_bit(evbits, EV_KEY) && has_keys && ev_has_bit(keybits, KEY_POWER);
    int has_t = ev_has_bit(evbits, EV_ABS);
    int is_jack = strstr(name, "Jack") || strstr(name, "Headset") || strstr(name, "Headphones");
    int is_bark = strstr(name, "bark") != NULL;
    int is_virtual = strstr(name, "uinput") != NULL || strstr(name, "virtual") != NULL ||
                     strstr(name, "Virtual") != NULL;
    int want_touch = has_t && ((ctx->touch_fd < 0 && strstr(name, "Touch")) || strstr(name, "Xiaomi_Touch_Input_0"));
    if (want_touch) {
      struct input_absinfo ax, ay;
      memset(&ax, 0, sizeof ax);
      memset(&ay, 0, sizeof ay);
      if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ax) == 0 && ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay) == 0 &&
          ax.maximum > 0 && ay.maximum > 0) {
        int replace = ctx->touch_fd < 0 || strstr(name, "Xiaomi_Touch_Input_0");
        if (replace) {
          if (ctx->touch_fd >= 0) close(ctx->touch_fd);
          ctx->touch_fd = fd;
          ctx->max_x = ax.maximum;
          ctx->max_y = ay.maximum;
          fprintf(stderr, "panel: touch %s (%s) xmax=%d ymax=%d\n", path, name, ax.maximum, ay.maximum);
          continue;
        }
      }
    }
    if (!is_jack && !is_bark && !is_virtual) {
      if (has_u && ctx->up_fd < 0) {
        ctx->up_fd = fd;
        fprintf(stderr, "panel: volume-up %s (%s)\n", path, name);
        continue;
      }
      if (has_d && ctx->down_fd < 0) {
        ctx->down_fd = fd;
        fprintf(stderr, "panel: volume-down %s (%s)\n", path, name);
        continue;
      }
      if (has_p && ctx->power_fd < 0) {
        ctx->power_fd = fd;
        fprintf(stderr, "panel: power %s (%s)\n", path, name);
        continue;
      }
    }
    close(fd);
  }
  return ctx->touch_fd >= 0;
}

static void send_key(int sock, uint32_t usage, int down, pthread_mutex_t* lock) {
  uint8_t b[20];
  wr32(b, PL_MAGIC_KEY);
  wr32(b + 4, 0x0Cu); // HID consumer page
  wr32(b + 8, usage);
  wr32(b + 12, down ? 1u : 0u);
  wr32(b + 16, 0);
  pthread_mutex_lock(lock);
  write_all(sock, b, sizeof b);
  pthread_mutex_unlock(lock);
}

typedef struct {
  int tracking;
  int active;
  int have_x, have_y;
  int x, y;
  int last_x, last_y;
  int dirty;
} TouchSlot;

static void touch_emit(int sock, TouchSlot* slots, int max_x, int max_y, pthread_mutex_t* lock) {
  uint8_t batch[20 + 10 * 20];
  int off = 20;
  int records = 0;
  uint64_t now = mono_ns();
  for (int s = 0; s < 10; s++) {
    TouchSlot* t = &slots[s];
    if (!t->dirty) continue;
    t->dirty = 0;
    if (t->tracking >= 0 && !t->active) {
      if (!t->have_x || !t->have_y) continue;
      float nx = (float)t->x / (float)max_x;
      float ny = (float)t->y / (float)max_y;
      if (nx < 0) nx = 0; if (nx > 1) nx = 1;
      if (ny < 0) ny = 0; if (ny > 1) ny = 1;
      wr32(batch + off, PL_MAGIC_TOUCH); wr32(batch + off + 4, (uint32_t)s); wr32(batch + off + 8, 0);
      memcpy(batch + off + 12, &nx, 4); memcpy(batch + off + 16, &ny, 4);
      off += 20; records++;
      t->active = 1; t->last_x = t->x; t->last_y = t->y;
    } else if (t->active && t->tracking < 0) {
      float nx = (float)t->last_x / (float)max_x;
      float ny = (float)t->last_y / (float)max_y;
      if (nx < 0) nx = 0; if (nx > 1) nx = 1;
      if (ny < 0) ny = 0; if (ny > 1) ny = 1;
      wr32(batch + off, PL_MAGIC_TOUCH); wr32(batch + off + 4, (uint32_t)s); wr32(batch + off + 8, 2);
      memcpy(batch + off + 12, &nx, 4); memcpy(batch + off + 16, &ny, 4);
      off += 20; records++;
      t->active = 0;
    } else if (t->active && t->tracking >= 0 && t->have_x && t->have_y &&
               (t->x != t->last_x || t->y != t->last_y)) {
      float nx = (float)t->x / (float)max_x;
      float ny = (float)t->y / (float)max_y;
      if (nx < 0) nx = 0; if (nx > 1) nx = 1;
      if (ny < 0) ny = 0; if (ny > 1) ny = 1;
      wr32(batch + off, PL_MAGIC_TOUCH); wr32(batch + off + 4, (uint32_t)s); wr32(batch + off + 8, 1);
      memcpy(batch + off + 12, &nx, 4); memcpy(batch + off + 16, &ny, 4);
      off += 20; records++;
      t->last_x = t->x; t->last_y = t->y;
    }
  }
  if (records > 0) {
    wr32(batch, PL_MAGIC_TIME);
    wr64(batch + 4, now);
    wr64(batch + 12, 0);
    pthread_mutex_lock(lock);
    write_all(sock, batch, (size_t)off);
    pthread_mutex_unlock(lock);
  }
}

static void* input_thread(void* arg) {
  InputCtx* ctx = arg;
  find_input_devices(ctx);
  if (ctx->touch_fd < 0 && ctx->up_fd < 0 && ctx->down_fd < 0 && ctx->power_fd < 0) {
    fprintf(stderr, "panel: no input devices found\n");
    return NULL;
  }
  TouchSlot slots[10];
  memset(slots, 0, sizeof slots);
  for (int i = 0; i < 10; i++) slots[i].tracking = -1;
  int cur_slot = 0;
  int volup = 0, voldown = 0, chord_fired = 0;
  uint64_t chord_start = 0;
  struct pollfd fds[4];
  while (!*ctx->stop) {
    int nf = 0;
    int idx_touch = -1;
    if (ctx->touch_fd >= 0) { idx_touch = nf; fds[nf].fd = ctx->touch_fd; fds[nf].events = POLLIN; nf++; }
    if (ctx->up_fd >= 0) { fds[nf].fd = ctx->up_fd; fds[nf].events = POLLIN; nf++; }
    if (ctx->down_fd >= 0) { fds[nf].fd = ctx->down_fd; fds[nf].events = POLLIN; nf++; }
    if (ctx->power_fd >= 0) { fds[nf].fd = ctx->power_fd; fds[nf].events = POLLIN; nf++; }
    int pr = poll(fds, (nfds_t)nf, 100);
    if (pr > 0) {
      for (int fi = 0; fi < nf; fi++) {
        if (!(fds[fi].revents & POLLIN)) continue;
        struct input_event ev[64];
        for (;;) {
          ssize_t n = read(fds[fi].fd, ev, sizeof ev);
          if (n <= 0) break;
          int cnt = (int)(n / (ssize_t)sizeof(struct input_event));
          for (int e = 0; e < cnt; e++) {
            int type = ev[e].type, code = ev[e].code, val = ev[e].value;
            if (fi == idx_touch) {
              if (type == EV_ABS) {
                if (code == ABS_MT_SLOT) {
                  if (val >= 0 && val < 10) cur_slot = val;
                } else if (code == ABS_MT_TRACKING_ID) {
                  TouchSlot* t = &slots[cur_slot];
                  if (val >= 0) {
                    t->tracking = val;
                    t->have_x = t->have_y = 0;
                    t->dirty = 1;
                  } else {
                    t->tracking = -1;
                    t->dirty = 1;
                  }
                } else if (code == ABS_MT_POSITION_X) {
                  slots[cur_slot].x = val; slots[cur_slot].have_x = 1; slots[cur_slot].dirty = 1;
                } else if (code == ABS_MT_POSITION_Y) {
                  slots[cur_slot].y = val; slots[cur_slot].have_y = 1; slots[cur_slot].dirty = 1;
                }
              } else if (type == EV_SYN && code == SYN_REPORT) {
                touch_emit(ctx->sock, slots, ctx->max_x, ctx->max_y, ctx->lock);
              }
            } else if (type == EV_KEY) {
              int usage = 0;
              int* state = NULL;
              if (code == KEY_VOLUMEUP) { usage = 0xE9; state = &volup; }
              else if (code == KEY_VOLUMEDOWN) { usage = 0xEA; state = &voldown; }
              else if (code == KEY_POWER) { usage = 0x30; }
              if (usage && (val == 0 || val == 1)) {
                send_key(ctx->sock, (uint32_t)usage, val == 1, ctx->lock);
                if (state) *state = val == 1;
              }
            }
          }
        }
      }
    }
    if (volup && voldown) {
      if (!chord_start) chord_start = mono_ms();
      if (!chord_fired && mono_ms() - chord_start >= 1500) {
        chord_fired = 1;
        fprintf(stderr, "panel: Volume Up+Down chord -> return request\n");
        touch_return_request(ctx->return_file);
      }
    } else {
      chord_start = 0;
      chord_fired = 0;
    }
  }
  return NULL;
}

// ---------------------------------------------------------------------------
// main / relay loop
// ---------------------------------------------------------------------------
static volatile sig_atomic_t g_stop = 0;
static void on_signal(int sig) {
  (void)sig;
  g_stop = 1;
}

static int tcp_connect(int port, int timeout_ms) {
  uint64_t start = mono_ms();
  int attempt = 0;
  for (;;) {
    int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    int rcvbuf = 8 * 1024 * 1024;
    int sndbuf = 1024 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (struct sockaddr*)&sa, sizeof sa) == 0) {
      int one = 1;
      setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
      return s;
    }
    close(s);
    if (attempt++ % 10 == 0) {
      fprintf(stderr, "panel: waiting for iKernel panel link on 127.0.0.1:%d\n", port);
    }
    if (mono_ms() - start > (uint64_t)timeout_ms) return -1;
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 100 * 1000 * 1000 };
    nanosleep(&ts, NULL);
  }
}

// ---------------------------------------------------------------------------
// Battery bridge: Android power_supply sysfs -> iKernel battery link (IDBT)
// ---------------------------------------------------------------------------
static int sysfs_read_int(const char* path, int* out) {
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 0;
  char buf[64];
  ssize_t n = read(fd, buf, sizeof buf - 1);
  close(fd);
  if (n <= 0) return 0;
  buf[n] = 0;
  char* end = NULL;
  long v = strtol(buf, &end, 10);
  if (end == buf) return 0;
  *out = (int)v;
  return 1;
}

static int sysfs_read_str(const char* path, char* out, int outsz) {
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 0;
  ssize_t n = read(fd, out, (size_t)outsz - 1);
  close(fd);
  if (n <= 0) return 0;
  out[n] = 0;
  while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ')) out[--n] = 0;
  return 1;
}

// Fill one 40-byte IDBT record (kernel/hostlink.h): u32 magic, then nine little-endian i32:
// percent, BatteryManager status, plugged bits, present, temp (0.1 C), mV, mA (into battery),
// charge mAh, cycles. Returns 1 when a usable capacity reading was found.
static int battery_read_report(uint8_t out[40]) {
  const char* b = "/sys/class/power_supply/battery";
  char path[160], st[32];
  int percent = -1, present = 1;
  snprintf(path, sizeof path, "%s/capacity", b);
  if (!sysfs_read_int(path, &percent) || percent < 0) return 0;
  if (percent > 100) percent = 100;
  int status = 1;  // BATTERY_STATUS_UNKNOWN
  snprintf(path, sizeof path, "%s/status", b);
  if (sysfs_read_str(path, st, sizeof st)) {
    if (!strcmp(st, "Charging")) status = 2;
    else if (!strcmp(st, "Discharging")) status = 3;
    else if (!strcmp(st, "Not charging")) status = 4;
    else if (!strcmp(st, "Full")) status = 5;
  }
  int plugged = 0, on = 0;
  snprintf(path, sizeof path, "/sys/class/power_supply/usb/online");
  if (sysfs_read_int(path, &on) && on) plugged |= 2;  // BATTERY_PLUGGED_USB
  snprintf(path, sizeof path, "/sys/class/power_supply/wireless/online");
  if (sysfs_read_int(path, &on) && on) plugged |= 4;  // BATTERY_PLUGGED_WIRELESS
  snprintf(path, sizeof path, "/sys/class/power_supply/ac/online");
  if (sysfs_read_int(path, &on) && on) plugged |= 1;  // BATTERY_PLUGGED_AC
  if (status == 2 && plugged == 0) plugged = 2;
  snprintf(path, sizeof path, "%s/present", b);
  (void)sysfs_read_int(path, &present);
  int temperature = 0, v = 0, cur = 0, charge = -1, cycles = -1;
  snprintf(path, sizeof path, "%s/temp", b);
  (void)sysfs_read_int(path, &temperature);
  snprintf(path, sizeof path, "%s/voltage_now", b);
  if (sysfs_read_int(path, &v)) {
    if (v > 100000) v /= 1000;  // uV -> mV
  } else v = 0;
  int current = 0;
  snprintf(path, sizeof path, "%s/current_now", b);
  if (sysfs_read_int(path, &cur)) {
    current = cur < 0 ? -cur : cur;
    current /= 1000;  // uA -> mA
    if (status != 2) current = -current;  // into the battery positive while charging
  }
  snprintf(path, sizeof path, "%s/charge_counter", b);
  if (!sysfs_read_int(path, &charge) || charge <= 0) {
    snprintf(path, sizeof path, "%s/charge_now", b);
    if (!sysfs_read_int(path, &charge)) charge = -1;
  }
  if (charge > 0) charge /= 1000;  // uAh -> mAh
  else charge = -1;
  snprintf(path, sizeof path, "%s/cycle_count", b);
  if (!sysfs_read_int(path, &cycles) || cycles < 0) cycles = -1;

  wr32(out, 0x54424449u);  // 'IDBT'
  wr32(out + 4, (uint32_t)percent);
  wr32(out + 8, (uint32_t)status);
  wr32(out + 12, (uint32_t)plugged);
  wr32(out + 16, (uint32_t)present);
  wr32(out + 20, (uint32_t)temperature);
  wr32(out + 24, (uint32_t)v);
  wr32(out + 28, (uint32_t)(int32_t)current);
  wr32(out + 32, (uint32_t)(int32_t)charge);
  wr32(out + 36, (uint32_t)(int32_t)cycles);
  return 1;
}

/* Optional cellular IDCL record written beside the battery socket by the
 * takeover supervisor (--cellular-snapshot); sent over the same battery link. */
static int battery_load_cellular(const char* socket_path, uint8_t out[132]) {
  char p[700];
  const char* slash = strrchr(socket_path, '/');
  if (slash) {
    size_t dlen = (size_t)(slash - socket_path);
    if (dlen + sizeof("/cellular.bin") >= sizeof p) return 0;
    memcpy(p, socket_path, dlen);
    memcpy(p + dlen, "/cellular.bin", sizeof("/cellular.bin"));
  } else {
    snprintf(p, sizeof p, "cellular.bin");
  }
  FILE* f = fopen(p, "rb");
  if (!f) return 0;
  size_t n = fread(out, 1, 132, f);
  fclose(f);
  if (n != 132 || get_le32(out) != 0x4c434449u) return 0;
  return 1;
}

static int battery_bridge_main(const char* path) {
  if (!path || !path[0]) {
    fprintf(stderr, "battery: empty socket path\n");
    return 2;
  }
  struct sockaddr_un sa;
  memset(&sa, 0, sizeof sa);
  sa.sun_family = AF_UNIX;
  socklen_t salen;
  size_t plen = strlen(path);
  if (path[0] == '@') {
    if (plen > sizeof sa.sun_path - 1) { fprintf(stderr, "battery: socket name too long\n"); return 2; }
    sa.sun_path[0] = 0;
    memcpy(sa.sun_path + 1, path + 1, plen - 1);
    salen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + plen - 1);
  } else {
    if (plen >= sizeof sa.sun_path) { fprintf(stderr, "battery: socket path too long\n"); return 2; }
    memcpy(sa.sun_path, path, plen + 1);
    salen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + plen + 1);
  }
  signal(SIGPIPE, SIG_IGN);
  signal(SIGTERM, on_signal);
  signal(SIGINT, on_signal);
  int sock = -1;
  uint8_t last[40];
  int have_last = 0;
  uint8_t last_cell[132];
  int have_cell = 0;
  int last_status = -1;
  fprintf(stderr, "battery: bridge starting for %s\n", path);
  while (!g_stop) {
    if (sock < 0) {
      int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
      if (s >= 0) {
        if (connect(s, (struct sockaddr*)&sa, salen) == 0) {
          sock = s;
          have_last = 0;
          have_cell = 0;
          fprintf(stderr, "battery: connected to %s\n", path);
        } else {
          close(s);
        }
      }
      if (sock < 0) {
        struct pollfd none = { .fd = -1, .events = 0, .revents = 0 };
        poll(&none, 0, 100);
        continue;
      }
    }
    uint8_t rep[40];
    if (!battery_read_report(rep)) {
      struct pollfd none = { .fd = -1, .events = 0, .revents = 0 };
      poll(&none, 0, 1000);
      continue;
    }
    if (!have_last || memcmp(rep, last, 40) != 0) {
      if (!write_all(sock, rep, sizeof rep)) {
        close(sock);
        sock = -1;
        continue;
      }
      memcpy(last, rep, sizeof last);
      have_last = 1;
      int status = (int)(int32_t)rd32(rep + 8);
      if (last_status != status || have_last) {
        fprintf(stderr, "battery: %u%% status=%u plugged=%u temp=%d.%dC %dmV %dmA %dmAh cycles=%d\n",
                rd32(rep + 4), rd32(rep + 8), rd32(rep + 12), (int32_t)rd32(rep + 20) / 10,
                abs((int32_t)rd32(rep + 20) % 10),
                (int32_t)rd32(rep + 24), (int32_t)rd32(rep + 28), (int32_t)rd32(rep + 32),
                (int32_t)rd32(rep + 36));
        last_status = status;
      }
    }
    uint8_t cell[132];
    if (battery_load_cellular(path, cell) &&
        (!have_cell || memcmp(cell, last_cell, 132) != 0)) {
      if (!write_all(sock, cell, sizeof cell)) {
        close(sock);
        sock = -1;
        continue;
      }
      memcpy(last_cell, cell, sizeof last_cell);
      have_cell = 1;
      fprintf(stderr, "battery: cellular IDCL report sent\n");
    }
    struct pollfd p = { .fd = sock, .events = POLLIN };
    int pr = poll(&p, 1, 1000);
    if (pr > 0 && (p.revents & (POLLHUP | POLLERR | POLLNVAL | POLLIN))) {
      // Battery server only reads; any readable/closed state means it went away.
      close(sock);
      sock = -1;
      fprintf(stderr, "battery: disconnected; will retry\n");
    }
  }
  if (sock >= 0) close(sock);
  fprintf(stderr, "battery: bridge stopped\n");
  return 0;
}

static void read_guest_display(const char* stage, int* w, int* h) {
  *w = 1170;
  *h = 2604;
  char path[600];
  snprintf(path, sizeof path, "%s/config/ikernel.conf", stage);
  FILE* f = fopen(path, "r");
  if (!f) return;
  char line[256];
  while (fgets(line, sizeof line, f)) {
    if (strncmp(line, "phone_display=", 14) != 0) continue;
    int pw = 0, ph = 0;
    if (sscanf(line + 14, "%dx%d", &pw, &ph) == 2 && pw >= 16 && ph >= 16 && pw <= 4096 && ph <= 4096) {
      *w = pw;
      *h = ph;
    }
    break;
  }
  fclose(f);
}

static int run_relay(const char* stage, int port, int connect_timeout_ms) {
  Kms kms;
  if (!kms_open(&kms)) {
    if (kms.fd >= 0) close(kms.fd);
    return 10;
  }
  char fast_path[600];
  snprintf(fast_path, sizeof fast_path, "%s/logs/hio-fast-panel", stage);
  if (access(fast_path, F_OK) == 0) {
    int gw = 0, gh = 0;
    read_guest_display(stage, &gw, &gh);
    if (gw >= 16 && gh >= 16 && gw <= 4096 && gh <= 4096) {
      kms.fast_panel = 1;
      kms.fb_w = gw;
      kms.fb_h = gh;
      kms.fb_format = DRM_FORMAT_XRGB8888;
      kms.fb_count = 3;
      fprintf(stderr, "panel: fast panel mode requested (%dx%d -> %dx%d, XRGB8888 raw BGRA, 3 buffers, SDE scaler)\n",
              gw, gh, kms.panel_w, kms.panel_h);
    } else {
      fprintf(stderr, "panel: fast panel flag ignored: invalid guest display\n");
    }
  }
  if (g_hfc.loaded && !kms_setup_hfc(&kms)) {
    fprintf(stderr, "panel: warning: HFC/demura plane setup failed; continuing without demura\n");
  }
  if (!kms_modeset(&kms)) {
    fprintf(stderr, "panel: display takeover failed; exiting so HyperOS can be restored\n");
    kms_close(&kms);
    return 11;
  }
  backlight_init();
  if (g_backlight_max) {
    backlight_set_pct(30);
    fprintf(stderr, "panel: backlight %s max=%d initial=30%% (IDPW slider follows gamma 2.0)\n",
            g_backlight_dir, g_backlight_max);
  } else {
    fprintf(stderr, "panel: warning: no /sys/class/backlight device found\n");
  }
  int sock = tcp_connect(port, connect_timeout_ms);
  if (sock < 0) {
    fprintf(stderr, "panel: panel link did not appear within %d ms\n", connect_timeout_ms);
    kms_close(&kms);
    return 12;
  }
  fprintf(stderr, "panel: connected to iKernel panel link\n");
  if (kms.fast_panel) {
    // Panel link input records are 20 bytes; send the full record so PanelReader does not
    // desynchronize against the next touch/key packet.
    uint8_t raw_req[20];
    memset(raw_req, 0, sizeof raw_req);
    wr32(raw_req, PL_MAGIC_RAW);
    wr32(raw_req + 4, 1);
    // w[1] is the dumb-buffer pitch: patched iKernel pads rows to it and sends
    // IDFR frames, letting the relay receive straight into mmap with one read.
    wr32(raw_req + 8, kms.fb[0].pitch);
    if (!write_all(sock, raw_req, sizeof raw_req)) {
      fprintf(stderr, "panel: fast panel: cannot request raw BGRA frames\n");
      close(sock);
      kms_close(&kms);
      return 12;
    }
    fprintf(stderr, "panel: fast panel: raw BGRA opt-in sent (pitch=%u)\n", kms.fb[0].pitch);
  }
  signal(SIGPIPE, SIG_IGN);
  signal(SIGTERM, on_signal);
  signal(SIGINT, on_signal);

  pthread_mutex_t write_lock = PTHREAD_MUTEX_INITIALIZER;
  InputCtx ictx;
  memset(&ictx, 0, sizeof ictx);
  ictx.sock = sock;
  ictx.stop = &g_stop;
  ictx.lock = &write_lock;
  snprintf(ictx.return_file, sizeof ictx.return_file, "%s/logs/return.request", stage);
  pthread_t ithread;
  int input_started = pthread_create(&ithread, NULL, input_thread, &ictx) == 0;

  char ok_path[600];
  snprintf(ok_path, sizeof ok_path, "%s/logs/display_ok", stage);
  uint8_t* frame = NULL;
  size_t frame_cap = 0;
  uint8_t header[16];
  uint64_t frames = 0;
  uint64_t stats_ms = 0, first_ms = 0;
  uint64_t fast_direct = 0, fast_strided = 0, fast_scaled = 0;
  uint64_t acc_head_us = 0, acc_acq_us = 0, acc_read_us = 0, acc_copy_us = 0, acc_flip_us = 0;
  int last_power_report = -1;
  uint32_t last_brightness_c = 0;
  int rc = 0;

  while (!g_stop) {
    uint64_t t_head0 = mono_us();
    if (!read_full(sock, header, sizeof header)) {
      fprintf(stderr, "panel: panel link closed\n");
      break;
    }
    uint64_t t_head1 = mono_us();
    uint32_t magic = rd32(header);
    uint32_t a = rd32(header + 4), b = rd32(header + 8), c = rd32(header + 12);
    if (magic == PL_MAGIC_FRAME || magic == PL_MAGIC_RAW_FRAME) {
      acc_head_us += t_head1 - t_head0;
      const int padded = magic == PL_MAGIC_RAW_FRAME;
      if (a == 0 || b == 0 || a > 8192 || b > 8192) {
        fprintf(stderr, "panel: invalid frame %ux%u\n", a, b);
        rc = 1;
        break;
      }
      if (padded && !kms.fast_panel) {
        fprintf(stderr, "panel: raw frame without fast panel mode\n");
        rc = 1;
        break;
      }
      size_t size = (size_t)a * (size_t)b * 4u;
      if (!padded && size > PL_MAX_FRAME_BYTES) {
        fprintf(stderr, "panel: frame too large\n");
        rc = 1;
        break;
      }
      if (!kms.fast_panel) {
        if (size > frame_cap) {
          uint8_t* nf = realloc(frame, size);
          if (!nf) { fprintf(stderr, "panel: out of memory for frame\n"); rc = 1; break; }
          frame = nf;
          frame_cap = size;
        }
        uint64_t t_r0 = mono_us();
        if (!read_full(sock, frame, size)) {
          fprintf(stderr, "panel: panel link closed mid-frame\n");
          break;
        }
        uint64_t t_r1 = mono_us();
        acc_read_us += t_r1 - t_r0;
        KmsFb* back = &kms.fb[kms.back];
        scale_rgba_to_xrgb(frame, (int)a, (int)b, back->map, kms.panel_w, kms.panel_h,
                           (int)(back->pitch / 4u), 1);
        uint64_t t_c1 = mono_us();
        acc_copy_us += t_c1 - t_r1;
        if (!kms_flip(&kms)) {
          rc = 13;
          break;
        }
        acc_flip_us += mono_us() - t_c1;
      } else {
        uint64_t t_a0 = mono_us();
        int idx = kms_acquire_fb(&kms);
        acc_acq_us += mono_us() - t_a0;
        if (idx < 0) {
          rc = 14;
          break;
        }
        KmsFb* fb = &kms.fb[idx];
        int same_geom = ((uint32_t)kms.fb_w == a && (uint32_t)kms.fb_h == b);
        if (padded) {
          if (!same_geom) {
            fprintf(stderr, "panel: raw frame geometry mismatch %ux%u vs %dx%d\n", a, b, kms.fb_w, kms.fb_h);
            rc = 1;
            break;
          }
          size_t psize = (size_t)fb->pitch * (size_t)b;
          if (psize > PL_MAX_FRAME_BYTES) {
            fprintf(stderr, "panel: padded raw frame too large\n");
            rc = 1;
            break;
          }
          fast_direct++;
          uint64_t t_r0 = mono_us();
          if (!read_full(sock, fb->map, psize)) {
            fprintf(stderr, "panel: panel link closed mid-frame\n");
            break;
          }
          acc_read_us += mono_us() - t_r0;
        } else if (same_geom) {
          uint64_t t_r0 = mono_us();
          if (fb->pitch == (uint32_t)(a * 4u)) {
            fast_direct++;
            if (!read_full(sock, fb->map, size)) {
              fprintf(stderr, "panel: panel link closed mid-frame\n");
              break;
            }
          } else {
            fast_strided++;
            if (!read_full_strided(sock, (uint8_t*)fb->map, (size_t)a * 4u, b, fb->pitch)) {
              fprintf(stderr, "panel: panel link closed mid-frame\n");
              break;
            }
          }
          acc_read_us += mono_us() - t_r0;
        } else {
          if (size > frame_cap) {
            uint8_t* nf = realloc(frame, size);
            if (!nf) { fprintf(stderr, "panel: out of memory for frame\n"); rc = 1; break; }
            frame = nf;
            frame_cap = size;
          }
          uint64_t t_r0 = mono_us();
          if (!read_full(sock, frame, size)) {
            fprintf(stderr, "panel: panel link closed mid-frame\n");
            break;
          }
          uint64_t t_r1 = mono_us();
          acc_read_us += t_r1 - t_r0;
          fast_scaled++;
          scale_rgba_to_xrgb(frame, (int)a, (int)b, fb->map, kms.fb_w, kms.fb_h,
                             (int)(fb->pitch / 4u), 0);
          acc_copy_us += mono_us() - t_r1;
        }
        uint64_t t_f0 = mono_us();
        if (!kms_flip_fast(&kms, idx)) {
          rc = 15;
          break;
        }
        acc_flip_us += mono_us() - t_f0;
      }
      frames++;
      if (frames == 1) {
        first_ms = stats_ms = mono_ms();
        fprintf(stderr, "panel: first frame shown (%ux%u -> %dx%d%s)\n", a, b, kms.panel_w, kms.panel_h,
                kms.fast_panel ? " fast-panel" : "");
        int fd = open(ok_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd >= 0) { const char* m = "ok\n"; ssize_t ig = write(fd, m, 2); (void)ig; close(fd); }
      } else if (frames % 120 == 0) {
        uint64_t now_ms = mono_ms();
        double fps = (stats_ms && now_ms > stats_ms) ? 120000.0 / (double)(now_ms - stats_ms) : 0.0;
        stats_ms = now_ms;
        double d = 120.0 * 1000.0;
        fprintf(stderr, "panel: %llu frames shown (seq=%u%s fps=%.1f head=%.1fms acq=%.1fms read=%.1fms copy=%.1fms flip=%.1fms direct=%llu strided=%llu scaled=%llu)\n",
                (unsigned long long)frames, c, kms.fast_panel ? " fast-panel" : "", fps,
                (double)acc_head_us / d, (double)acc_acq_us / d, (double)acc_read_us / d,
                (double)acc_copy_us / d, (double)acc_flip_us / d,
                (unsigned long long)fast_direct, (unsigned long long)fast_strided,
                (unsigned long long)fast_scaled);
        acc_head_us = acc_acq_us = acc_read_us = acc_copy_us = acc_flip_us = 0;
      }
    } else if (magic == PL_MAGIC_POWER) {
      // IDPW: a = panel on, b = refresh Hz, c = CoreBrightness slider + 1 (0 unavailable,
      // otherwise 1..65537 => slider 0..65536). HyperOS/Android map its brightness slider
      // through a roughly 1.8-2.0 gamma curve to backlight; use slider^2 mapped to sysfs and
      // keep a small minimum matching HyperOS (~7-8/8191) instead of the old 5% floor.
      if ((int)a != last_power_report) {
        fprintf(stderr, "panel: power %s (refresh=%u slider=%u)\n", a ? "on" : "off", b, c);
        last_power_report = a ? 1 : 0;
      }
      if (c != 0) last_brightness_c = c;
      if (a == 0) {
        backlight_set_pct(0);
      } else {
        uint32_t use_c = c != 0 ? c : last_brightness_c;
        if (use_c != 0) {
          uint32_t s = use_c - 1u;
          if (s > 65536u) s = 65536u;
          if (g_backlight_max) {
            uint64_t v = ((uint64_t)g_backlight_max * (uint64_t)s * (uint64_t)s + (1ULL << 31)) >> 32;
            if (v < 8) v = 8;
            if (v > (uint64_t)g_backlight_max) v = (uint64_t)g_backlight_max;
            char path[320], buf[32];
            snprintf(path, sizeof path, "%s/brightness", g_backlight_dir);
            int fd = open(path, O_WRONLY | O_CLOEXEC);
            if (fd >= 0) {
              int n = snprintf(buf, sizeof buf, "%llu\n", (unsigned long long)v);
              ssize_t ig = write(fd, buf, (size_t)n);
              (void)ig;
              close(fd);
            }
          }
        } else {
          backlight_set_pct(30);
        }
      }
    }
    // Other server messages (IDSR, IDKL, IDGL, ...) are 16 bytes; no payload.
  }
  if (frames > 1 && first_ms) {
    uint64_t now_ms = mono_ms();
    double fps = (now_ms > first_ms) ? ((double)(frames - 1) * 1000.0 / (double)(now_ms - first_ms)) : 0.0;
    fprintf(stderr, "panel: relay total %llu frames, average %.1f fps%s (direct=%llu strided=%llu scaled=%llu)\n",
            (unsigned long long)frames, fps, kms.fast_panel ? " fast-panel" : "",
            (unsigned long long)fast_direct, (unsigned long long)fast_strided,
            (unsigned long long)fast_scaled);
  }
  g_stop = 1;
  shutdown(sock, SHUT_RDWR);
  close(sock);
  if (input_started) pthread_join(ithread, NULL);
  free(frame);
  if (kms.fast_panel) kms_wait_flips(&kms);
  kms_close(&kms);
  return rc;
}


// Pre-attach panel calibration (demura CRTC properties) and the demura HFC
// skip-blending planes in one atomic commit, before Denial takes DRM master.
// Denial later hides these plane IDs (HYPERLINUX_DEMURA_PLANES) and keeps its
// primary-plane commits separate; the HFC planes and CRTC calibration props
// stay attached across those commits, so the SDE demura block remains armed.
static int demura_collect_primaries(Kms* k, Plane** out, int max) {
  int n = 0;
  // Prefer plane 129 (the plane Denial also selects), then any other usable
  // full-panel primary plane, excluding the HFC skip-blending planes.
  for (int pass = 0; pass < 2; pass++) {
    for (int i = 0; i < k->nplanes && n < max; i++) {
      Plane* pl = &k->planes[i];
      if (pl->type != DRM_PLANE_TYPE_PRIMARY || !pl->fb_prop || !pl->crtc_prop || !pl->xrgb) continue;
      if (is_hfc_plane(k, pl)) continue;
      if (pass == 0 && pl->id != 129) continue;
      if (pass == 1 && pl->id == 129) continue;
      out[n++] = pl;
    }
  }
  return n;
}

static int demura_build_reset(Kms* k, AtomicArrays* a) {
  aa_reset(a);
  uint32_t cp[1] = { k->conn_crtc_prop };
  uint64_t cv[1] = { 0 };
  if (!aa_obj(a, k->conn, 1, cp, cv)) return 0;
  uint32_t rp[2] = { k->crtc_active_prop, k->crtc_mode_prop };
  uint64_t rv[2] = { 0, 0 };
  if (!aa_obj(a, k->crtc, 2, rp, rv)) return 0;
  for (int i = 0; i < k->nplanes; i++) {
    Plane* o = &k->planes[i];
    if (!(o->orig_crtc_bound || is_hfc_plane(k, o))) continue;
    if (!o->fb_prop || !o->crtc_prop) continue;
    uint32_t pp[2] = { o->fb_prop, o->crtc_prop };
    uint64_t vv[2] = { 0, 0 };
    if (!aa_obj(a, o->id, 2, pp, vv)) return 0;
  }
  return 1;
}

static int demura_build_attach(Kms* k, Plane* pp, AtomicArrays* a) {
  aa_reset(a);
  if (pp) {
    if (!k->fb[0].fb_id) {
      if (!kms_create_fb(k, &k->fb[0], (uint32_t)k->panel_w, (uint32_t)k->panel_h, DRM_FORMAT_XRGB8888)) {
        fprintf(stderr, "demura: black primary framebuffer allocation failed\n");
        return 0;
      }
    }
    PairList l;
    memset(&l, 0, sizeof l);
    // Mirror the Hyper-iOS attach commit: main primary plane + HFC skip
    // planes + CRTC calibration properties together, normalized (zpos=0,
    // opaque alpha/blend, no multirect, rotate-0).
    plane_props_rect(pp, k->crtc, k->fb[0].fb_id, 0, 0, (uint32_t)k->panel_w, (uint32_t)k->panel_h,
                     0, 0, (uint32_t)k->panel_w, (uint32_t)k->panel_h, 1, 0, &l);
    if (!aa_obj(a, pp->id, l.n, l.props, l.vals)) return 0;
  }
  if (k->hfc_ready && !append_hfc_planes(k, a)) return 0;
  if (k->nsaved_cp > 0) {
    uint32_t rp[64];
    uint64_t rv[64];
    int rn = 0;
    for (int i = 0; i < k->nsaved_cp && rn < 64; i++) {
      rp[rn] = k->saved_cp[i].id;
      rv[rn] = k->saved_cp[i].val;
      rn++;
    }
    if (!aa_obj(a, k->crtc, rn, rp, rv)) return 0;
  }
  return 1;
}

static volatile sig_atomic_t demura_hold_stop = 0;
static void demura_hold_signal(int sig) {
  (void)sig;
  demura_hold_stop = 1;
}

// Child process kept alive for the session: the DRM framebuffer and open file
// description live only while this fd is open (closing the parent's copy is
// not enough). On SIGTERM after Denial stops, detach the HFC planes and let
// the fd close release the framebuffers.
static void demura_hold_child(Kms* k, const char* env_path) {
  if (setsid() < 0) { /* already a group leader is fine */ }
  signal(SIGTERM, demura_hold_signal);
  signal(SIGINT, demura_hold_signal);
  signal(SIGHUP, demura_hold_signal);
  while (!demura_hold_stop) pause();
  fprintf(stderr, "demura-hold: stop requested; detaching HFC planes before exit\n");
  AtomicArrays a;
  aa_reset(&a);
  uint32_t detach_ids[8];
  int ndetach = 0;
  for (int i = 0; i < g_hfc.nplanes && ndetach < 7; i++) detach_ids[ndetach++] = g_hfc.planes[i].plane_id;
  if (g_demura_primary_id) detach_ids[ndetach++] = g_demura_primary_id;
  for (int i = 0; i < ndetach; i++) {
    uint32_t plane_id = detach_ids[i];
    DProp props[64];
    int np = get_obj_props(k->fd, plane_id, DRM_MODE_OBJECT_PLANE, props, 64);
    if (np <= 0) continue;
    DProp* fb = prop_find(props, np, "FB_ID");
    DProp* crtc = prop_find(props, np, "CRTC_ID");
    if (!fb || !crtc) continue;
    uint32_t pp[2] = { fb->id, crtc->id };
    uint64_t vv[2] = { 0, 0 };
    aa_obj(&a, plane_id, 2, pp, vv);
  }
  if (a.no > 0) {
    xioctl(k->fd, DRM_IOCTL_SET_MASTER, 0);
    if (xioctl(k->fd, DRM_IOCTL_MODE_ATOMIC, &(struct drm_mode_atomic){
          .flags = DRM_MODE_ATOMIC_ALLOW_MODESET,
          .count_objs = (uint32_t)a.no,
          .objs_ptr = (uintptr_t)a.objs,
          .count_props_ptr = (uintptr_t)a.counts,
          .props_ptr = (uintptr_t)a.props,
          .prop_values_ptr = (uintptr_t)a.vals }) < 0) {
      fprintf(stderr, "demura-hold: plane detach failed: %s\n", strerror(errno));
    } else {
      fprintf(stderr, "demura-hold: detached %d HFC planes%s\n", g_hfc.nplanes, g_demura_primary_id ? " + primary plane" : "");
    }
  }
  if (k->hfc_fb.fb_id) {
    uint32_t fb_id = k->hfc_fb.fb_id;
    xioctl(k->fd, DRM_IOCTL_MODE_RMFB, &fb_id);
  }
  if (k->fb[0].fb_id) {
    uint32_t fb_id = k->fb[0].fb_id;
    xioctl(k->fd, DRM_IOCTL_MODE_RMFB, &fb_id);
  }
  close(k->fd);
  (void)env_path;
  _exit(0);
}

// Write the runtime metadata Denial needs to detach the HFC planes before a
// DPMS CRTC clear and reattach them (with the calibration CRTC properties) on
// wake. The kernel panics if the CRTC is disabled while skip-blend planes stay
// attached on the Xiaomi 15, so this is not optional when demura is active.
static int demura_write_meta(const char* env_path, Kms* k) {
  if (!env_path || !env_path[0]) return 0;
  char path[640];
  snprintf(path, sizeof path, "%s.meta", env_path);
  FILE* f = fopen(path, "w");
  if (!f) {
    fprintf(stderr, "demura: cannot write metadata %s: %s\n", path, strerror(errno));
    return 1;
  }
  fprintf(f, "# HyperLinux demura runtime metadata v1\n");
  for (int i = 0; i < g_hfc.nplanes; i++) {
    HfcPlane* hp = &g_hfc.planes[i];
    fprintf(f, "HFC %u %u %llu %llu %llu %llu %u %u %u %u %llu %llu %llu %llu %d %llu\n",
            hp->plane_id, k->hfc_fb.fb_id,
            (unsigned long long)hp->src_x, (unsigned long long)hp->src_y,
            (unsigned long long)hp->src_w, (unsigned long long)hp->src_h,
            hp->dst_x, hp->dst_y, hp->dst_w, hp->dst_h,
            (unsigned long long)hp->zpos, (unsigned long long)hp->alpha,
            (unsigned long long)hp->rotation, (unsigned long long)hp->blend_op,
            hp->has_multirect ? 1 : 0, (unsigned long long)hp->multirect_mode);
  }
  for (int i = 0; i < k->nsaved_cp; i++) {
    fprintf(f, "CALIB %u %llu\n", k->saved_cp[i].id, (unsigned long long)k->saved_cp[i].val);
  }
  if (fclose(f) != 0) {
    fprintf(stderr, "demura: metadata write failed %s: %s\n", path, strerror(errno));
    return 1;
  }
  fprintf(stderr, "demura: runtime metadata saved to %s (%d HFC planes, %d calib props)\n",
          path, g_hfc.nplanes, k->nsaved_cp);
  return 0;
}

// Pre-attach panel calibration (demura CRTC properties) and the demura HFC
// skip-blending planes before Denial takes DRM master. Denial later hides these
// plane IDs (HYPERLINUX_DEMURA_PLANES) and keeps its primary-plane commits
// separate; the HFC planes and CRTC calibration props stay attached across
// those commits, so the SDE demura block remains armed.
static int demura_apply(const char* calib_path, const char* hfc_path, const char* env_path) {
  if (calib_path && calib_path[0]) {
    int loaded = calib_load(calib_path);
    fprintf(stderr, "demura: loaded %d calibration props from %s\n", loaded, calib_path);
    if (loaded <= 0) return 1;
  }
  if (hfc_path && hfc_path[0]) {
    if (!hfc_load(hfc_path)) {
      fprintf(stderr, "demura: HFC load failed: %s\n", hfc_path);
      return 1;
    }
    fprintf(stderr, "demura: loaded HFC %ux%u format=0x%x (%d skip planes)\n",
            g_hfc.fb_w, g_hfc.fb_h, g_hfc.format, g_hfc.nplanes);
  }
  Kms k;
  if (!kms_open(&k)) {
    if (k.fd >= 0) close(k.fd);
    return 1;
  }
  if (g_hfc.loaded && !kms_setup_hfc(&k)) {
    fprintf(stderr, "demura: HFC plane setup failed\n");
    kms_close(&k);
    return 1;
  }
  if (xioctl(k.fd, DRM_IOCTL_SET_MASTER, 0) < 0) {
    fprintf(stderr, "demura: SET_MASTER failed: %s\n", strerror(errno));
    kms_close(&k);
    return 1;
  }
  // kms_open() leaves mode_blob creation to kms_modeset(); create it here so
  // the mode-only activation carries a valid MODE_ID blob.
  struct drm_mode_create_blob cb;
  memset(&cb, 0, sizeof cb);
  cb.data = (uintptr_t)&k.mode;
  cb.length = sizeof k.mode;
  if (xioctl(k.fd, DRM_IOCTL_MODE_CREATEPROPBLOB, &cb) < 0 || !cb.blob_id) {
    fprintf(stderr, "demura: mode blob create failed: %s\n", strerror(errno));
    kms_close(&k);
    return 1;
  }
  k.mode_blob = cb.blob_id;
  fprintf(stderr, "demura: KMS conn=%u crtc=%u mode=\"%s\" %dx%d@%u\n",
          k.conn, k.crtc, k.mode.name, k.panel_w, k.panel_h, k.mode.vrefresh);
  AtomicArrays a;
  // Step 1: reset the CRTC/connector and detach planes left by HyperOS,
  // matching the Hyper-iOS relay's proven SDE handshake.
  if (demura_build_reset(&k, &a)) {
    if (atomic_ioctl(&k, &a, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET) == 0) {
      if (atomic_ioctl(&k, &a, DRM_MODE_ATOMIC_ALLOW_MODESET) == 0) {
        fprintf(stderr, "demura: reset commit ok\n");
      } else {
        fprintf(stderr, "demura: reset commit failed: %s (continuing)\n", strerror(errno));
      }
    } else {
      fprintf(stderr, "demura: reset TEST_ONLY failed: %s (continuing)\n", strerror(errno));
    }
  }
  // Step 2: activate the CRTC with the panel's preferred mode (same handshake
  // as the Hyper-iOS relay; a bare mode-only commit does not arm demura yet).
  if (!build_mode_only(&k, k.mode_blob, 0, &a)) { kms_close(&k); return 1; }
  if (atomic_ioctl(&k, &a, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET) != 0) {
    fprintf(stderr, "demura: mode-only TEST_ONLY failed: %s\n", strerror(errno));
    kms_close(&k);
    return 1;
  }
  if (atomic_ioctl(&k, &a, DRM_MODE_ATOMIC_ALLOW_MODESET) != 0) {
    fprintf(stderr, "demura: mode-only commit failed: %s\n", strerror(errno));
    kms_close(&k);
    return 1;
  }
  fprintf(stderr, "demura: mode-only commit ok (crtc=%u mode=%ux%u)\n", k.crtc, k.panel_w, k.panel_h);

  // Step 3: attach primary plane + HFC skip planes + calibration props in one
  // commit. SDE only validates the demura skip-blend geometry when a primary
  // plane is present; an earlier attach-without-primary passed TEST_ONLY but
  // left Denial's first primary-plane TEST_ONLY failing EINVAL. Try plane 129
  // first (Denial's primary), then other full-panel primary candidates.
  Plane* candidates[8];
  int ncand = demura_collect_primaries(&k, candidates, 8);
  if (ncand == 0) {
    fprintf(stderr, "demura: no usable primary plane for attach\n");
    kms_close(&k);
    return 1;
  }
  int attach_ok = 0;
  Plane* attached_primary = NULL;
  for (int ci = 0; ci < ncand && !attach_ok; ci++) {
    Plane* pp = candidates[ci];
    if (!demura_build_attach(&k, pp, &a)) continue;
    errno = 0;
    if (atomic_ioctl(&k, &a, DRM_MODE_ATOMIC_TEST_ONLY) != 0) {
      fprintf(stderr, "demura: attach TEST_ONLY failed (primary=%u): %s\n", pp->id, strerror(errno));
      continue;
    }
    errno = 0;
    if (atomic_ioctl(&k, &a, 0) != 0) {
      fprintf(stderr, "demura: attach commit failed (primary=%u): %s\n", pp->id, strerror(errno));
      continue;
    }
    attach_ok = 1;
    attached_primary = pp;
    fprintf(stderr, "demura: attach ok (primary=%u calib_props=%d hfc_planes=%d hfc_fb=%u black_fb=%u)\n",
            pp->id, k.nsaved_cp, g_hfc.nplanes, k.hfc_fb.fb_id, k.fb[0].fb_id);
  }
  if (!attach_ok) {
    fprintf(stderr, "demura: all attach candidates failed\n");
    kms_close(&k);
    return 1;
  }
  g_demura_primary_id = attached_primary ? attached_primary->id : 0;
  // Drop DRM master while keeping the fd open in a session child so the HFC
  // framebuffers (owned by this DRM file) survive until the session ends.
  xioctl(k.fd, DRM_IOCTL_DROP_MASTER, 0);
  pid_t holder = fork();
  if (holder < 0) {
    fprintf(stderr, "demura: fork holder failed: %s\n", strerror(errno));
    kms_close(&k);
    return 1;
  }
  if (holder == 0) {
    demura_hold_child(&k, env_path);
  }
  if (env_path && env_path[0] && g_hfc.loaded) {
    char tmp[600];
    snprintf(tmp, sizeof tmp, "%s.tmp.%ld", env_path, (long)getpid());
    FILE* f = fopen(tmp, "w");
    if (f) {
      fprintf(f, "HYPERLINUX_DEMURA_PID=%ld\n", (long)holder);
      fprintf(f, "HYPERLINUX_DEMURA_PLANES=");
      for (int i = 0; i < g_hfc.nplanes; i++) {
        fprintf(f, "%s%u", i ? "," : "", g_hfc.planes[i].plane_id);
      }
      fprintf(f, "\nHYPERLINUX_DEMURA_HFC_FB=%u\n", k.hfc_fb.fb_id);
      if (k.fb[0].fb_id) fprintf(f, "HYPERLINUX_DEMURA_BLACK_FB=%u\n", k.fb[0].fb_id);
      if (g_demura_primary_id) fprintf(f, "HYPERLINUX_DEMURA_PRIMARY_PLANE=%u\n", g_demura_primary_id);
      fclose(f);
      rename(tmp, env_path);
      if (demura_write_meta(env_path, &k) != 0) {
        fprintf(stderr, "demura: metadata write failed; Denial cannot safely DPMS off with demura\n");
      }
    }
  }
  fprintf(stderr, "demura: holder pid=%ld keeps HFC fb=%u alive for this session\n",
          (long)holder, k.hfc_fb.fb_id);
  // Parent exits; the child holds the open DRM file and framebuffers.
  return 0;
}

static int demura_cleanup(const char* env_path) {
  if (!env_path || !env_path[0]) return 0;
  FILE* f = fopen(env_path, "r");
  if (!f) {
    fprintf(stderr, "demura-cleanup: no env file %s; nothing to clear\n", env_path);
    return 0;
  }
  char line[512];
  uint32_t plane_ids[8];
  int nplanes = 0;
  uint32_t hfc_fb = 0;
  uint32_t black_fb = 0;
  uint32_t primary_plane = 0;
  while (fgets(line, sizeof line, f)) {
    if (strncmp(line, "HYPERLINUX_DEMURA_PLANES=", 25) == 0) {
      char* p = line + 25;
      while (*p && nplanes < 8) {
        char* comma = strchr(p, ',');
        if (comma) *comma = 0;
        int id = atoi(p);
        if (id > 0) plane_ids[nplanes++] = (uint32_t)id;
        if (!comma) break;
        p = comma + 1;
      }
    } else if (strncmp(line, "HYPERLINUX_DEMURA_HFC_FB=", 25) == 0) {
      int id = atoi(line + 25);
      if (id > 0) hfc_fb = (uint32_t)id;
    } else if (strncmp(line, "HYPERLINUX_DEMURA_BLACK_FB=", 27) == 0) {
      int id = atoi(line + 27);
      if (id > 0) black_fb = (uint32_t)id;
    } else if (strncmp(line, "HYPERLINUX_DEMURA_PRIMARY_PLANE=", 31) == 0) {
      int id = atoi(line + 31);
      if (id > 0) primary_plane = (uint32_t)id;
    }
  }
  fclose(f);
  if (primary_plane && nplanes < 8) plane_ids[nplanes++] = primary_plane;
  if (nplanes == 0 && hfc_fb == 0 && black_fb == 0) return 0;

  int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    fprintf(stderr, "demura-cleanup: open card0 failed: %s\n", strerror(errno));
    return 1;
  }
  struct drm_set_client_cap cap;
  cap.capability = DRM_CLIENT_CAP_UNIVERSAL_PLANES; cap.value = 1;
  xioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &cap);
  cap.capability = DRM_CLIENT_CAP_ATOMIC; cap.value = 1;
  xioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &cap);
  if (xioctl(fd, DRM_IOCTL_SET_MASTER, 0) < 0) {
    fprintf(stderr, "demura-cleanup: SET_MASTER failed: %s\n", strerror(errno));
    close(fd);
    return 1;
  }
  AtomicArrays a;
  aa_reset(&a);
  int ok = 1;
  for (int i = 0; i < nplanes; i++) {
    DProp props[64];
    int np = get_obj_props(fd, plane_ids[i], DRM_MODE_OBJECT_PLANE, props, 64);
    if (np <= 0) { ok = 0; continue; }
    DProp* fb = prop_find(props, np, "FB_ID");
    DProp* crtc = prop_find(props, np, "CRTC_ID");
    if (!fb || !crtc) { ok = 0; continue; }
    uint32_t pp[2] = { fb->id, crtc->id };
    uint64_t vv[2] = { 0, 0 };
    if (!aa_obj(&a, plane_ids[i], 2, pp, vv)) ok = 0;
  }
  if (ok && a.no > 0) {
    if (xioctl(fd, DRM_IOCTL_MODE_ATOMIC, &(struct drm_mode_atomic){
          .flags = DRM_MODE_ATOMIC_ALLOW_MODESET,
          .count_objs = (uint32_t)a.no,
          .objs_ptr = (uintptr_t)a.objs,
          .count_props_ptr = (uintptr_t)a.counts,
          .props_ptr = (uintptr_t)a.props,
          .prop_values_ptr = (uintptr_t)a.vals }) < 0) {
      fprintf(stderr, "demura-cleanup: plane detach failed: %s\n", strerror(errno));
      ok = 0;
    }
  }
  if (hfc_fb) {
    uint32_t fb_id = hfc_fb;
    if (xioctl(fd, DRM_IOCTL_MODE_RMFB, &fb_id) < 0)
      fprintf(stderr, "demura-cleanup: RMFB %u failed: %s\n", hfc_fb, strerror(errno));
  }
  if (black_fb) {
    uint32_t fb_id = black_fb;
    if (xioctl(fd, DRM_IOCTL_MODE_RMFB, &fb_id) < 0)
      fprintf(stderr, "demura-cleanup: RMFB black %u failed: %s\n", black_fb, strerror(errno));
  }
  close(fd);
  if (ok) fprintf(stderr, "demura-cleanup: detached %d planes and removed fb=%u black_fb=%u\n", nplanes, hfc_fb, black_fb);
  return ok ? 0 : 1;
}

int main(int argc, char** argv) {
  const char* stage = "/data/local/tmp/hyperios";
  const char* save_calib_path = NULL;
  const char* save_hfc_path = NULL;
  const char* calib_path = NULL;
  const char* hfc_path = NULL;
  const char* apply_calib_path = NULL;
  const char* apply_hfc_path = NULL;
  const char* apply_env_path = NULL;
  const char* cleanup_env_path = NULL;
  const char* battery_socket = NULL;
  int port = 27042;
  int check = 0;
  int connect_timeout_ms = 180000;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--stage") && i + 1 < argc) stage = argv[++i];
    else if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
    else if (!strcmp(argv[i], "--connect-timeout") && i + 1 < argc) connect_timeout_ms = atoi(argv[++i]) * 1000;
    else if (!strcmp(argv[i], "--check")) check = 1;
    else if (!strcmp(argv[i], "--save-calib") && i + 1 < argc) save_calib_path = argv[++i];
    else if (!strcmp(argv[i], "--save-hfc") && i + 1 < argc) save_hfc_path = argv[++i];
    else if (!strcmp(argv[i], "--calib") && i + 1 < argc) calib_path = argv[++i];
    else if (!strcmp(argv[i], "--hfc") && i + 1 < argc) hfc_path = argv[++i];
    else if (!strcmp(argv[i], "--apply") && i + 3 < argc) {
      apply_calib_path = argv[++i];
      apply_hfc_path = argv[++i];
      apply_env_path = argv[++i];
    }
    else if (!strcmp(argv[i], "--cleanup") && i + 1 < argc) cleanup_env_path = argv[++i];
    else if (!strcmp(argv[i], "--battery-bridge") && i + 1 < argc) battery_socket = argv[++i];
    else {
      fprintf(stderr, "usage: %s [--stage DIR] [--port N] [--connect-timeout SEC] [--calib FILE] [--hfc FILE] [--check] [--save-calib FILE] [--save-hfc FILE] [--apply CALIB HFC ENVFILE] [--cleanup ENVFILE] [--battery-bridge UNIX_SOCKET]\n", argv[0]);
      return 2;
    }
  }
  if (battery_socket) {
    return battery_bridge_main(battery_socket);
  }
  if (cleanup_env_path) return demura_cleanup(cleanup_env_path);
  if (apply_calib_path || apply_hfc_path) {
    return demura_apply(apply_calib_path, apply_hfc_path, apply_env_path);
  }
  if (save_calib_path || save_hfc_path) {
    int rc = 0;
    if (save_calib_path && save_calib(save_calib_path) != 0) rc = 1;
    if (save_hfc_path && save_hfc(save_hfc_path) != 0) rc = 1;
    return rc;
  }
  if (port <= 0 || port > 65535) {
    fprintf(stderr, "panel: invalid port\n");
    return 2;
  }
  if (check) {
    Kms kms;
    if (!kms_open(&kms)) { if (kms.fd >= 0) close(kms.fd); return 1; }
    int rc = kms_test_only_check(&kms);
    kms_close(&kms);
    return rc;
  }
  if (calib_path) {
    int loaded = calib_load(calib_path);
    if (loaded > 0) {
      fprintf(stderr, "panel: loaded calibration snapshot %s (%d props)\n", calib_path, loaded);
    } else {
      fprintf(stderr, "panel: warning: no usable calibration in %s; using live CRTC props\n", calib_path);
    }
  }
  if (hfc_path) {
    if (hfc_load(hfc_path)) {
      fprintf(stderr, "panel: loaded HFC snapshot %s (%ux%u, %u planes)\n", hfc_path, g_hfc.fb_w, g_hfc.fb_h,
              (unsigned)g_hfc.nplanes);
    } else {
      fprintf(stderr, "panel: warning: no usable HFC snapshot in %s; demura may stay off\n", hfc_path);
    }
  }
  int rc = run_relay(stage, port, connect_timeout_ms);
  calib_free();
  hfc_free();
  return rc;
}
