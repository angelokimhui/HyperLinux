// SPDX-License-Identifier: MIT
// HyperLinux Bluetooth HCI attach helper for Xiaomi 15 (dada).
//
// The Android vendor Bluetooth HAL talks to the Brahma controller on
// /dev/ttyHS0 at 8,000,000 baud using a custom termios BOTHER rate.  After
// firmware download the controller uses Qualcomm HCI IBS (in-band sleep):
// single-byte 0xFD/0xFE/0xFC control markers are interleaved with H4 frames
// on the UART.  The generic kernel H4 line discipline rejects those bytes as
// invalid H4 packet types ("Frame reassembly failed (-84)"), while the
// kernel's QCA line discipline expects to download firmware itself at 115200.
//
// This helper therefore bridges in userspace:
//   ttyHS0 (raw 8 Mbaud + CRTSCTS, H4 + IBS parser/waker)
//       <-> PTY pair <-> N_HCI/H4 line discipline on the PTY slave (hci0)
// The kernel sees a clean normal H4 controller and BlueZ works unchanged.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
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

#define IBS_SLEEP_IND 0xFE
#define IBS_WAKE_IND 0xFD
#define IBS_WAKE_ACK 0xFC

#define PTY_BUF 4096
#define H4_MAX_FRAME 8192

static volatile sig_atomic_t g_stop = 0;
static int g_tty_fd = -1;
static int g_master_fd = -1;
static int g_slave_fd = -1;

static pthread_mutex_t g_state_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_tty_write_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_ibs_cond = PTHREAD_COND_INITIALIZER;
static int g_tx_awake = 0; /* controller acknowledged our WAKE_IND */
static int g_saw_wake_ack = 0;
static int g_saw_wake_ind = 0;
static int g_verbose = 0;

static void on_signal(int sig) { (void)sig; g_stop = 1; }

static int xioctl(int fd, unsigned long req, void *arg) {
  int r;
  do r = ioctl(fd, req, arg); while (r < 0 && errno == EINTR);
  return r;
}

static int poll_fd(int fd, short events, int timeout_ms) {
  struct pollfd p = { .fd = fd, .events = events };
  int r;
  do r = poll(&p, 1, timeout_ms); while (r < 0 && errno == EINTR);
  return r;
}

/* Serialized non-blocking write to ttyHS0 (CTS flow control may backpressure). */
static int tty_write_all(const void *buf, size_t len, int timeout_ms) {
  const unsigned char *p = buf;
  size_t off = 0;
  int rc = 0;
  pthread_mutex_lock(&g_tty_write_lock);
  while (off < len && !g_stop) {
    ssize_t n = write(g_tty_fd, p + off, len - off);
    if (n > 0) {
      off += (size_t)n;
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (poll_fd(g_tty_fd, POLLOUT, timeout_ms) > 0)
        continue;
      rc = -ETIMEDOUT;
      break;
    }
    rc = -errno;
    break;
  }
  pthread_mutex_unlock(&g_tty_write_lock);
  return rc;
}

static void send_ibs(unsigned char cmd) {
  ssize_t n;
  pthread_mutex_lock(&g_tty_write_lock);
  n = write(g_tty_fd, &cmd, 1);
  pthread_mutex_unlock(&g_tty_write_lock);
  if (n != 1 && g_verbose)
    fprintf(stderr, "btbridge: write IBS 0x%02x failed: %s\n", cmd,
            n < 0 ? strerror(errno) : "short write");
}

static int master_write_all(const void *buf, size_t len) {
  const unsigned char *p = buf;
  size_t off = 0;
  while (off < len && !g_stop) {
    ssize_t n = write(g_master_fd, p + off, len - off);
    if (n > 0) {
      off += (size_t)n;
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (poll_fd(g_master_fd, POLLOUT, 200) > 0)
        continue;
      continue;
    }
    return -1;
  }
  return 0;
}

struct rx_state {
  int state; /* 0 idle, 1 header, 2 payload */
  int type;
  size_t total;
  size_t need;
  unsigned char frame[H4_MAX_FRAME];
};

static size_t h4_header_len(int type) {
  switch (type) {
  case 0x01: return 3; /* Command: opcode(2) + plen */
  case 0x02: return 4; /* ACL: handle(2) + dlen(2) */
  case 0x03: return 3; /* SCO: handle(2) + dlen(1) */
  case 0x04: return 2; /* Event: evt + plen */
  case 0x05: return 4; /* ISO: handle(2) + dlen(2) */
  default: return 0;
  }
}

