/* SPDX-License-Identifier: MIT */
/*
 * HyperLinux Android-side network / Wi-Fi / SIM bridge helper.
 *
 * Ported from Hyper-iOS relay/hostlinks-net.c and relay/hostlinks-cellular.c
 * (MIT, same author) for HyperLinux's shared-network-namespace chroot:
 *
 *   --prepare STAGE ROOTFS   capture Android connectivity, Wi-Fi state/scan,
 *                            active default routes and SIM/telephony state
 *                            BEFORE system_server is stopped, and write a
 *                            network plan + JSON state under STAGE/network.
 *   --apply STAGE ROOTFS     during the takeover, install the captured
 *                            default routes in a private routing table
 *                            (pref 520, table 51820), write resolv.conf and
 *                            publish the state JSON under ROOTFS/run/hyperlinux.
 *   --cleanup STAGE ROOTFS   remove the private rule/table before HyperOS is
 *                            restarted.
 *
 * Unlike Hyper-iOS's VM guest, HyperLinux runs in Android's network namespace,
 * so no virtual Wi-Fi/cellular device is needed: the ported parsers extract
 * live Android state and the Linux side gets usable routes + DNS directly.
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define ROUTE_TABLE 51820
#define ROUTE_PREF  520
#define MAX_SCAN_RESULTS 64
#define SIM_SLOTS 2
#define CARRIER_BYTES 61
#define ARRAY_LEN(a) ((int)(sizeof(a) / sizeof((a)[0])))

enum {
  SEC_UNKNOWN = 0,
  SEC_OPEN = 1,
  SEC_WEP = 2,
  SEC_WPA2_PSK = 3,
  SEC_WPA3_SAE = 4,
  SEC_EAP = 5,
};

struct ScanResult {
  int32_t rssi;
  uint32_t freq;
  uint16_t cap;
  uint8_t sec;
  uint8_t ssid_len;
  uint8_t ssid[32];
  uint8_t bssid[6];
};

struct WifiState {
  int powered;
  int associated;
  int32_t rssi;
  uint32_t freq;
  uint32_t speed;
  uint8_t ssid[32];
  int ssid_len;
  uint8_t bssid[6];
  uint8_t sec;
  char standard[32];
  char supplicant_state[48];
};

struct IfacePlan {
  char iface[IFNAMSIZ];
  char gw[64];
  char addr[64];
  int metric;
  char transport[16];
  char dns[4][64];
  int ndns;
};

struct WifiConnectivity {
  int valid;
  int cell_valid;
  char iface[IFNAMSIZ];
  char cell_iface[IFNAMSIZ];
  int dns_count;
  char dns[4][64];
  char ssid[64];
  char bssid[32];
  int rssi;
  int freq;
  int speed;
  int sec;
  char standard[32];
  char supplicant_state[48];
};

struct CellSlot {
  int seen;
  int voice_state;
  int data_state;
  int bars;
  int type;
  int has_display;
  int display_type;
  char network_name[32];
  char carrier[128];
};

struct SimOut {
  uint8_t status; /* 0 none, 2 no service, 5 connected */
  uint8_t bars;   /* 0..4 */
  uint8_t type;   /* iOS STStatusBarDataCellularEntry network type */
  char carrier[CARRIER_BYTES];
} __attribute__((packed));
_Static_assert(sizeof(struct SimOut) == 64, "IDCL slot size");
struct CellularRecord {
  uint32_t magic; /* 'IDCL' */
  struct SimOut sims[SIM_SLOTS];
} __attribute__((packed));
_Static_assert(sizeof(struct CellularRecord) == 132, "IDCL record size");

static uint32_t rd32le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void wr32le(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xff); p[1] = (uint8_t)((v >> 8) & 0xff);
  p[2] = (uint8_t)((v >> 16) & 0xff); p[3] = (uint8_t)((v >> 24) & 0xff);
}

static char *run_cmd(const char *cmd) {
  FILE *f = popen(cmd, "r");
  if (!f) return NULL;
  size_t cap = 32768, len = 0;
  char *buf = malloc(cap);
  if (!buf) { pclose(f); return NULL; }
  for (;;) {
    if (len + 4096 + 1 > cap) {
      cap *= 2;
      if (cap > 8u * 1024u * 1024u) break;
      char *next = realloc(buf, cap);
      if (!next) break;
      buf = next;
    }
    size_t n = fread(buf + len, 1, cap - len - 1, f);
    len += n;
    if (n == 0) break;
  }
  buf[len] = 0;
  pclose(f);
  return buf;
}

static int write_text(const char *path, const char *text) {
  char tmp[640];
  snprintf(tmp, sizeof tmp, "%s.tmp.%ld", path, (long)getpid());
  FILE *f = fopen(tmp, "w");
  if (!f) return -1;
  size_t len = strlen(text);
  size_t wr = fwrite(text, 1, len, f);
  int rc = fflush(f);
  fsync(fileno(f));
  fclose(f);
  if (wr != len || rc != 0 || rename(tmp, path) != 0) {
    unlink(tmp);
    return -1;
  }
  return 0;
}

static void mkdir_p(const char *path) {
  char buf[640];
  snprintf(buf, sizeof buf, "%s", path);
  for (char *p = buf + 1; *p; p++) {
    if (*p == '/') {
      *p = 0;
      mkdir(buf, 0755);
      *p = '/';
    }
  }
  mkdir(buf, 0755);
}

static void copy_file(const char *src, const char *dst) {
  FILE *in = fopen(src, "rb");
  if (!in) return;
  char tmp[640];
  snprintf(tmp, sizeof tmp, "%s.tmp.%ld", dst, (long)getpid());
  FILE *out = fopen(tmp, "wb");
  if (!out) { fclose(in); return; }
  char buf[16384];
  size_t n;
  while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
  fflush(out);
  fsync(fileno(out));
  fclose(out);
  fclose(in);
  rename(tmp, dst);
}

static void json_str(FILE *f, const char *s) {
  fputc('"', f);
  for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
    switch (*p) {
      case '"': fputs("\\\"", f); break;
      case '\\': fputs("\\\\", f); break;
      case '\n': fputs("\\n", f); break;
      case '\r': fputs("\\r", f); break;
      case '\t': fputs("\\t", f); break;
      default:
        if (*p < 0x20) fprintf(f, "\\u%04x", *p);
        else fputc(*p, f);
    }
  }
  fputc('"', f);
}

static int hexval(int c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static int parse_mac(const char *s, uint8_t out[6]) {
  int v[6];
  if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) return 0;
  for (int i = 0; i < 6; i++) {
    if (v[i] < 0 || v[i] > 255) return 0;
    out[i] = (uint8_t)v[i];
  }
  return 1;
}

static size_t unescape_iw_ssid(const char *src, uint8_t *dst, size_t cap) {
  size_t n = 0;
  while (*src && n < cap) {
    if (*src == '\\') {
      if (src[1] == 'x' && hexval(src[2]) >= 0 && hexval(src[3]) >= 0) {
        dst[n++] = (uint8_t)((hexval(src[2]) << 4) | hexval(src[3]));
        src += 4;
        continue;
      }
      if (src[1] == '\\') { dst[n++] = '\\'; src += 2; continue; }
    }
    dst[n++] = (uint8_t)*src++;
  }
  return n;
}

/* ---- Wi-Fi scan/link parsing (ported from Hyper-iOS hostlinks-net.c) ---- */

