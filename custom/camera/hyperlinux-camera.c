/* SPDX-License-Identifier: MIT */
/*
 * HyperLinux Android-side camera backend helper.
 *
 * Runs as root outside the chroot (beside the takeover supervisor) and uses
 * the Android Camera2 NDK to enumerate lenses and stream NV12 preview/stills
 * over a Unix socket. The Camera2 bridge is adapted from Hyper-iOS
 * relay/hostlinks-camera.c (MIT, same author); this wrapper adds the small
 * hostlink utility functions it needs and a HyperLinux CLI.
 *
 *   hyperlinux-camera --capabilities JSON_FILE
 *   hyperlinux-camera --bridge SOCKET_PATH
 */
#include "hostlinks.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

volatile sig_atomic_t hl_stop = 0;

static void on_signal(int sig) {
  (void)sig;
  hl_stop = 1;
}

void hl_setup_process(void) {
  signal(SIGPIPE, SIG_IGN);
  signal(SIGTERM, on_signal);
  signal(SIGINT, on_signal);
  signal(SIGHUP, on_signal);
}

uint32_t hl_rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

uint64_t hl_rd64(const uint8_t *p) {
  return (uint64_t)hl_rd32(p) | ((uint64_t)hl_rd32(p + 4) << 32);
}

void hl_wr32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xff);
  p[1] = (uint8_t)((v >> 8) & 0xff);
  p[2] = (uint8_t)((v >> 16) & 0xff);
  p[3] = (uint8_t)((v >> 24) & 0xff);
}

void hl_wr64(uint8_t *p, uint64_t v) {
  hl_wr32(p, (uint32_t)(v & 0xffffffffu));
  hl_wr32(p + 4, (uint32_t)(v >> 32));
}

int hl_poll_in(int fd, int timeout_ms) {
  struct pollfd p = { fd, POLLIN, 0 };
  int rc;
  do {
    rc = poll(&p, 1, timeout_ms);
  } while (rc < 0 && errno == EINTR);
  if (rc <= 0) return rc;
  return (p.revents & POLLIN) ? 1 : 0;
}

ssize_t hl_read_full(int fd, void *buf, size_t len) {
  uint8_t *p = buf;
  size_t done = 0;
  while (done < len && !hl_stop) {
    if (hl_poll_in(fd, 200) <= 0) continue;
    ssize_t rd = read(fd, p + done, len - done);
    if (rd < 0) {
      if (errno == EINTR || errno == EAGAIN) continue;
      return -1;
    }
    if (rd == 0) return (ssize_t)done;
    done += (size_t)rd;
  }
  return (ssize_t)done;
}

int hl_write_all(int fd, const void *buf, size_t len) {
  const uint8_t *p = buf;
  size_t done = 0;
  while (done < len) {
    ssize_t wr = write(fd, p + done, len - done);
    if (wr < 0) {
      if (errno == EINTR) continue;
      return 0;
    }
    if (wr == 0) return 0;
    done += (size_t)wr;
  }
  return 1;
}

int hl_connect_unix(const char *path, int timeout_ms) {
  if (!path || !path[0]) return -1;
  if (strlen(path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) return -1;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return -1;
  struct sockaddr_un sa;
  memset(&sa, 0, sizeof sa);
  sa.sun_family = AF_UNIX;
  snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  int rc = connect(fd, (struct sockaddr *)&sa, sizeof sa);
  if (rc != 0 && errno == EINPROGRESS) {
    struct pollfd p = { fd, POLLOUT, 0 };
    do {
      rc = poll(&p, 1, timeout_ms);
    } while (rc < 0 && errno == EINTR);
    if (rc > 0) {
      int err = 0;
      socklen_t slen = sizeof err;
      if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &slen) == 0 && err == 0) rc = 0;
      else rc = -1;
    }
  }
  if (rc != 0) {
    close(fd);
    return -1;
  }
  if (flags >= 0) fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
  return fd;
}

int hl_connect_unix_retry(const char *path, int timeout_ms) {
  int waited = 0;
  while (!hl_stop) {
    int fd = hl_connect_unix(path, 100);
    if (fd >= 0) return fd;
    if (waited >= timeout_ms) return -1;
    usleep(50000);
    waited += 50;
  }
  return -1;
}

int main(int argc, char **argv) {
  hl_setup_process();
  if (argc == 3 && (!strcmp(argv[1], "--capabilities") ||
                    !strcmp(argv[1], "--camera-capabilities"))) {
    return hostlinks_camera_capabilities(argv[2]);
  }
  if (argc == 3 && (!strcmp(argv[1], "--bridge") ||
                    !strcmp(argv[1], "--camera-bridge"))) {
    return hostlinks_camera_bridge(argv[2]);
  }
  fprintf(stderr,
          "usage: %s --capabilities JSON_FILE\n"
          "       %s --bridge SOCKET_PATH\n",
          argv[0], argv[0]);
  return 2;
}