static size_t h4_payload_len(const unsigned char *f, int type,
                             size_t hdr_len) {
  (void)hdr_len;
  switch (type) {
  case 0x01: return f[3];
  case 0x02: return (size_t)f[3] | ((size_t)f[4] << 8);
  case 0x03: return f[3];
  case 0x04: return f[2];
  case 0x05: return (size_t)f[3] | ((size_t)f[4] << 8);
  default: return 0;
  }
}

static void *rx_thread(void *arg) {
  (void)arg;
  unsigned char buf[1024];
  struct rx_state st;
  memset(&st, 0, sizeof(st));

  while (!g_stop) {
    int pr = poll_fd(g_tty_fd, POLLIN, 200);
    if (pr <= 0)
      continue;
    ssize_t n = read(g_tty_fd, buf, sizeof(buf));
    if (n <= 0)
      continue;
    for (ssize_t i = 0; i < n && !g_stop; i++) {
      unsigned char b = buf[i];
      if (st.state == 0) {
        if (b == IBS_WAKE_IND) {
          if (!g_saw_wake_ind) {
            g_saw_wake_ind = 1;
            fprintf(stderr, "btbridge: device IBS WAKE_IND; sending WAKE_ACK\n");
            fflush(stderr);
          }
          send_ibs(IBS_WAKE_ACK);
          continue;
        }
        if (b == IBS_SLEEP_IND) {
          /* This only reports the controller's TX side going idle.  The host
           * never sends IBS SLEEP_IND, so the controller's RX (host->device)
           * stays awake and must not be woken again. */
          if (g_verbose) {
            fprintf(stderr, "btbridge: device IBS SLEEP_IND\n");
            fflush(stderr);
          }
          continue;
        }
        if (b == IBS_WAKE_ACK) {
          pthread_mutex_lock(&g_state_lock);
          if (!g_saw_wake_ack) {
            g_saw_wake_ack = 1;
            fprintf(stderr, "btbridge: controller IBS WAKE_ACK\n");
            fflush(stderr);
          }
          g_tx_awake = 1;
          pthread_cond_broadcast(&g_ibs_cond);
          pthread_mutex_unlock(&g_state_lock);
          continue;
        }
        size_t hl = h4_header_len(b);
        if (hl == 0) {
          if (g_verbose) {
            fprintf(stderr, "btbridge: dropping stray byte 0x%02x\n", b);
            fflush(stderr);
          }
          continue;
        }
        st.type = b;
        st.frame[0] = b;
        st.total = 1;
        st.need = 1 + hl;
        st.state = 1;
      } else if (st.state == 1) {
        if (st.total >= sizeof(st.frame)) {
          st.state = 0;
          continue;
        }
        st.frame[st.total++] = b;
        if (st.total == st.need) {
          size_t hl = h4_header_len(st.type);
          size_t plen = h4_payload_len(st.frame, st.type, hl);
          if (st.total + plen > sizeof(st.frame)) {
            if (g_verbose) {
              fprintf(stderr, "btbridge: oversized H4 frame type=0x%02x plen=%zu\n",
                      st.type, plen);
              fflush(stderr);
            }
            st.state = 0;
            continue;
          }
          if (plen == 0) {
            if (g_verbose) {
              fprintf(stderr, "btbridge: RX H4 type=0x%02x len=%zu:", st.type, st.total);
              for (size_t k = 0; k < st.total && k < 24; k++) fprintf(stderr, " %02x", st.frame[k]);
              fprintf(stderr, "\n"); fflush(stderr);
            }
            master_write_all(st.frame, st.total);
            st.state = 0;
          } else {
            st.need += plen;
            st.state = 2;
          }
        }
      } else {
        if (st.total >= sizeof(st.frame)) {
          st.state = 0;
          continue;
        }
        st.frame[st.total++] = b;
        if (st.total == st.need) {
          if (g_verbose) {
            fprintf(stderr, "btbridge: RX H4 type=0x%02x len=%zu:", st.type, st.total);
            for (size_t k = 0; k < st.total && k < 24; k++) fprintf(stderr, " %02x", st.frame[k]);
            fprintf(stderr, "\n"); fflush(stderr);
          }
          master_write_all(st.frame, st.total);
          st.state = 0;
        }
      }
    }
  }
  return NULL;
}