static int parse_scan_dump(const char *text, struct ScanResult *out, int max) {
  int count = 0, have = 0;
  struct ScanResult cur;
  memset(&cur, 0, sizeof cur);
  int rsn = 0, wpa = 0, sae = 0, psk = 0, eap = 0, privacy = 0;
  int in_rsn = 0, in_wpa = 0;
  char *copy = strdup(text ? text : "");
  if (!copy) return 0;
  char *save = NULL;
  for (char *line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
    if (!strncmp(line, "BSS ", 4)) {
      if (have && cur.ssid_len > 0 && cur.freq >= 2400 && cur.freq <= 7200 && count < max) {
        uint8_t sec = SEC_OPEN;
        if (sae) sec = SEC_WPA3_SAE;
        else if (eap) sec = SEC_EAP;
        else if (rsn || wpa || psk) sec = SEC_WPA2_PSK;
        else if (privacy) sec = SEC_WEP;
        cur.sec = sec;
        out[count++] = cur;
      }
      memset(&cur, 0, sizeof cur);
      have = 1;
      rsn = wpa = sae = psk = eap = privacy = 0;
      in_rsn = in_wpa = 0;
      parse_mac(line + 4, cur.bssid);
    } else if (have) {
      const char *trimmed = line;
      while (*trimmed == ' ' || *trimmed == '\t') trimmed++;
      if (in_rsn) {
        if (strstr(trimmed, "Authentication suites:") || strstr(trimmed, "Group cipher:") ||
            strstr(trimmed, "Pairwise ciphers:")) {
          if (strstr(trimmed, "SAE")) sae = 1;
          if (strstr(trimmed, "PSK")) psk = 1;
          if (strstr(trimmed, "EAP") || strstr(trimmed, "802.1X")) eap = 1;
        }
        if (strstr(trimmed, "WPA:") || strstr(trimmed, "WMM:")) in_rsn = 0;
      }
      if (in_wpa) {
        if (strstr(trimmed, "Authentication suites:") || strstr(trimmed, "Group cipher:") ||
            strstr(trimmed, "Pairwise ciphers:")) {
          if (strstr(trimmed, "PSK")) psk = 1;
          if (strstr(trimmed, "EAP") || strstr(trimmed, "802.1X")) eap = 1;
        }
        if (strstr(trimmed, "RSN:") || strstr(trimmed, "WMM:") || strstr(trimmed, "HT ")) in_wpa = 0;
      }
      if (!strncmp(trimmed, "freq:", 5)) cur.freq = (uint32_t)(atof(trimmed + 5) + 0.5);
      else if (!strncmp(trimmed, "signal:", 7)) cur.rssi = (int32_t)atof(trimmed + 7);
      else if (!strncmp(trimmed, "capability:", 11)) {
        if (strstr(trimmed, "Privacy")) privacy = 1;
        const char *hex = strchr(trimmed, '(');
        if (hex) cur.cap = (uint16_t)strtoul(hex + 1, NULL, 0);
      } else if (!strncmp(trimmed, "SSID:", 5)) {
        const char *s = trimmed + 5;
        if (*s == ' ') s++;
        cur.ssid_len = (uint8_t)unescape_iw_ssid(s, cur.ssid, sizeof cur.ssid);
      } else if (!strncmp(trimmed, "RSN:", 4)) {
        rsn = 1; in_rsn = 1; in_wpa = 0;
        if (strstr(trimmed, "SAE")) sae = 1;
        if (strstr(trimmed, "PSK")) psk = 1;
        if (strstr(trimmed, "EAP")) eap = 1;
      } else if (!strncmp(trimmed, "WPA:", 4)) {
        wpa = 1; in_wpa = 1; in_rsn = 0;
      } else if (trimmed[0] == '\0') {
        in_rsn = in_wpa = 0;
      }
    }
  }
  if (have && cur.ssid_len > 0 && cur.freq >= 2400 && cur.freq <= 7200 && count < max) {
    uint8_t sec = SEC_OPEN;
    if (sae) sec = SEC_WPA3_SAE;
    else if (eap) sec = SEC_EAP;
    else if (rsn || wpa || psk) sec = SEC_WPA2_PSK;
    else if (privacy) sec = SEC_WEP;
    cur.sec = sec;
    out[count++] = cur;
  }
  free(copy);
  for (int i = 1; i < count; i++) {
    struct ScanResult key = out[i];
    int j = i - 1;
    while (j >= 0 && out[j].rssi < key.rssi) { out[j + 1] = out[j]; j--; }
    out[j + 1] = key;
  }
  return count;
}

static void wifi_from_iw(struct WifiState *st, struct ScanResult *scans, int *scan_count) {
  int powered = 0;
  char path[64];
  snprintf(path, sizeof path, "/sys/class/net/wlan0");
  if (access(path, F_OK) == 0) {
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s >= 0) {
      struct ifreq ifr;
      memset(&ifr, 0, sizeof ifr);
      snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "wlan0");
      if (ioctl(s, SIOCGIFFLAGS, &ifr) == 0 && (ifr.ifr_flags & IFF_UP)) powered = 1;
      close(s);
    }
  }
  st->powered = powered;

  char *dump = run_cmd("/system/bin/iw dev wlan0 scan dump 2>/dev/null");
  if (dump) {
    *scan_count = parse_scan_dump(dump, scans, MAX_SCAN_RESULTS);
    free(dump);
  }
  char *link = run_cmd("/system/bin/iw dev wlan0 link 2>/dev/null");
  if (link) {
    if (strstr(link, "Connected to ")) {
      st->powered = 1;
      st->associated = 1;
      const char *p = strstr(link, "Connected to ") + strlen("Connected to ");
      parse_mac(p, st->bssid);
      const char *ss = strstr(link, "SSID:");
      if (ss) {
        ss += 5;
        if (*ss == ' ') ss++;
        const char *end = strchr(ss, '\n');
        size_t len = end ? (size_t)(end - ss) : strlen(ss);
        while (len && (ss[len - 1] == '\r' || ss[len - 1] == '\n')) len--;
        char tmp[128];
        if (len >= sizeof tmp) len = sizeof tmp - 1;
        memcpy(tmp, ss, len); tmp[len] = 0;
        st->ssid_len = (int)unescape_iw_ssid(tmp, st->ssid, sizeof st->ssid);
      }
      const char *f = strstr(link, "freq:");
      if (f) st->freq = (uint32_t)(atof(f + 5) + 0.5);
      const char *sig = strstr(link, "signal:");
      if (sig) st->rssi = (int32_t)atof(sig + 7);
      const char *tx = strstr(link, "tx bitrate:");
      if (tx) {
        double mb = atof(tx + strlen("tx bitrate:"));
        if (mb > 0) st->speed = (uint32_t)(mb + 0.5);
      }
    }
    free(link);
  }
  if (st->associated) {
    for (int i = 0; i < *scan_count; i++)
      if (!memcmp(scans[i].bssid, st->bssid, 6)) { st->sec = scans[i].sec; break; }
  }
}

/* ---- dumpsys connectivity blocks ---- */

