#!/system/bin/sh
# HyperLinux control script (runs as root from the HyperLinux app or a root shell).
# All operations are confined to /data/local/tmp/hyperlinux and volatile runtime state.
set -u

STAGE="${HYPERLINUX_STAGE:-/data/local/tmp/hyperlinux}"
ROOTFS="$STAGE/rootfs"
LOG_DIR="$STAGE/logs"
COOLDOWN_FILE="$STAGE/markers/last-return"
MIN_COOLDOWN="${HYPERLINUX_COOLDOWN:-180}"
CMD="${1:-check}"
[ $# -gt 0 ] && shift

say() { printf '%s\n' "$*"; }
die() { printf 'hyperlinux: %s\n' "$*" >&2; exit 1; }

need_root() {
  [ "$(id -u)" = "0" ] || die "must run as root (temporary root)"
}

check_cooldown() {
  now=$(date +%s 2>/dev/null || echo 0)
  last=$(cat "$COOLDOWN_FILE" 2>/dev/null || echo 0)
  case "$last" in ''|*[!0-9]*) last=0 ;; esac
  elapsed=$((now - last))
  if [ "$last" -gt 0 ] && [ "$elapsed" -lt "$MIN_COOLDOWN" ] && [ "${HYPERLINUX_ALLOW_RAPID_SWITCH:-0}" != "1" ]; then
    say "cooldown=wait remaining=$((MIN_COOLDOWN - elapsed))s"
    return 1
  fi
  say "cooldown=ok"
  return 0
}

cmd_info() {
  say "stage=$STAGE"
  [ -d "$STAGE" ] && say "stage_exists=yes" || say "stage_exists=no"
  [ -x "$ROOTFS/bin/sh" ] && say "rootfs=present" || say "rootfs=missing"
  if [ -r "$ROOTFS/etc/os-release" ]; then
    say "rootfs_os=$(grep -m1 '^PRETTY_NAME=' "$ROOTFS/etc/os-release" | cut -d= -f2- | tr -d '"')"
  fi
  [ -x "$ROOTFS/usr/bin/denial-session" ] && say "denial=installed" || say "denial=missing"
  [ -e /dev/kgsl-3d0 ] && say "kgsl=present" || say "kgsl=missing"
  [ -e /dev/dri/card0 ] && say "drm_card0=present" || say "drm_card0=missing"
  if [ -d "$STAGE/mesa-kgsl" ]; then say "mesa_kgsl=present"; else say "mesa_kgsl=missing"; fi
}

cmd_check() {
  need_root
  rc=0
  say "check device=$(getprop ro.product.device 2>/dev/null || echo unknown)"
  [ "$(getprop ro.product.device 2>/dev/null)" = "dada" ] || { say "check device_warn=unexpected"; rc=1; }
  [ -e /dev/kgsl-3d0 ] && say "check kgsl=pass" || { say "check kgsl=fail"; rc=1; }
  [ -e /dev/dri/card0 ] && say "check drm=pass" || { say "check drm=fail"; rc=1; }
  if [ -x "$ROOTFS/bin/sh" ] && [ -x "$ROOTFS/usr/bin/denial-session" ]; then
    say "check rootfs=pass"
  else
    say "check rootfs=fail"
    rc=1
  fi
  if [ -d "$STAGE/mesa-kgsl" ]; then
    say "check mesa_kgsl=pass"
  else
    say "check mesa_kgsl=pending (software rendering until installed)"
  fi
  check_cooldown || true
  say "check result=$([ "$rc" = 0 ] && echo pass || echo fail)"
  return "$rc"
}

cmd_switch() {
  need_root
  confirmed=0
  for a in "$@"; do [ "$a" = "--confirmed" ] && confirmed=1; done
  [ "$confirmed" = 1 ] || die "switch requires --confirmed"
  check_cooldown || die "cooldown active; wait before switching again"
  [ -x "$STAGE/scripts/hyperlinux-takeover.sh" ] || die "takeover script not installed yet"
  exec sh "$STAGE/scripts/hyperlinux-takeover.sh" start
}

cmd_return() {
  need_root
  if [ -x "$STAGE/scripts/hyperlinux-takeover.sh" ]; then
    exec sh "$STAGE/scripts/hyperlinux-takeover.sh" return
  fi
  die "takeover script not installed yet"
}

case "$CMD" in
  info) cmd_info ;;
  check) cmd_check ;;
  switch) cmd_switch "$@" ;;
  return) cmd_return ;;
  *) die "usage: hyperlinux-ctl.sh {info|check|switch --confirmed|return}" ;;
esac
