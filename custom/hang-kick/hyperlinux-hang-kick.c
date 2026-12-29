/* SPDX-License-Identifier: MIT */
/*
 * Keep Xiaomi's kernel hang_detect watchdog satisfied during a HyperLinux
 * takeover.
 *
 * HyperOS's system_server (via libscout.so ScoutSystemMonitor.WDTMonitor(long))
 * periodically opens /dev/Monitor_Hang and calls:
 *     ioctl(fd, 0x8004700a, timeout_seconds)
 * with timeout 120. The kernel (drivers/xiaomi/hangdetect) counts down and
 * reboots the phone when system_server stops kicking during our takeover
 * (~2 minutes after stopping zygote). This helper repeats the same ioctl every
 * 20 seconds while the session runs; it exits when its parent supervisor dies.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <unistd.h>

#define HANG_DEVICE "/dev/Monitor_Hang"
#define HANG_KICK_IOCTL 0x8004700aUL

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
  (void)sig;
  g_stop = 1;
}

int main(int argc, char **argv) {
  unsigned long timeout = 120;
  int interval_s = 20;
  int once = 0;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--once")) once = 1;
    else if (!strcmp(argv[i], "--timeout") && i + 1 < argc) timeout = strtoul(argv[++i], NULL, 10);
    else if (!strcmp(argv[i], "--interval") && i + 1 < argc) interval_s = atoi(argv[++i]);
    else {
      fprintf(stderr, "usage: %s [--timeout SEC] [--interval SEC] [--once]\n", argv[0]);
      return 2;
    }
  }
  if (interval_s < 1) interval_s = 1;
  if (timeout < 1) timeout = 120;

  signal(SIGPIPE, SIG_IGN);
  signal(SIGTERM, on_signal);
  signal(SIGINT, on_signal);
  signal(SIGHUP, on_signal);
#ifdef PR_SET_PDEATHSIG
  prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0);
#endif

  int fd = open(HANG_DEVICE, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    fprintf(stderr, "hangkick: open %s failed: %s\n", HANG_DEVICE, strerror(errno));
    return 1;
  }
  fprintf(stderr, "hangkick: opened %s, kick ioctl=0x%lx timeout=%lu interval=%ds\n",
          HANG_DEVICE, (unsigned long)HANG_KICK_IOCTL, timeout, interval_s);
  while (!g_stop) {
    errno = 0;
    int rc = ioctl(fd, HANG_KICK_IOCTL, timeout);
    if (rc != 0) {
      fprintf(stderr, "hangkick: ioctl failed: %s (errno=%d)\n", strerror(errno), errno);
    } else {
      fprintf(stderr, "hangkick: kicked hang_detect (timeout=%lu)\n", timeout);
    }
    if (once) break;
    for (int i = 0; i < interval_s * 10 && !g_stop; i++) usleep(100000);
  }
  close(fd);
  return 0;
}