static void parse_connectivity_blocks(const char *text, struct WifiConnectivity *wifi,
                                      struct IfacePlan *plans, int nplans) {
  if (!text) return;
  const char *p = text;
  while ((p = strstr(p, "NetworkAgentInfo{")) != NULL) {
    const char *end = strchr(p + 17, '\n');
    const char *next_line = p + 17;
    if (!end) end = text + strlen(text);
    char *block = malloc((size_t)(end - p) + 1);
    if (!block) return;
    memcpy(block, p, (size_t)(end - p));
    block[end - p] = 0;
    p = end;
    (void)next_line;

    char iface[IFNAMSIZ] = "";
    const char *it = strstr(block, "InterfaceName: ");
    if (it) {
      it += strlen("InterfaceName: ");
      size_t i = 0;
      while (it[i] && !isspace((unsigned char)it[i]) && i + 1 < sizeof iface) { iface[i] = it[i]; i++; }
      iface[i] = 0;
    }
    if (!iface[0]) { free(block); continue; }

    int is_wifi = strstr(block, "Transports: WIFI") != NULL ||
                  strstr(block, "ni{WIFI ") != NULL;
    int is_cell = strstr(block, "Transports: CELLULAR") != NULL ||
                  strstr(block, "ni{MOBILE") != NULL;
    int has_internet = strstr(block, "INTERNET") != NULL;
    int connected = strstr(block, " CONNECTED") != NULL || strstr(block, "CONNECTED ") != NULL;

    char dns[4][64];
    int ndns = 0;
    const char *da = strstr(block, "DnsAddresses: [");
    if (da) {
      da += strlen("DnsAddresses: [");
      const char *de = strchr(da, ']');
      if (!de) de = da + strlen(da);
      while (da < de && ndns < 4) {
        while (da < de && (isspace((unsigned char)*da) || *da == ',')) da++;
        if (da >= de) break;
        const char *tok = da;
        while (da < de && !isspace((unsigned char)*da) && *da != ',') da++;
        size_t len = (size_t)(da - tok);
        if (len > 1 && tok[0] == '/') { tok++; len--; }
        if (len > 0 && len < 64) {
          char tmp[64];
          memcpy(tmp, tok, len); tmp[len] = 0;
          int dup = 0;
          for (int i = 0; i < ndns; i++) if (!strcmp(dns[i], tmp)) dup = 1;
          if (!dup) snprintf(dns[ndns++], 64, "%s", tmp);
        }
      }
    }

    if (is_wifi && !(wifi->valid && wifi->iface[0]) && has_internet && connected) {
      wifi->valid = 1;
      snprintf(wifi->iface, sizeof wifi->iface, "%s", iface);
      wifi->dns_count = ndns;
      for (int i = 0; i < ndns; i++) snprintf(wifi->dns[i], 64, "%s", dns[i]);
      const char *ss = strstr(block, "SSID: \"");
      if (!ss) ss = strstr(block, "SSID: ");
      if (ss) {
        ss = strchr(ss, ':') + 1;
        while (*ss == ' ') ss++;
        if (*ss == '"') ss++;
        const char *e = ss;
        while (*e && *e != '"' && *e != ',' && *e != '\n' && e - ss < 63) e++;
        memcpy(wifi->ssid, ss, (size_t)(e - ss)); wifi->ssid[e - ss] = 0;
      }
      const char *bb = strstr(block, "BSSID: ");
      if (bb) {
        bb += 7;
        size_t i = 0;
        while (bb[i] && !isspace((unsigned char)bb[i]) && bb[i] != ',' && i + 1 < sizeof wifi->bssid) {
          wifi->bssid[i] = bb[i]; i++;
        }
        wifi->bssid[i] = 0;
      }
      const char *rs = strstr(block, "RSSI: ");
      if (rs) wifi->rssi = atoi(rs + 6);
      const char *fr = strstr(block, "Frequency: ");
      if (fr) wifi->freq = atoi(fr + 11);
      const char *ls = strstr(block, "Link speed: ");
      if (ls) wifi->speed = atoi(ls + 12);
      const char *st = strstr(block, "Security type: ");
      if (st) wifi->sec = SEC_WPA2_PSK;
      const char *ws = strstr(block, "Wi-Fi standard: ");
      if (ws) {
        ws += strlen("Wi-Fi standard: ");
        size_t i = 0;
        while (ws[i] && !isspace((unsigned char)ws[i]) && ws[i] != ',' && i + 1 < sizeof wifi->standard) {
          wifi->standard[i] = ws[i]; i++;
        }
        wifi->standard[i] = 0;
      }
      const char *sp = strstr(block, "Supplicant state: ");
      if (sp) {
        sp += strlen("Supplicant state: ");
        size_t i = 0;
        while (sp[i] && !isspace((unsigned char)sp[i]) && sp[i] != ',' && i + 1 < sizeof wifi->supplicant_state) {
          wifi->supplicant_state[i] = sp[i]; i++;
        }
        wifi->supplicant_state[i] = 0;
      }
    }

    if (is_cell && has_internet && connected && !wifi->cell_valid) {
      wifi->cell_valid = 1;
      snprintf(wifi->cell_iface, sizeof wifi->cell_iface, "%s", iface);
    }
    for (int i = 0; i < nplans; i++) {
      if (strcmp(plans[i].iface, iface) != 0) continue;
      for (int d = 0; d < ndns && plans[i].ndns < 4; d++) {
        int dup = 0;
        for (int k = 0; k < plans[i].ndns; k++) if (!strcmp(plans[i].dns[k], dns[d])) dup = 1;
        if (!dup) snprintf(plans[i].dns[plans[i].ndns++], 64, "%s", dns[d]);
      }
    }

    /* Fallback Wi-Fi identity from connectivity if iw is unavailable. */
    if (is_wifi && has_internet && connected && wifi->valid && !wifi->ssid[0]) {
      const char *ss = strstr(block, "SSID: ");
      (void)ss;
    }
    free(block);
  }
}

