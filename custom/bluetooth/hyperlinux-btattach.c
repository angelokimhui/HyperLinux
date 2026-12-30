// SPDX-License-Identifier: MIT
// HyperLinux Bluetooth HCI attach helper for Xiaomi 15 (dada).
//
// The Android vendor Bluetooth HAL talks to the Brahma controller on
// /dev/ttyHS0 at 8,000,000 baud using a custom termios BOTHER rate. BlueZ's
// stock btattach only accepts termios Bxxx constants (<=4 Mbaud), so it
// rejects 8000000. This helper sets termios2 BOTHER 8000000, switches the tty
// to the kernel N_HCI line discipline and attaches the generic H4 protocol
// (the Android HAL has already loaded the firmware; no btqca download is
// needed), then keeps the fd open until SIGTERM.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

struct hio_termios2 {
  uint32_t c_iflag, c_oflag, c_cflag, c_lflag;
  uint8_t c_line;
  uint8_t c_cc[19];
  uint32_t c_ispeed, c_ospeed;
};

#define HIO_TCGETS2 _IOR('T', 0x2A, struct hio_termios2)
#define HIO_TCSETS2 _IOW('T', 0x2B, struct hio_termios2)
#define HIO_N_HCI 15
#define HIO_BOTHER 0010000
#define HIO_HCIUARTSETPROTO _IOW('U', 200, int)
#define HIO_HCIUARTGETDEVICE _IOR('U', 202, int)
#define HIO_HCIUARTSETFLAGS _IOW('U', 203, int)
#define HIO_HCI_UART_H4 0
#define HIO_HCI_UART_RESET_ON_INIT 1

static volatile sig_atomic_t g_stop = 0;
static void on_signal(int sig) { (void)sig; g_stop = 1; }
static int xioctl(int fd, unsigned long req, void *arg) {
  int r;
  do r = ioctl(fd, req, arg); while (r < 0 && errno == EINTR);
  return r;
}

int main(int argc, char **argv) {
  const char *tty = "/dev/ttyHS0";
  unsigned int baud = 8000000;
  int probe = 0;
  int send_reset = 0;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--tty") && i + 1 < argc) tty = argv[++i];
    else if (!strcmp(argv[i], "--baud") && i + 1 < argc) baud = (unsigned)strtoul(argv[++i], NULL, 10);
    else if (!strcmp(argv[i], "--probe")) probe = 1;
    else if (!strcmp(argv[i], "--send-reset")) send_reset = 1;
    else if (!strcmp(argv[i], "--help")) {
      fprintf(stderr, "usage: %s [--tty PATH] [--baud RATE] [--probe]\n", argv[0]);
      return 0;
    } else {
      fprintf(stderr, "btattach: unknown argument %s\n", argv[i]);
      return 2;
    }
  }
  int fd = open(tty, O_RDWR | O_NOCTTY);
  if (fd < 0) {
    fprintf(stderr, "btattach: open %s failed: %s\n", tty, strerror(errno));
    return 1;
  }
  if (tcflush(fd, TCIOFLUSH) < 0)
    fprintf(stderr, "btattach: tcflush warning: %s\n", strerror(errno));

  struct hio_termios2 tio;
  memset(&tio, 0, sizeof tio);
  if (xioctl(fd, HIO_TCGETS2, &tio) < 0) {
    fprintf(stderr, "btattach: TCGETS2 failed: %s\n", strerror(errno));
    close(fd);
    return 1;
  }
  tio.c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
  tio.c_oflag &= ~OPOST;
  tio.c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
  tio.c_cflag &= ~(CSIZE | PARENB | 0010017u);
  tio.c_cflag |= CS8 | CLOCAL | CREAD | CRTSCTS | HIO_BOTHER;
  tio.c_ispeed = baud;
  tio.c_ospeed = baud;
  tio.c_cc[VMIN] = 1;
  tio.c_cc[VTIME] = 0;
  if (xioctl(fd, HIO_TCSETS2, &tio) < 0) {
    fprintf(stderr, "btattach: TCSETS2(%u) failed: %s\n", baud, strerror(errno));
    close(fd);
    return 1;
  }
  struct hio_termios2 rb;
  memset(&rb, 0, sizeof rb);
  if (xioctl(fd, HIO_TCGETS2, &rb) == 0) {
    fprintf(stderr, "btattach: termios2 speed in=%u out=%u cflag=0x%x\n",
            rb.c_ispeed, rb.c_ospeed, rb.c_cflag);
  }
  if (probe) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    tcflush(fd, TCIFLUSH);
    if (send_reset) {
      const unsigned char rst[4] = {0x01, 0x03, 0x0c, 0x00};
      ssize_t w = write(fd, rst, sizeof rst);
      fprintf(stderr, "btattach: probe wrote HCI_Reset (%zd bytes)\n", w);
      usleep(100000);
    }
    unsigned char buf[512];
    size_t total = 0;
    for (int i = 0; i < 40 && total < sizeof buf; i++) {
      ssize_t n = read(fd, buf + total, sizeof buf - total);
      if (n > 0) total += (size_t)n;
      usleep(50000);
    }
    fprintf(stderr, "btattach: probe read %zu bytes:\n", total);
    for (size_t i = 0; i < total && i < 128; i++)
      fprintf(stderr, "%02x%s", buf[i], (i % 16 == 15) ? "\n" : " ");
    fprintf(stderr, "\n");
    close(fd);
    return 0;
  }
  int ldisc = HIO_N_HCI;
  if (xioctl(fd, TIOCSETD, &ldisc) < 0) {
    fprintf(stderr, "btattach: TIOCSETD(N_HCI) failed: %s\n", strerror(errno));
    close(fd);
    return 1;
  }
  /* hci_ldisc passes these ioctl arguments by value and returns the device
   * index from HCIUARTGETDEVICE directly (not through a pointer). */
  unsigned long flags = 1ul << HIO_HCI_UART_RESET_ON_INIT;
  if (xioctl(fd, HIO_HCIUARTSETFLAGS, (void *)flags) < 0) {
    fprintf(stderr, "btattach: HCIUARTSETFLAGS failed: %s\n", strerror(errno));
    close(fd);
    return 1;
  }
  int proto = HIO_HCI_UART_H4;
  if (xioctl(fd, HIO_HCIUARTSETPROTO, (void *)(long)proto) < 0) {
    fprintf(stderr, "btattach: HCIUARTSETPROTO(H4) failed: %s\n", strerror(errno));
    close(fd);
    return 1;
  }
  int dev_id;
  do dev_id = ioctl(fd, HIO_HCIUARTGETDEVICE); while (dev_id < 0 && errno == EINTR);
  if (dev_id < 0) {
    fprintf(stderr, "btattach: HCIUARTGETDEVICE failed: %s\n", strerror(errno));
    close(fd);
    return 1;
  }
  fprintf(stderr, "btattach: attached %s h4 @ %u baud -> hci%d\n", tty, baud, dev_id);
  fflush(stderr);
  signal(SIGTERM, on_signal);
  signal(SIGINT, on_signal);
  signal(SIGHUP, on_signal);
  while (!g_stop) pause();
  close(fd);
  return 0;
}