static int wait_controller_awake(void) {
  static int warned;
  for (int attempt = 0; attempt < 10 && !g_stop; attempt++) {
    pthread_mutex_lock(&g_state_lock);
    if (g_tx_awake) {
      pthread_mutex_unlock(&g_state_lock);
      return 0;
    }
    pthread_mutex_unlock(&g_state_lock);

    send_ibs(IBS_WAKE_IND);

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 100 * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
      ts.tv_sec++;
      ts.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&g_state_lock);
    while (!g_tx_awake && !g_stop) {
      int r = pthread_cond_timedwait(&g_ibs_cond, &g_state_lock, &ts);
      if (r == ETIMEDOUT)
        break;
    }
    int awake = g_tx_awake;
    pthread_mutex_unlock(&g_state_lock);
    if (awake)
      return 0;
  }
  if (!warned) {
    warned = 1;
    fprintf(stderr, "btbridge: controller did not acknowledge WAKE_IND; continuing\n");
    fflush(stderr);
  }
  return 0;
}

static void *tx_thread(void *arg) {
  (void)arg;
  unsigned char buf[PTY_BUF];

  while (!g_stop) {
    int pr = poll_fd(g_master_fd, POLLIN, 200);
    if (pr <= 0)
      continue;
    ssize_t n = read(g_master_fd, buf, sizeof(buf));
    if (n <= 0)
      continue;
    if (g_verbose) {
      fprintf(stderr, "btbridge: TX H4 len=%zd:", n);
      for (ssize_t k = 0; k < n && k < 24; k++) fprintf(stderr, " %02x", buf[k]);
      fprintf(stderr, "\n"); fflush(stderr);
    }
    if (wait_controller_awake() < 0) {
      fprintf(stderr, "btbridge: controller did not acknowledge WAKE_IND\n");
      fflush(stderr);
      break;
    }
    if (tty_write_all(buf, (size_t)n, 500) < 0 && !g_stop) {
      fprintf(stderr, "btbridge: write H4 to tty failed\n");
      fflush(stderr);
      break;
    }
  }
  return NULL;
}

static int attach_pty_hci(const char *tty, unsigned int baud, int probe,
                          int send_reset);

int main(int argc, char **argv) {
  const char *tty = "/dev/ttyHS0";
  unsigned int baud = 8000000;
  int probe = 0, send_reset = 0, verbose = 0;

  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--tty") && i + 1 < argc) tty = argv[++i];
    else if (!strcmp(argv[i], "--baud") && i + 1 < argc) baud = (unsigned)strtoul(argv[++i], NULL, 10);
    else if (!strcmp(argv[i], "--probe")) probe = 1;
    else if (!strcmp(argv[i], "--send-reset")) send_reset = 1;
    else if (!strcmp(argv[i], "--verbose")) verbose = 1;
    else if (!strcmp(argv[i], "--help")) {
      fprintf(stderr, "usage: %s [--tty PATH] [--baud RATE] [--probe] [--send-reset] [--verbose]\n", argv[0]);
      return 0;
    } else {
      fprintf(stderr, "btattach: unknown argument %s\n", argv[i]);
      return 2;
    }
  }
  g_verbose = verbose;
  return attach_pty_hci(tty, baud, probe, send_reset);
}

static int configure_tty(const char *tty, unsigned int baud, int nonblock) {
  int fd = open(tty, O_RDWR | O_NOCTTY | (nonblock ? O_NONBLOCK : 0));
  if (fd < 0) {
    fprintf(stderr, "btattach: open %s failed: %s\n", tty, strerror(errno));
    return -1;
  }
  if (tcflush(fd, TCIOFLUSH) < 0 && g_verbose)
    fprintf(stderr, "btattach: tcflush warning: %s\n", strerror(errno));
  struct hio_termios2 tio;
  memset(&tio, 0, sizeof tio);
  if (xioctl(fd, HIO_TCGETS2, &tio) < 0) {
    fprintf(stderr, "btattach: TCGETS2 failed: %s\n", strerror(errno));
    close(fd);
    return -1;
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
    return -1;
  }
  struct hio_termios2 rb;
  memset(&rb, 0, sizeof rb);
  if (xioctl(fd, HIO_TCGETS2, &rb) == 0) {
    fprintf(stderr, "btattach: termios2 speed in=%u out=%u cflag=0x%x\n",
            rb.c_ispeed, rb.c_ospeed, rb.c_cflag);
  }
  return fd;
}

static void quiesce_tty(void) {
  if (g_tty_fd < 0)
    return;
  struct hio_termios2 tio;
  memset(&tio, 0, sizeof tio);
  if (xioctl(g_tty_fd, HIO_TCGETS2, &tio) == 0) {
    tio.c_cflag &= ~CRTSCTS;
    xioctl(g_tty_fd, HIO_TCSETS2, &tio);
  }
  tcflow(g_tty_fd, TCOOFF);
  tcflush(g_tty_fd, TCOFLUSH);
  tcflow(g_tty_fd, TCOON);
  tcflush(g_tty_fd, TCIFLUSH);
}