static int parse_ipv4_addrs(char addrs[][IFNAMSIZ], char cidrs[][64], int max) {
  int n = 0;
  char *out = run_cmd("/system/bin/ip -4 addr show 2>/dev/null");
  if (!out) return 0;
  char cur[IFNAMSIZ] = "";
  char *save = NULL;
  for (char *line = strtok_r(out, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
    if (isdigit((unsigned char)line[0])) {
      char *colon = strchr(line, ':');
      if (colon) {
        colon++;
        while (*colon == ' ') colon++;
        size_t i = 0;
        while (colon[i] && colon[i] != ':' && colon[i] != '@' && colon[i] != ' ' && i + 1 < sizeof cur) {
          cur[i] = colon[i]; i++;
        }
        cur[i] = 0;
      }
    } else {
      const char *in = line;
      while (*in == ' ' || *in == '\t') in++;
      if (!strncmp(in, "inet ", 5) && cur[0]) {
        const char *a = in + 5;
        char tmp[64];
        size_t i = 0;
        while (a[i] && !isspace((unsigned char)a[i]) && i + 1 < sizeof tmp) { tmp[i] = a[i]; i++; }
        tmp[i] = 0;
        if (tmp[0] && n < max) {
          snprintf(addrs[n], IFNAMSIZ, "%s", cur);
          snprintf(cidrs[n], 64, "%s", tmp);
          n++;
        }
      }
    }
  }
  free(out);
  return n;
}

static int transport_for(const char *iface, char *out, size_t cap) {
  if (!strncmp(iface, "wlan", 4) || !strncmp(iface, "p2p", 3)) { snprintf(out, cap, "wifi"); return 100; }
  if (!strncmp(iface, "eth", 3)) { snprintf(out, cap, "ethernet"); return 50; }
  if (!strncmp(iface, "rmnet", 5) || !strncmp(iface, "ccmni", 5) || !strncmp(iface, "pdp", 3)) {
    snprintf(out, cap, "cellular");
    return 200;
  }
  snprintf(out, cap, "other");
  return 300;
}

static int collect_routes(struct IfacePlan *plans, int max) {
  char addrs[64][IFNAMSIZ], cidrs[64][64];
  int naddr = parse_ipv4_addrs(addrs, cidrs, 64);
  int n = 0;
  char *out = run_cmd("/system/bin/ip -4 route show table all 2>/dev/null");
  if (!out) return 0;
  char *save = NULL;
  for (char *line = strtok_r(out, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
    if (strncmp(line, "default ", 8) != 0) continue;
    char gw[64] = "", dev[IFNAMSIZ] = "", table[64] = "";
    char *via = strstr(line, " via ");
    char *d = strstr(line, " dev ");
    if (!via || !d) continue;
    if (sscanf(via + 5, "%63s", gw) != 1) continue;
    if (sscanf(d + 5, "%15s", dev) != 1) continue;
    char *t = strstr(line, " table ");
    if (t) sscanf(t + 7, "%63s", table);
    if (!strcmp(dev, "lo") || !strncmp(dev, "dummy", 5)) continue;
    if (table[0] && !strcmp(table, "local")) continue;
    char addr[64] = "";
    for (int i = 0; i < naddr; i++) if (!strcmp(addrs[i], dev)) { snprintf(addr, sizeof addr, "%s", cidrs[i]); break; }
    if (!addr[0]) continue;
    int exists = 0;
    for (int i = 0; i < n; i++) if (!strcmp(plans[i].iface, dev)) { exists = 1; break; }
    if (exists) continue;
    if (n >= max) break;
    struct IfacePlan *pl = &plans[n++];
    memset(pl, 0, sizeof *pl);
    snprintf(pl->iface, sizeof pl->iface, "%s", dev);
    snprintf(pl->gw, sizeof pl->gw, "%s", gw);
    snprintf(pl->addr, sizeof pl->addr, "%s", addr);
    pl->metric = transport_for(dev, pl->transport, sizeof pl->transport);
  }
  free(out);
  return n;
}

/* ---- cellular parser (ported from Hyper-iOS hostlinks-cellular.c) ---- */

static void trim(char *s) {
  size_t n = strlen(s);
  while (n && (s[n - 1] == '\r' || s[n - 1] == '\n' || s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = 0;
  size_t i = 0;
  while (s[i] == ' ' || s[i] == '\t') i++;
  if (i) memmove(s, s + i, strlen(s + i) + 1);
}

static void split_csv(const char *src, char out[][128], int max) {
  int idx = 0;
  const char *p = src ? src : "";
  while (idx < max) {
    const char *comma = strchr(p, ',');
    size_t len = comma ? (size_t)(comma - p) : strlen(p);
    if (len >= 128) len = 127;
    memcpy(out[idx], p, len);
    out[idx][len] = 0;
    trim(out[idx]);
    idx++;
    if (!comma) break;
    p = comma + 1;
  }
  for (; idx < max; idx++) out[idx][0] = 0;
}

static int type_from_name(const char *name) {
  if (!name || !*name) return 0;
  if (strstr(name, "NR_NSA_MMWAVE") || strstr(name, "NR_NSA") || strstr(name, "NR_ADVANCED"))
    return strstr(name, "NR_ADVANCED") ? 11 : 10;
  if (strstr(name, "NR")) return 10;
  if (strstr(name, "LTE_CA")) return 9;
  if (strstr(name, "LTE_ADVANCED_PRO")) return 7;
  if (strstr(name, "LTE")) return 6;
  if (strstr(name, "IWLAN")) return 0;
  if (strstr(name, "HSPA") || strstr(name, "HSDPA") || strstr(name, "HSUPA") ||
      strstr(name, "UMTS") || strstr(name, "TD_SCDMA") || strstr(name, "EVDO") ||
      strstr(name, "EHRPD") || strstr(name, "IDEN")) return 4;
  if (strstr(name, "EDGE")) return 3;
  if (strstr(name, "GPRS") || strstr(name, "GSM")) return 2;
  if (strstr(name, "CDMA") || strstr(name, "1xRTT")) return 1;
  return 0;
}

static int parse_tech_name(const char *line, const char *key) {
  const char *p = strstr(line, key);
  if (!p) return 0;
  p = strchr(p, '(');
  if (!p) return 0;
  char name[64];
  size_t i = 0;
  p++;
  while (*p && *p != ')' && i + 1 < sizeof name) name[i++] = *p++;
  name[i] = 0;
  return type_from_name(name);
}

static const char *parse_tech_name_str(const char *line, const char *key, char *out, size_t cap) {
  out[0] = 0;
  const char *p = strstr(line, key);
  if (!p) return out;
  p = strchr(p, '(');
  if (!p) return out;
  p++;
  size_t i = 0;
  while (*p && *p != ')' && i + 1 < cap) out[i++] = *p++;
  out[i] = 0;
  return out;
}

static int parse_int_after(const char *line, const char *key, int *out) {
  const char *p = strstr(line, key);
  if (!p) return 0;
  p += strlen(key);
  while (*p == ' ') p++;
  char *end = NULL;
  long v = strtol(p, &end, 10);
  if (end == p) return 0;
  *out = (int)v;
  return 1;
}

static int sim_present(const char *state) {
  if (!state || !*state) return 1;
  if (!strcmp(state, "ABSENT") || !strcmp(state, "NOT_AVAILABLE") ||
      !strcmp(state, "PERM_DISABLED") || !strcmp(state, "CARD_IO_ERROR") ||
      !strcmp(state, "CARD_RESTRICTED")) return 0;
  return 1;
}

static void parse_cellular(const char *text, struct CellSlot slots[SIM_SLOTS],
                           struct CellularRecord *rec, int mobile_data, int data_slot) {
  memset(slots, 0, sizeof(struct CellSlot) * SIM_SLOTS);
  slots[0].voice_state = slots[1].voice_state = -1;
  int phone = 0;
  char *copy = strdup(text ? text : "");
  if (!copy) copy = strdup("");
  char *save = NULL;
  for (char *line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
    const char *pid = strstr(line, "Phone Id=");
    if (pid) {
      phone = atoi(pid + strlen("Phone Id="));
      if (phone < 0 || phone >= SIM_SLOTS) phone = 0;
      slots[phone].seen = 1;
      continue;
    }
    if (!slots[phone].seen) {
      if (strstr(line, "mServiceState={") || strstr(line, "mSignalStrength=")) slots[phone].seen = 1;
      else continue;
    }
    if (strstr(line, "mServiceState={")) {
      int v = 1, d = 1;
      if (parse_int_after(line, "mVoiceRegState=", &v)) slots[phone].voice_state = v;
      if (parse_int_after(line, "mDataRegState=", &d)) slots[phone].data_state = d;
      const char *op = strstr(line, "mOperatorAlphaLong=");
      if (op) {
        op += strlen("mOperatorAlphaLong=");
        const char *end = strstr(op, ", mOperatorAlphaShort");
        if (!end) end = strchr(op, '}');
        if (!end) end = line + strlen(line);
        size_t len = (size_t)(end - op);
        if (len >= sizeof slots[phone].carrier) len = sizeof slots[phone].carrier - 1;
        memcpy(slots[phone].carrier, op, len);
        slots[phone].carrier[len] = 0;
        trim(slots[phone].carrier);
      }
      char tech[32];
      parse_tech_name_str(line, "getRilDataRadioTechnology=", tech, sizeof tech);
      int t = type_from_name(tech);
      if (!t) {
        parse_tech_name_str(line, "getRilVoiceRadioTechnology=", tech, sizeof tech);
        t = type_from_name(tech);
      }
      if (tech[0]) snprintf(slots[phone].network_name, sizeof slots[phone].network_name, "%s", tech);
      if (!slots[phone].has_display) slots[phone].type = t;
    } else if (strstr(line, "mSignalStrength=")) {
      int best = 0;
      const char *p = line;
      while ((p = strstr(p, "level=")) != NULL) {
        p += strlen("level=");
        int v = atoi(p);
        if (v >= 0 && v <= 4 && v > best) best = v;
      }
      slots[phone].bars = best;
    } else if (strstr(line, "mTelephonyDisplayInfo=")) {
      const char *ov = strstr(line, "overrideNetwork=");
      const char *net = strstr(line, "network=");
      if (ov) {
        ov += strlen("overrideNetwork=");
        char name[64];
        size_t i = 0;
        while (*ov && *ov != ',' && *ov != '}' && !isspace((unsigned char)*ov) && i + 1 < sizeof name)
          name[i++] = *ov++;
        name[i] = 0;
        int t = (!strcmp(name, "NONE") || !*name) ? 0 : type_from_name(name);
        if (t) {
          slots[phone].type = t;
          slots[phone].has_display = 1;
          snprintf(slots[phone].network_name, sizeof slots[phone].network_name, "%s", name);
        } else if (net) {
          net += strlen("network=");
          i = 0;
          while (*net && *net != ',' && *net != '}' && !isspace((unsigned char)*net) && i + 1 < sizeof name)
            name[i++] = *net++;
          name[i] = 0;
          slots[phone].type = type_from_name(name);
          slots[phone].has_display = 1;
          snprintf(slots[phone].network_name, sizeof slots[phone].network_name, "%s", name);
        }
      } else if (net) {
        net += strlen("network=");
        char name[64];
        size_t i = 0;
        while (*net && *net != ',' && *net != '}' && !isspace((unsigned char)*net) && i + 1 < sizeof name)
          name[i++] = *net++;
        name[i] = 0;
        slots[phone].type = type_from_name(name);
        slots[phone].has_display = 1;
        snprintf(slots[phone].network_name, sizeof slots[phone].network_name, "%s", name);
      }
    }
  }
  free(copy);

  char states_buf[256] = "", carriers_buf[512] = "";
  char *sb = run_cmd("getprop gsm.sim.state 2>/dev/null");
  if (sb) { snprintf(states_buf, sizeof states_buf, "%s", sb); free(sb); trim(states_buf); }
  char *cb = run_cmd("getprop gsm.sim.operator.alpha 2>/dev/null");
  if (cb) { snprintf(carriers_buf, sizeof carriers_buf, "%s", cb); free(cb); trim(carriers_buf); }
  char states[SIM_SLOTS][128], carriers[SIM_SLOTS][128];
  split_csv(states_buf, states, SIM_SLOTS);
  split_csv(carriers_buf, carriers, SIM_SLOTS);

  memset(rec, 0, sizeof *rec);
  rec->magic = 0x4c434449u; /* IDCL */
  for (int i = 0; i < SIM_SLOTS; i++) {
    int present = sim_present(states[i]);
    int status = 0;
    if (slots[i].seen && present && slots[i].voice_state != 3) {
      int in_service = slots[i].voice_state == 0;
      status = (in_service || slots[i].type != 0) ? 5 : 2;
    }
    rec->sims[i].status = (uint8_t)status;
    rec->sims[i].bars = (uint8_t)(status ? slots[i].bars : 0);
    rec->sims[i].type = (uint8_t)((status && mobile_data && i == data_slot) ? slots[i].type : 0);
    const char *carrier = slots[i].carrier[0] ? slots[i].carrier : carriers[i];
    size_t n = strlen(carrier);
    if (n > CARRIER_BYTES - 1) {
      n = CARRIER_BYTES - 1;
      while (n > 0 && ((unsigned char)carrier[n] & 0xc0) == 0x80) n--;
    }
    memcpy(rec->sims[i].carrier, carrier, n);
    rec->sims[i].carrier[n] = 0;
  }
}

static void write_wifi_json(const char *path, const struct WifiState *st,
                            const struct WifiConnectivity *wc,
                            const struct ScanResult *scans, int scan_count) {
  FILE *f = fopen(path, "w");
  if (!f) return;
  fprintf(f, "{\n  \"powered\": %s,\n  \"associated\": %s,\n", st->powered ? "true" : "false", st->associated ? "true" : "false");
  fprintf(f, "  \"interface\": ");
  json_str(f, st->associated ? "wlan0" : (wc->iface[0] ? wc->iface : "wlan0"));
  fprintf(f, ",\n  \"ssid\": ");
  if (st->associated && st->ssid_len > 0) {
    char ssid[33]; int n = st->ssid_len > 32 ? 32 : st->ssid_len;
    memcpy(ssid, st->ssid, (size_t)n); ssid[n] = 0; json_str(f, ssid);
  } else json_str(f, wc->ssid);
  char mac[20] = "";
  if (st->associated) snprintf(mac, sizeof mac, "%02x:%02x:%02x:%02x:%02x:%02x",
      st->bssid[0], st->bssid[1], st->bssid[2], st->bssid[3], st->bssid[4], st->bssid[5]);
  fprintf(f, ",\n  \"bssid\": "); json_str(f, mac[0] ? mac : wc->bssid);
  fprintf(f, ",\n  \"rssi\": %d,\n  \"frequency\": %u,\n  \"link_speed\": %u,\n  \"security\": %u,\n",
          st->associated ? st->rssi : wc->rssi,
          st->associated ? st->freq : (unsigned)wc->freq,
          st->associated ? st->speed : (unsigned)wc->speed,
          (unsigned)(st->associated ? st->sec : wc->sec));
  fprintf(f, "  \"standard\": "); json_str(f, st->standard[0] ? st->standard : wc->standard);
  fprintf(f, ",\n  \"supplicant_state\": "); json_str(f, st->supplicant_state[0] ? st->supplicant_state : wc->supplicant_state);
  fprintf(f, ",\n  \"scans\": [\n");
  for (int i = 0; i < scan_count; i++) {
    const struct ScanResult *s = &scans[i];
    char ssid[33]; int n = s->ssid_len > 32 ? 32 : s->ssid_len;
    memcpy(ssid, s->ssid, (size_t)n); ssid[n] = 0;
    char bmac[20];
    snprintf(bmac, sizeof bmac, "%02x:%02x:%02x:%02x:%02x:%02x",
             s->bssid[0], s->bssid[1], s->bssid[2], s->bssid[3], s->bssid[4], s->bssid[5]);
    fprintf(f, "    {\"ssid\": "); json_str(f, ssid);
    fprintf(f, ", \"bssid\": "); json_str(f, bmac);
    fprintf(f, ", \"rssi\": %d, \"frequency\": %u, \"security\": %u, \"capabilities\": %u}%s\n",
            s->rssi, s->freq, s->sec, s->cap, i + 1 < scan_count ? "," : "");
  }
  fprintf(f, "  ]\n}\n");
  fflush(f); fsync(fileno(f)); fclose(f);
}

static void write_cellular_json(const char *path, const struct CellSlot slots[SIM_SLOTS],
                                const struct CellularRecord *rec, int data_slot, int mobile_data,
                                const char *cell_iface) {
  FILE *f = fopen(path, "w");
  if (!f) return;
  fprintf(f, "{\n  \"data_slot\": %d,\n  \"mobile_data\": %s,\n  \"interface\": ", data_slot,
          mobile_data ? "true" : "false");
  json_str(f, cell_iface ? cell_iface : "");
  fprintf(f, ",\n  \"sims\": [\n");
  for (int i = 0; i < SIM_SLOTS; i++) {
    fprintf(f, "    {\"slot\": %d, \"status\": %u, \"bars\": %u, \"type\": %u, ", i,
            rec->sims[i].status, rec->sims[i].bars, rec->sims[i].type);
    fprintf(f, "\"network\": "); json_str(f, slots[i].network_name);
    fprintf(f, ", \"carrier\": "); json_str(f, rec->sims[i].carrier);
    fprintf(f, ", \"present\": %s}%s\n",
            rec->sims[i].status ? "true" : "false", i + 1 < SIM_SLOTS ? "," : "");
  }
  fprintf(f, "  ]\n}\n");
  fflush(f); fsync(fileno(f)); fclose(f);
}

static void write_state_json(const char *path, const struct IfacePlan *plans, int nplans,
                             const char *primary, const char dns[][64], int ndns,
                             const struct WifiState *wifi, const struct WifiConnectivity *wc,
                             const struct ScanResult *scans, int scan_count,
                             const struct CellSlot slots[SIM_SLOTS],
                             const struct CellularRecord *rec, int data_slot, int mobile_data) {
  FILE *f = fopen(path, "w");
  if (!f) return;
  time_t now = time(NULL);
  char tbuf[64];
  strftime(tbuf, sizeof tbuf, "%Y-%m-%dT%H:%M:%S%z", localtime(&now));
  fprintf(f, "{\n  \"generated\": "); json_str(f, tbuf);
  fprintf(f, ",\n  \"source\": \"android-host\",\n  \"primary_interface\": "); json_str(f, primary);
  fprintf(f, ",\n  \"dns\": [");
  for (int i = 0; i < ndns; i++) { if (i) fputs(", ", f); json_str(f, dns[i]); }
  fprintf(f, "],\n  \"interfaces\": [\n");
  for (int i = 0; i < nplans; i++) {
    fprintf(f, "    {\"name\": "); json_str(f, plans[i].iface);
    fprintf(f, ", \"transport\": "); json_str(f, plans[i].transport);
    fprintf(f, ", \"address\": "); json_str(f, plans[i].addr);
    fprintf(f, ", \"gateway\": "); json_str(f, plans[i].gw);
    fprintf(f, ", \"metric\": %d, \"table\": %d, \"dns\": [", plans[i].metric, ROUTE_TABLE);
    for (int d = 0; d < plans[i].ndns; d++) { if (d) fputs(", ", f); json_str(f, plans[i].dns[d]); }
    fprintf(f, "]}%s\n", i + 1 < nplans ? "," : "");
  }
  fprintf(f, "  ],\n  \"wifi\": ");
  /* Reuse wifi writer shape by opening a temp JSON? Write inline summary instead. */
  int wassoc = wifi->associated || wc->valid;
  char ssid[64] = "";
  if (wifi->associated) {
    int n = wifi->ssid_len > 32 ? 32 : wifi->ssid_len;
    memcpy(ssid, wifi->ssid, (size_t)n); ssid[n] = 0;
  } else snprintf(ssid, sizeof ssid, "%s", wc->ssid);
  fprintf(f, "{\"powered\": %s, \"associated\": %s, \"ssid\": ", wifi->powered || wassoc ? "true" : "false",
          wassoc ? "true" : "false");
  json_str(f, ssid);
  char smac[20] = "";
  if (wifi->associated)
    snprintf(smac, sizeof smac, "%02x:%02x:%02x:%02x:%02x:%02x",
             wifi->bssid[0], wifi->bssid[1], wifi->bssid[2], wifi->bssid[3], wifi->bssid[4], wifi->bssid[5]);
  fprintf(f, ", \"bssid\": "); json_str(f, smac[0] ? smac : wc->bssid);
  fprintf(f, ", \"rssi\": %d, \"frequency\": %u, \"link_speed\": %u, \"security\": %u, \"standard\": ",
          wifi->associated ? wifi->rssi : wc->rssi,
          wifi->associated ? wifi->freq : (unsigned)wc->freq,
          wifi->associated ? wifi->speed : (unsigned)wc->speed,
          (unsigned)(wifi->associated ? wifi->sec : wc->sec));
  json_str(f, wifi->standard[0] ? wifi->standard : wc->standard);
  fprintf(f, ", \"scan_count\": %d},\n", scan_count);
  fprintf(f, "  \"cellular\": {\"data_slot\": %d, \"mobile_data\": %s, \"sims\": [", data_slot, mobile_data ? "true" : "false");
  for (int i = 0; i < SIM_SLOTS; i++) {
    if (i) fputs(", ", f);
    fprintf(f, "{\"slot\": %d, \"status\": %u, \"bars\": %u, \"type\": %u, \"network\": ", i,
            rec->sims[i].status, rec->sims[i].bars, rec->sims[i].type);
    json_str(f, slots[i].network_name);
    fprintf(f, ", \"carrier\": "); json_str(f, rec->sims[i].carrier);
    fputc('}', f);
  }
  fprintf(f, "]}\n}\n");
  fflush(f); fsync(fileno(f)); fclose(f);
}

static int prepare(const char *stage, const char *rootfs) {
  (void)rootfs;
  char netdir[600], path[700];
  snprintf(netdir, sizeof netdir, "%s/network", stage);
  mkdir_p(netdir);

  struct IfacePlan plans[16];
  int nplans = collect_routes(plans, 16);

  char *conn = run_cmd("/system/bin/dumpsys connectivity 2>/dev/null");
  if (conn) write_text((snprintf(path, sizeof path, "%s/connectivity.txt", netdir), path), conn);
  struct WifiConnectivity wc;
  memset(&wc, 0, sizeof wc);
  parse_connectivity_blocks(conn, &wc, plans, nplans);

  /* Keep Wi-Fi and cellular defaults only (avoid IMS/extra PDNs when known). */
  char primary[IFNAMSIZ] = "";
  if (wc.valid) snprintf(primary, sizeof primary, "%s", wc.iface);
  char cell_iface[IFNAMSIZ] = "";
  int mobile_data = 0;
  if (wc.cell_valid) snprintf(cell_iface, sizeof cell_iface, "%s", wc.cell_iface);
  for (int i = 0; i < nplans; i++) {
    if (!strcmp(plans[i].transport, "wifi") && !primary[0]) snprintf(primary, sizeof primary, "%s", plans[i].iface);
    if (!strcmp(plans[i].transport, "cellular") && !cell_iface[0]) snprintf(cell_iface, sizeof cell_iface, "%s", plans[i].iface);
  }
  if (!primary[0] && nplans > 0) snprintf(primary, sizeof primary, "%s", plans[0].iface);
  /* Drop routes for non-selected cellular PDNs (e.g. rmnet_data0 IMS). */
  struct IfacePlan selected[16];
  int nsel = 0;
  for (int i = 0; i < nplans; i++) {
    if (!strcmp(plans[i].transport, "cellular") && cell_iface[0] && strcmp(plans[i].iface, cell_iface) != 0) continue;
    selected[nsel++] = plans[i];
  }
  for (int i = 0; i < nsel; i++) {
    for (int j = i + 1; j < nsel; j++) {
      if (selected[j].metric < selected[i].metric) {
        struct IfacePlan tmp = selected[i]; selected[i] = selected[j]; selected[j] = tmp;
      }
    }
  }
  memcpy(plans, selected, sizeof(struct IfacePlan) * (size_t)nsel);
  nplans = nsel;
  primary[0] = 0;
  for (int i = 0; i < nplans; i++) {
    if ((!strcmp(plans[i].transport, "wifi") || !strcmp(plans[i].transport, "ethernet")) && !primary[0])
      snprintf(primary, sizeof primary, "%s", plans[i].iface);
    if (!strcmp(plans[i].transport, "cellular")) {
      mobile_data = 1;
      if (!cell_iface[0]) snprintf(cell_iface, sizeof cell_iface, "%s", plans[i].iface);
    }
  }
  if (!primary[0] && nplans > 0) snprintf(primary, sizeof primary, "%s", plans[0].iface);

  char dnslist[8][64];
  int ndns = 0;
  for (int i = 0; i < nplans; i++) {
    for (int d = 0; d < plans[i].ndns; d++) {
      int dup = 0;
      for (int k = 0; k < ndns; k++) if (!strcmp(dnslist[k], plans[i].dns[d])) dup = 1;
      if (!dup && ndns < 6) snprintf(dnslist[ndns++], 64, "%s", plans[i].dns[d]);
    }
  }
  if (ndns == 0) {
    snprintf(dnslist[ndns++], 64, "1.1.1.1");
    snprintf(dnslist[ndns++], 64, "8.8.8.8");
  }

  char plantext[4096] = "";
  size_t pused = 0;
  for (int i = 0; i < nplans; i++) {
    int n = snprintf(plantext + pused, sizeof plantext - pused, "%s|%s|%d|%s|%s\n",
                     plans[i].iface, plans[i].gw, plans[i].metric, plans[i].transport, plans[i].addr);
    if (n > 0 && pused + (size_t)n < sizeof plantext) pused += (size_t)n;
  }
  write_text((snprintf(path, sizeof path, "%s/plan", netdir), path), plantext);
  char dnstext[1024] = "";
  size_t dused = 0;
  for (int i = 0; i < ndns; i++) {
    int n = snprintf(dnstext + dused, sizeof dnstext - dused, "nameserver %s\n", dnslist[i]);
    if (n > 0 && dused + (size_t)n < sizeof dnstext) dused += (size_t)n;
  }
  write_text((snprintf(path, sizeof path, "%s/dns", netdir), path), dnstext);

  struct WifiState wifi;
  memset(&wifi, 0, sizeof wifi);
  struct ScanResult scans[MAX_SCAN_RESULTS];
  int scan_count = 0;
  if (access("/system/bin/iw", X_OK) == 0) wifi_from_iw(&wifi, scans, &scan_count);
  if (wc.valid) {
    if (!wifi.ssid_len && wc.ssid[0]) {
      wifi.ssid_len = (int)unescape_iw_ssid(wc.ssid, wifi.ssid, sizeof wifi.ssid);
      wifi.associated = 1;
    }
    if (!wifi.rssi) wifi.rssi = wc.rssi;
    if (!wifi.freq) wifi.freq = (uint32_t)wc.freq;
    if (!wifi.speed) wifi.speed = (uint32_t)wc.speed;
    if (!wifi.sec) wifi.sec = (uint8_t)wc.sec;
    snprintf(wifi.standard, sizeof wifi.standard, "%s", wc.standard);
    snprintf(wifi.supplicant_state, sizeof wifi.supplicant_state, "%s", wc.supplicant_state);
  }
  write_wifi_json((snprintf(path, sizeof path, "%s/wifi.json", netdir), path), &wifi, &wc, scans, scan_count);

  /* Cellular snapshot from pre-stop telephony.registry. */
  char *tele = run_cmd("/system/bin/dumpsys telephony.registry 2>/dev/null");
  if (tele) write_text((snprintf(path, sizeof path, "%s/telephony.txt", netdir), path), tele);
  struct CellSlot slots[SIM_SLOTS];
  struct CellularRecord rec;
  char *ds = run_cmd("settings get global multi_sim_data_call 2>/dev/null");
  int data_value = ds ? atoi(ds) : 1;
  free(ds);
  int data_slot = (data_value >= 1 && data_value <= SIM_SLOTS) ? data_value - 1 : 0;
  parse_cellular(tele ? tele : "", slots, &rec, mobile_data, data_slot);
  free(tele);
  snprintf(path, sizeof path, "%s/cellular.bin", netdir);
  {
    FILE *f = fopen(path, "wb");
    if (f) { fwrite(&rec, 1, sizeof rec, f); fflush(f); fsync(fileno(f)); fclose(f); }
  }
  write_cellular_json((snprintf(path, sizeof path, "%s/cellular.json", netdir), path),
                      slots, &rec, data_slot, mobile_data, cell_iface);
  write_state_json((snprintf(path, sizeof path, "%s/state.json", netdir), path),
                   plans, nplans, primary, (const char (*)[64])dnslist, ndns,
                   &wifi, &wc, scans, scan_count, slots, &rec, data_slot, mobile_data);

  char status[4096];
  int off = snprintf(status, sizeof status,
      "HyperLinux network prepare\nprimary=%s routes=%d dns=%d wifi=%s assoc=%d ssid=%.*s cellular_data=%d cell_iface=%s\n",
      primary[0] ? primary : "none", nplans, ndns, wifi.powered ? "up" : "down", wifi.associated,
      wifi.ssid_len > 0 ? wifi.ssid_len : 0, (const char *)wifi.ssid, mobile_data, cell_iface[0] ? cell_iface : "none");
  for (int i = 0; i < nplans && off < (int)sizeof status - 160; i++)
    off += snprintf(status + off, sizeof status - (size_t)off, "route %s via %s metric %d (%s) %s\n",
                    plans[i].iface, plans[i].gw, plans[i].metric, plans[i].transport, plans[i].addr);
  for (int i = 0; i < ndns && off < (int)sizeof status - 64; i++)
    off += snprintf(status + off, sizeof status - (size_t)off, "dns %s\n", dnslist[i]);
  for (int i = 0; i < SIM_SLOTS && off < (int)sizeof status - 200; i++)
    off += snprintf(status + off, sizeof status - (size_t)off,
                    "sim%d status=%u bars=%u type=%u network=%s carrier=%s\n",
                    i, rec.sims[i].status, rec.sims[i].bars, rec.sims[i].type, slots[i].network_name, rec.sims[i].carrier);
  write_text((snprintf(path, sizeof path, "%s/status.txt", netdir), path), status);
  fputs(status, stderr);
  free(conn);
  return 0;
}

static int valid_token(const char *s, const char *extra) {
  if (!s || !*s) return 0;
  for (; *s; s++) {
    if (isalnum((unsigned char)*s) || strchr("._-:/", *s) || (extra && strchr(extra, *s))) continue;
    return 0;
  }
  return 1;
}

static uint32_t ipv4_host(const char *s) {
  struct in_addr a;
  return inet_pton(AF_INET, s, &a) == 1 ? ntohl(a.s_addr) : 0;
}

static int add_connected_route(const char *iface, const char *cidr, char *log, size_t logcap, size_t *lused) {
  char ip[64] = "", pfx[16] = "24";
  const char *slash = strchr(cidr, '/');
  if (slash) {
    size_t n = (size_t)(slash - cidr);
    if (n >= sizeof ip) n = sizeof ip - 1;
    memcpy(ip, cidr, n); ip[n] = 0;
    snprintf(pfx, sizeof pfx, "%s", slash + 1);
  } else {
    snprintf(ip, sizeof ip, "%s", cidr);
  }
  int prefix = atoi(pfx);
  if (prefix < 0 || prefix > 32) prefix = 24;
  uint32_t host = ipv4_host(ip);
  if (!host || !valid_token(iface, NULL)) return -1;
  uint32_t mask = prefix == 0 ? 0 : (0xffffffffu << (32 - prefix));
  uint32_t net = host & mask;
  char netstr[32];
  snprintf(netstr, sizeof netstr, "%u.%u.%u.%u/%d",
           (net >> 24) & 0xff, (net >> 16) & 0xff, (net >> 8) & 0xff, net & 0xff, prefix);
  char cmd[512];
  snprintf(cmd, sizeof cmd,
           "/system/bin/ip route replace %s dev %s table %d proto static scope link 2>&1",
           netstr, iface, ROUTE_TABLE);
  int rc = system(cmd);
  int n = snprintf(log + *lused, logcap - *lused, "apply link route %s dev %s rc=%d\n", netstr, iface, rc);
  if (n > 0 && *lused + (size_t)n < logcap) *lused += (size_t)n;
  return rc;
}

static int apply(const char *stage, const char *rootfs) {
  char netdir[600], path[700];
  snprintf(netdir, sizeof netdir, "%s/network", stage);
  snprintf(path, sizeof path, "%s/plan", netdir);

  /* The pre-stop plan names the preferred interfaces; gateways/addresses may
   * change in the 1-2s while HyperOS stops, so resolve live routes now and
   * use the plan only as a preference. */
  char pref_wifi[IFNAMSIZ] = "", pref_cell[IFNAMSIZ] = "";
  int metric_wifi = 100, metric_cell = 200;
  struct IfacePlan planned[8];
  int nplanned = 0;
  FILE *pf = fopen(path, "r");
  if (pf) {
    char line[512];
    while (fgets(line, sizeof line, pf)) {
      char *nl = strchr(line, '\n'); if (nl) *nl = 0;
      char *save = NULL;
      char *iface = strtok_r(line, "|", &save);
      char *gw = strtok_r(NULL, "|", &save);
      char *metric = strtok_r(NULL, "|", &save);
      char *transport = strtok_r(NULL, "|", &save);
      char *addr = strtok_r(NULL, "|", &save);
      if (!iface || !gw || !metric || !transport || nplanned >= 8) continue;
      struct IfacePlan *pl = &planned[nplanned++];
      memset(pl, 0, sizeof *pl);
      snprintf(pl->iface, sizeof pl->iface, "%s", iface);
      snprintf(pl->gw, sizeof pl->gw, "%s", gw);
      snprintf(pl->addr, sizeof pl->addr, "%s", addr ? addr : "");
      snprintf(pl->transport, sizeof pl->transport, "%s", transport);
      pl->metric = atoi(metric);
      if (!strcmp(transport, "wifi") && !pref_wifi[0]) {
        snprintf(pref_wifi, sizeof pref_wifi, "%s", iface);
        metric_wifi = pl->metric;
      } else if (!strcmp(transport, "cellular") && !pref_cell[0]) {
        snprintf(pref_cell, sizeof pref_cell, "%s", iface);
        metric_cell = pl->metric;
      }
    }
    fclose(pf);
  }

  struct IfacePlan live[16];
  int nlive = collect_routes(live, 16);
  struct IfacePlan chosen[4];
  int nchosen = 0;
  int have_wifi = 0, have_cell = 0;
  for (int pass = 0; pass < 2; pass++) {
    for (int i = 0; i < nlive; i++) {
      struct IfacePlan *r = &live[i];
      int is_wifi = !strcmp(r->transport, "wifi") || !strcmp(r->transport, "ethernet");
      int is_cell = !strcmp(r->transport, "cellular");
      if (!is_wifi && !is_cell) continue;
      if (pass == 0) {
        if (is_wifi && (!pref_wifi[0] || strcmp(r->iface, pref_wifi) != 0)) continue;
        if (is_cell && (!pref_cell[0] || strcmp(r->iface, pref_cell) != 0)) continue;
      } else {
        if (is_wifi && have_wifi) continue;
        if (is_cell && (have_cell || !strcmp(r->iface, "rmnet_data0"))) continue;
      }
      if (is_wifi && have_wifi) continue;
      if (is_cell && have_cell) continue;
      if (nchosen >= 3) break;
      chosen[nchosen++] = *r;
      if (is_wifi) { have_wifi = 1; r->metric = metric_wifi > 0 ? metric_wifi : 100; }
      else { have_cell = 1; r->metric = metric_cell > 0 ? metric_cell : 200; }
    }
  }

  /* If Android tore down the data/wifi interfaces after system_server died,
   * try to restore the captured interface addresses and gateways (volatile
   * kernel state; HyperOS netd reconfigures them again on return). */
  int nfallback = 0;
  if (nchosen == 0) {
    for (int i = 0; i < nplanned; i++) {
      struct IfacePlan *pl = &planned[i];
      if (!valid_token(pl->iface, NULL) || !valid_token(pl->gw, NULL) || !pl->addr[0]) continue;
      char syspath[128];
      snprintf(syspath, sizeof syspath, "/sys/class/net/%s", pl->iface);
      if (access(syspath, F_OK) != 0) continue;
      char cmd[512];
      snprintf(cmd, sizeof cmd, "/system/bin/ip link set %s up 2>/dev/null", pl->iface);
      int up_rc = system(cmd);
      snprintf(cmd, sizeof cmd, "/system/bin/ip addr replace %s dev %s 2>/dev/null", pl->addr, pl->iface);
      int addr_rc = system(cmd);
      fprintf(stderr, "apply fallback %s addr=%s link_up_rc=%d addr_rc=%d\n",
              pl->iface, pl->addr, up_rc, addr_rc);
      if (addr_rc != 0) {
        snprintf(cmd, sizeof cmd, "/system/bin/ip addr add %s dev %s 2>/dev/null", pl->addr, pl->iface);
        addr_rc = system(cmd);
      }
      if (addr_rc != 0) continue;
      chosen[nchosen++] = *pl;
      nfallback++;
      if (nchosen >= 3) break;
    }
  }

  char log[4096] = "";
  size_t lused = 0;
  system("/system/bin/ip rule del pref 520 uidrange 0-0 table 51820 2>/dev/null");
  system("/system/bin/ip rule del pref 520 table 51820 2>/dev/null");
  system("/system/bin/ip route flush table 51820 2>/dev/null");
  int routes = 0;
  for (int i = 0; i < nchosen; i++) {
    struct IfacePlan *r = &chosen[i];
    if (!valid_token(r->iface, NULL) || !valid_token(r->gw, NULL)) continue;
    char syspath[128];
    snprintf(syspath, sizeof syspath, "/sys/class/net/%s", r->iface);
    if (access(syspath, F_OK) != 0) continue;
    add_connected_route(r->iface, r->addr, log, sizeof log, &lused);
    char cmd[512];
    snprintf(cmd, sizeof cmd,
             "/system/bin/ip route replace default via %s dev %s table %d metric %d 2>&1",
             r->gw, r->iface, ROUTE_TABLE, r->metric);
    int rc = system(cmd);
    int n = snprintf(log + lused, sizeof log - lused,
                     "apply route %s via %s metric %d (%s) %s rc=%d\n",
                     r->iface, r->gw, r->metric, r->transport, r->addr, rc);
    if (n > 0 && lused + (size_t)n < sizeof log) lused += (size_t)n;
    if (rc == 0) routes++;
  }

  if (routes > 0) {
    char cmd[256];
    int rc;
    snprintf(cmd, sizeof cmd, "/system/bin/ip rule add pref %d uidrange 0-0 table %d 2>/dev/null",
             ROUTE_PREF, ROUTE_TABLE);
    rc = system(cmd);
    if (rc != 0) {
      snprintf(cmd, sizeof cmd, "/system/bin/ip rule add pref %d table %d 2>/dev/null",
               ROUTE_PREF, ROUTE_TABLE);
      rc = system(cmd);
    }
    int n = snprintf(log + lused, sizeof log - lused,
                     "apply rule pref %d -> table %d rc=%d\n", ROUTE_PREF, ROUTE_TABLE, rc);
    if (n > 0 && lused + (size_t)n < sizeof log) lused += (size_t)n;
  } else {
    int n = snprintf(log + lused, sizeof log - lused,
                     "apply: no live default route matched plan; Linux route table left empty\n");
    if (n > 0 && lused + (size_t)n < sizeof log) lused += (size_t)n;
  }

  /* resolv.conf */
  char dns[2048] = "# HyperLinux: DNS captured from Android connectivity before takeover\n";
  snprintf(path, sizeof path, "%s/dns", netdir);
  FILE *df = fopen(path, "r");
  if (df) {
    char line[256];
    while (fgets(line, sizeof line, df)) {
      size_t l = strlen(dns);
      if (strncmp(line, "nameserver ", 11) == 0 && l + strlen(line) + 1 < sizeof dns)
        snprintf(dns + l, sizeof dns - l, "%s", line);
    }
    fclose(df);
  }
  if (!strstr(dns, "nameserver ")) strncat(dns, "nameserver 1.1.1.1\nnameserver 8.8.8.8\n", sizeof dns - strlen(dns) - 1);
  snprintf(path, sizeof path, "%s/etc/resolv.conf", rootfs);
  write_text(path, dns);

  /* publish state for Linux apps */
  char runnet[600];
  snprintf(runnet, sizeof runnet, "%s/run/hyperlinux/network", rootfs);
  mkdir_p(runnet);
  char etcnet[600];
  snprintf(etcnet, sizeof etcnet, "%s/etc/hyperlinux", rootfs);
  mkdir_p(etcnet);
  const char *files[] = {"state.json", "wifi.json", "cellular.json", "cellular.bin", "status.txt", "plan", "dns"};
  for (int i = 0; i < ARRAY_LEN(files); i++) {
    char src[700], dst[700], dst2[700];
    snprintf(src, sizeof src, "%s/%s", netdir, files[i]);
    snprintf(dst, sizeof dst, "%s/%s", runnet, files[i]);
    snprintf(dst2, sizeof dst2, "%s/%s", etcnet, files[i]);
    copy_file(src, dst);
    chmod(dst, 0644);
    copy_file(src, dst2);
    chmod(dst2, 0644);
  }
  sync();
  fprintf(stderr, "%s", log);
  fprintf(stderr, "apply: %d default route(s) in table %d, rule pref %d, fallback_ifaces=%d, resolv.conf updated\n",
          routes, ROUTE_TABLE, ROUTE_PREF, nfallback);
  return 0;
}

static int cleanup(const char *stage, const char *rootfs) {
  (void)stage; (void)rootfs;
  char cmd[256];
  snprintf(cmd, sizeof cmd, "/system/bin/ip rule del pref %d uidrange 0-0 table %d 2>/dev/null",
           ROUTE_PREF, ROUTE_TABLE);
  system(cmd);
  snprintf(cmd, sizeof cmd, "/system/bin/ip rule del pref %d table %d 2>/dev/null", ROUTE_PREF, ROUTE_TABLE);
  system(cmd);
  snprintf(cmd, sizeof cmd, "/system/bin/ip route flush table %d 2>/dev/null", ROUTE_TABLE);
  int r2 = system(cmd);
  fprintf(stderr, "cleanup: removed rule pref %d and flushed table %d (rc=%d)\n",
          ROUTE_PREF, ROUTE_TABLE, r2);
  return 0;
}

int main(int argc, char **argv) {
  if (argc < 4) {
    fprintf(stderr,
            "usage: %s --prepare STAGE ROOTFS\n"
            "       %s --apply STAGE ROOTFS\n"
            "       %s --cleanup STAGE ROOTFS\n",
            argv[0], argv[0], argv[0]);
    return 2;
  }
  if (!strcmp(argv[1], "--prepare")) return prepare(argv[2], argv[3]);
  if (!strcmp(argv[1], "--apply")) return apply(argv[2], argv[3]);
  if (!strcmp(argv[1], "--cleanup")) return cleanup(argv[2], argv[3]);
  fprintf(stderr, "unknown command %s\n", argv[1]);
  return 2;
}
