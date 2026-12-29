/* SPDX-License-Identifier: MIT */
#ifndef HYPERIOS_HOSTLINKS_H
#define HYPERIOS_HOSTLINKS_H

#include <stdint.h>
#include <stddef.h>
#include <signal.h>
#include <sys/types.h>

extern volatile sig_atomic_t hl_stop;

void hl_setup_process(void);
int hl_connect_unix(const char *path, int timeout_ms);
int hl_connect_unix_retry(const char *path, int timeout_ms);
ssize_t hl_read_full(int fd, void *buf, size_t len);
int hl_write_all(int fd, const void *buf, size_t len);
int hl_poll_in(int fd, int timeout_ms);
uint32_t hl_rd32(const uint8_t *p);
uint64_t hl_rd64(const uint8_t *p);
void hl_wr32(uint8_t *p, uint32_t v);
void hl_wr64(uint8_t *p, uint64_t v);

int hostlinks_audio_bridge(const char *audio_socket, const char *volume_socket);
int hostlinks_net_bridge(const char *image_dir, const char *wifi_socket);
int hostlinks_cellular_snapshot(const char *input, const char *output);
int hostlinks_camera_bridge(const char *socket_path);
int hostlinks_camera_capabilities(const char *json_path);

#endif
