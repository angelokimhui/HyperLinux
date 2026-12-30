#!/system/bin/sh
# HyperLinux control script (runs as root from the HyperLinux app or a root shell).
# All operations are confined to /data/local/tmp/hyperlinux and volatile runtime state.
set -u

STAGE="${HYPERLINUX_STAGE:-/data/local/tmp/hyperlinux}"
ROOTFS="$STAGE/rootfs"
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
  if [ -f "$STAGE/install.properties" ]; then
    say "install_release=$(grep -m1 '^release=' "$STAGE/install.properties" | cut -d= -f2-)"
  fi
  [ -x "$STAGE/custom/audio/bin/hyperlinux-audio-bridge" ] && say "audio_bridge=present" || say "audio_bridge=missing"
  [ -x "$STAGE/custom/bluetooth/bin/hyperlinux-btattach" ] && say "bt_bridge=present" || say "bt_bridge=missing"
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
  # Full HyperLinux takeover defaults: demura, audio bridge, Bluetooth IBS/H4,
  # network/status D-Bus, hang-kick, log sync and health check, staying active
  # until the user returns to HyperOS (timeout 0). Callers can override any.
  export HYPERLINUX_FREEZE_FRAMEWORK="${HYPERLINUX_FREEZE_FRAMEWORK:-1}"
  export HYPERLINUX_DEMURA="${HYPERLINUX_DEMURA:-1}"
  export HYPERLINUX_AUDIO="${HYPERLINUX_AUDIO:-1}"
  export HYPERLINUX_AUDIO_BRIDGE="${HYPERLINUX_AUDIO_BRIDGE:-1}"
  export HYPERLINUX_BT="${HYPERLINUX_BT:-1}"
  export HYPERLINUX_BT_PROBE="${HYPERLINUX_BT_PROBE:-0}"
  export HYPERLINUX_NETDBUS="${HYPERLINUX_NETDBUS:-1}"
  export HYPERLINUX_BAREBONES="${HYPERLINUX_BAREBONES:-1}"
  export HYPERLINUX_BAREBONES_KEEP_PKGS="${HYPERLINUX_BAREBONES_KEEP_PKGS:-com.angelokimhui.hyperlinux}"
  export HYPERLINUX_HANKKICK="${HYPERLINUX_HANKKICK:-1}"
  export HYPERLINUX_LOG_SYNC="${HYPERLINUX_LOG_SYNC:-1}"
  export HYPERLINUX_HEALTH_CHECK="${HYPERLINUX_HEALTH_CHECK:-1}"
  export HYPERLINUX_PRE_DPMS="${HYPERLINUX_PRE_DPMS:-0}"
  export HYPERLINUX_DPMS_CYCLE="${HYPERLINUX_DPMS_CYCLE:-0}"
  export HYPERLINUX_SESSION_TIMEOUT="${HYPERLINUX_SESSION_TIMEOUT:-0}"
  exec sh "$STAGE/scripts/hyperlinux-takeover.sh" start
}

cmd_return() {
  need_root
  if [ -x "$STAGE/scripts/hyperlinux-takeover.sh" ]; then
    exec sh "$STAGE/scripts/hyperlinux-takeover.sh" return
  fi
  die "takeover script not installed yet"
}

cmd_uninstall() {
  need_root
  say "uninstall: stage=$STAGE"
  if [ -f "$STAGE/logs/takeover.pid" ]; then
    _pid=$(cat "$STAGE/logs/takeover.pid" 2>/dev/null || echo 0)
    case "$_pid" in ''|*[!0-9]*) _pid=0 ;; esac
    if [ "$_pid" -gt 0 ] && kill -0 "$_pid" 2>/dev/null; then
      say "uninstall: active session pid=$_pid; requesting return to HyperOS"
      mkdir -p "$STAGE/logs"
      : > "$STAGE/logs/return.request"
      _i=0
      while [ "$_i" -lt 900 ] && kill -0 "$_pid" 2>/dev/null; do
        sleep 0.1
        _i=$((_i + 1))
      done
      if kill -0 "$_pid" 2>/dev/null; then
        die "session did not return within 90s; return to HyperOS first, then uninstall"
      fi
      say "uninstall: session returned"
    fi
  fi
  if [ -d "$ROOTFS" ]; then
    for _m in run dev/pts mnt/host sys proc dev; do
      _i=0
      while [ "$_i" -lt 16 ] && grep -Fq " $ROOTFS/$_m " /proc/mounts 2>/dev/null; do
        umount "$ROOTFS/$_m" 2>/dev/null || break
        _i=$((_i + 1))
      done
    done
  fi
  rm -rf "$STAGE"
  [ ! -e "$STAGE" ] || die "could not remove $STAGE"
  say "uninstall=done removed=$STAGE"
}

case "$CMD" in
  info) cmd_info ;;
  check) cmd_check ;;
  switch) cmd_switch "$@" ;;
  return) cmd_return ;;
  uninstall) cmd_uninstall ;;
  *) die "usage: hyperlinux-ctl.sh {info|check|switch --confirmed|return|uninstall}" ;;
esac