static int attach_pty_hci(const char *tty, unsigned int baud, int probe,
                          int send_reset) {
  if (probe) {
    int fd = configure_tty(tty, baud, 1);
    if (fd < 0)
      return 1;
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
      if (poll_fd(fd, POLLIN, 50) > 0) {
        ssize_t n = read(fd, buf + total, sizeof buf - total);
        if (n > 0) total += (size_t)n;
      }
    }
    fprintf(stderr, "btattach: probe read %zu bytes:\n", total);
    for (size_t i = 0; i < total && i < 128; i++)
      fprintf(stderr, "%02x%s", buf[i], (i % 16 == 15) ? "\n" : " ");
    fprintf(stderr, "\n");
    close(fd);
    return 0;
  }

  g_tty_fd = configure_tty(tty, baud, 1);
  if (g_tty_fd < 0)
    return 1;

  g_master_fd = posix_openpt(O_RDWR | O_NOCTTY);
  if (g_master_fd < 0 || grantpt(g_master_fd) < 0 || unlockpt(g_master_fd) < 0) {
    fprintf(stderr, "btattach: PTY master setup failed: %s\n", strerror(errno));
    close(g_tty_fd);
    return 1;
  }
  char *slave_name = ptsname(g_master_fd);
  if (!slave_name) {
    fprintf(stderr, "btattach: ptsname failed: %s\n", strerror(errno));
    close(g_tty_fd); close(g_master_fd);
    return 1;
  }
  g_slave_fd = open(slave_name, O_RDWR | O_NOCTTY);
  if (g_slave_fd < 0) {
    fprintf(stderr, "btattach: open %s failed: %s\n", slave_name, strerror(errno));
    close(g_tty_fd); close(g_master_fd);
    return 1;
  }
  /* Make PTY transparent; N_HCI receives raw H4 bytes via the slave. */
  struct termios st;
  if (tcgetattr(g_slave_fd, &st) == 0) {
    cfmakeraw(&st);
    st.c_cflag |= CLOCAL | CREAD;
    tcsetattr(g_slave_fd, TCSANOW, &st);
  }

  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_signal;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGTERM, &sa, NULL);
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGHUP, &sa, NULL);
  signal(SIGPIPE, SIG_IGN);

  pthread_t rxt, txt;
  if (pthread_create(&rxt, NULL, rx_thread, NULL) != 0 ||
      pthread_create(&txt, NULL, tx_thread, NULL) != 0) {
    fprintf(stderr, "btattach: pthread_create failed\n");
    return 1;
  }

  /* Attach kernel N_HCI/H4 to the PTY slave side. */
  int ldisc = HIO_N_HCI;
  if (xioctl(g_slave_fd, TIOCSETD, &ldisc) < 0) {
    fprintf(stderr, "btattach: TIOCSETD(N_HCI) on PTY failed: %s\n", strerror(errno));
    g_stop = 1;
    return 1;
  }
  unsigned long flags = 1ul << HIO_HCI_UART_RESET_ON_INIT;
  if (xioctl(g_slave_fd, HIO_HCIUARTSETFLAGS, (void *)flags) < 0) {
    fprintf(stderr, "btattach: HCIUARTSETFLAGS failed: %s\n", strerror(errno));
    g_stop = 1;
    return 1;
  }
  int proto = HIO_HCI_UART_H4;
  if (xioctl(g_slave_fd, HIO_HCIUARTSETPROTO, (void *)(long)proto) < 0) {
    fprintf(stderr, "btattach: HCIUARTSETPROTO(H4) on PTY failed: %s\n", strerror(errno));
    g_stop = 1;
    return 1;
  }
  int dev_id;
  do dev_id = ioctl(g_slave_fd, HIO_HCIUARTGETDEVICE); while (dev_id < 0 && errno == EINTR);
  if (dev_id < 0) {
    fprintf(stderr, "btattach: HCIUARTGETDEVICE failed: %s\n", strerror(errno));
    g_stop = 1;
    return 1;
  }
  fprintf(stderr,
          "btattach: IBS/H4 PTY bridge attached %s @ %u baud -> %s -> hci%d\n",
          tty, baud, slave_name, dev_id);
  fflush(stderr);

  while (!g_stop)
    pause();

  pthread_mutex_lock(&g_state_lock);
  pthread_cond_broadcast(&g_ibs_cond);
  pthread_mutex_unlock(&g_state_lock);
  pthread_join(rxt, NULL);
  pthread_join(txt, NULL);
  /* Closing the PTY slave/N_HCI or the CTS-gated UART can block in
   * tty_wait_until_sent if the controller is asleep. Disable CTS wait and
   * flush the UART output before letting process exit release the fds. */
  quiesce_tty();
  _exit(0);
}
