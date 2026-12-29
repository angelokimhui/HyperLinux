#!/system/bin/sh
# HyperLinux temporary HyperOS takeover supervisor for Xiaomi 15 (dada).
#
# Stops HyperOS's framework (zygote/system_server) and display owners
# (SurfaceFlinger, vendor.qcom display composer) for the duration of a Denial
# session, runs Denial inside the Debian arm64 chroot with Vulkan (Turnip via
# /dev/kgsl-3d0) or software rendering, and restores HyperOS on return.
#
# Safety invariants (see docs/safety.md):
#   - never flashes, remounts or writes any partition/system/vendor/boot path;
#   - only stops/starts userspace services via init `ctl.*` properties, writes
#     inside the stage, and uses volatile runtime state (/sys/power/wake_lock,
#     crashrecovery.* props, cpufreq floors);
#   - a reboot always restores HyperOS; restore failure triggers reboot.
#
# RescueParty guard: before stopping anything, `start` clears only the volatile
# crashrecovery.* properties (boot_mitigation_start, rescue_boot_count,
# rescue_boot_start, attempting_reboot, attempting_factory_reset). Persistent
# persist.* values are never written (see docs/safety.md).
#
# Usage:
#   hyperlinux-takeover.sh start     Start a detached session (returns immediately)
#   hyperlinux-takeover.sh return    Ask the session to restore HyperOS (or recover)
#   hyperlinux-takeover.sh status    Print session state
#   hyperlinux-takeover.sh run       Internal: foreground supervisor (started detached)
#
# Environment:
#   HYPERLINUX_MODE=test-only        Run deniald atomic TEST_ONLY (no scanout change)
#   HYPERLINUX_SOFTWARE=1            Pass --software-rendering to denial-session
#   HYPERLINUX_ALLOW_RAPID_SWITCH=1  Skip the 3 minute cooldown (development only)
set -u

VERSION="0.1.0"
DEFAULT_STAGE="/data/local/tmp/hyperlinux"
STAGE="${HYPERLINUX_STAGE:-$DEFAULT_STAGE}"
SELF_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
SELF="$SELF_DIR/$(basename -- "$0")"
PATH="/system/bin:/system/xbin:/vendor/bin:${PATH:-/usr/bin:/bin}"
export PATH
LC_ALL=C
export LC_ALL

say() { printf '%s\n' "$*"; }
log() { printf '%s %s\n' "$(date +%H:%M:%S 2>/dev/null || echo '--:--:--')" "$*"; }
refuse() { printf 'hyperlinux-takeover: refused: %s\n' "$*" >&2; exit 2; }

validate_stage() {
  case "$STAGE" in
    "") refuse "empty stage path" ;;
    /*) ;;
    *) refuse "stage must be an absolute path" ;;
  esac
  while [ "${STAGE%/}" != "$STAGE" ] && [ "$STAGE" != "/" ]; do
    STAGE=${STAGE%/}
  done
  case "/$STAGE/" in
    *"/../"*|*"/./"*) refuse "stage path must not contain . or .." ;;
  esac
  if [ "$STAGE" != "$DEFAULT_STAGE" ]; then
    [ "${HYPERLINUX_ALLOW_CUSTOM_STAGE:-0}" = "1" ] ||
      refuse "custom stage requires HYPERLINUX_ALLOW_CUSTOM_STAGE=1 (default: $DEFAULT_STAGE)"
  fi
  case "$STAGE" in
    /|/system|/system/*|/vendor|/vendor/*|/product|/product/*|/odm|/odm/*|/boot|/boot/*|/init_boot|/init_boot/*|/vendor_boot|/vendor_boot/*|/dev|/dev/*|/proc|/proc/*|/sys|/sys/*|/apex|/apex/*|/metadata|/metadata/*|/data/misc|/data/misc/*|/data/adb|/data/adb/*|/data/system|/data/system/*|/data/app|/data/app/*|/data/dalvik-cache|/data/dalvik-cache/*)
      refuse "stage may not point at a system, boot or device path: $STAGE" ;;
  esac
  if [ -L "$STAGE" ]; then
    refuse "stage must not be a symlink: $STAGE"
  fi
}

tprop() { getprop "$1" 2>/dev/null || true; }
pidof_ok() { command -v pidof >/dev/null 2>&1 && pidof "$1" >/dev/null 2>&1; }

# Keep the live Wi-Fi association across framework shutdown: wpa_supplicant is an
# AIDL service that dies with system_server and deauths wlan0. Pause it before
# stopping zygote and release it before HyperOS restarts its framework.
pause_wpa_supplicant() {
  _wf="$STAGE/logs/wpa.paused"
  rm -f "$_wf" 2>/dev/null || true
  _paused=""
  for _wp in $(pidof wpa_supplicant 2>/dev/null); do
    case "$_wp" in ''|*[!0-9]*) continue ;; esac
    if [ -r "/proc/$_wp/cmdline" ] &&
       tr '\0' ' ' < "/proc/$_wp/cmdline" 2>/dev/null | grep -q 'wpa_supplicant'; then
      if kill -STOP "$_wp" 2>/dev/null; then
        printf '%s\n' "$_wp" >> "$_wf" 2>/dev/null || true
        _paused="${_paused:+$_paused }$_wp"
      fi
    fi
  done
  if [ -n "$_paused" ]; then
    chmod 600 "$_wf" 2>/dev/null || true
    log "wifi: paused wpa_supplicant ($_paused)"
  else
    log "wifi: no wpa_supplicant to pause"
  fi
}

release_wpa_supplicant() {
  _wf="$STAGE/logs/wpa.paused"
  [ -f "$_wf" ] || return 0
  _released=0
  while IFS= read -r _wp; do
    case "$_wp" in ''|*[!0-9]*) continue ;; esac
    if [ -r "/proc/$_wp/cmdline" ] &&
       tr '\0' ' ' < "/proc/$_wp/cmdline" 2>/dev/null | grep -q 'wpa_supplicant'; then
      kill -CONT "$_wp" 2>/dev/null || true
      sleep 0.1
      kill -TERM "$_wp" 2>/dev/null || true
      sleep 0.2
      kill -KILL "$_wp" 2>/dev/null || true
      _released=1
    fi
  done < "$_wf"
  rm -f "$_wf" 2>/dev/null || true
  [ "$_released" = 1 ] && log "wifi: released paused wpa_supplicant"
  return 0
}

# Reset only volatile crashrecovery.* properties (lost on reboot) so repeated
# takeovers do not trip Xiaomi RescueParty. Never write persist.* or ro.*.
reset_crashrecovery_window() {
  setprop crashrecovery.boot_mitigation_start -3600001 2>/dev/null || true
  setprop crashrecovery.rescue_boot_count 0 2>/dev/null || true
  setprop crashrecovery.rescue_boot_start 0 2>/dev/null || true
  setprop crashrecovery.attempting_reboot false 2>/dev/null || true
  setprop crashrecovery.attempting_factory_reset false 2>/dev/null || true
  log "rescue: cleared volatile crashrecovery window (rescue_boot_count=$(tprop crashrecovery.rescue_boot_count) mitigation_start=$(tprop crashrecovery.boot_mitigation_start))"
}

# Start composer -> SurfaceFlinger -> zygote and wait for ActivityManager.
# Mirrors zygote's init onrestart services and resets only the volatile
# crashrecovery.* window so repeated takeovers do not trip RescueParty.
start_hyperos_ui() {
  release_wpa_supplicant
  log "starting HyperOS display/framework services"
  setprop ctl.start vendor.qti.hardware.display.composer 2>/dev/null || true
  _i=0
  while [ "$_i" -lt 50 ]; do
    [ "$(tprop init.svc.vendor.qti.hardware.display.composer)" = running ] && break
    sleep 0.2
    _i=$((_i + 1))
  done
  sleep 1
  setprop ctl.start surfaceflinger 2>/dev/null || true
  _i=0
  while [ "$_i" -lt 50 ]; do
    if [ "$(tprop init.svc.surfaceflinger)" = running ] && pidof_ok surfaceflinger; then
      break
    fi
    sleep 0.2
    _i=$((_i + 1))
  done
  sleep 1
  log "restarting init services from zygote's onrestart (netd, wificond, media, ...)"
  for _svc in audioserver cameraserver media; do
    setprop ctl.restart "$_svc" 2>/dev/null || true
  done
  if [ "$(tprop init.svc.media.tuner)" = running ]; then
    setprop ctl.restart media.tuner 2>/dev/null || true
  fi
  setprop ctl.restart netd 2>/dev/null || true
  setprop ctl.restart wificond 2>/dev/null || true
  setprop ctl.restart vendor.ipacm 2>/dev/null || true
  _i=0
  while [ "$_i" -lt 50 ]; do
    [ "$(tprop init.svc.netd)" = running ] && break
    sleep 0.2
    _i=$((_i + 1))
  done
  sleep 0.5
  reset_crashrecovery_window
  setprop ctl.start zygote 2>/dev/null || true
  _i=0
  while [ "$_i" -lt 50 ]; do
    [ "$(tprop init.svc.zygote)" = running ] && break
    sleep 0.2
    _i=$((_i + 1))
  done
  echo hyperlinux-takeover > /sys/power/wake_unlock 2>/dev/null || true
  _i=0
  while [ "$_i" -lt 90 ]; do
    sleep 1
    _i=$((_i + 1))
    if pidof_ok system_server &&
       timeout 3 service check activity 2>/dev/null | grep -q 'found'; then
      log "HyperOS is back (system_server + activity ready after ${_i}s)"
      return 0
    fi
  done
  return 1
}

SESSION_FILE="$STAGE/logs/takeover.session"
PID_FILE="$STAGE/logs/takeover.pid"
RETURN_FILE="$STAGE/logs/return.request"
OK_FILE="$STAGE/logs/display_ok"
LOG_FILE="$STAGE/logs/takeover.log"
DENIAL_LOG="$STAGE/logs/denial.log"
COOLDOWN_FILE="$STAGE/markers/last-return"

takeover_supervisor_alive() {
  [ -f "$PID_FILE" ] || return 1
  _sup=$(tr -d ' \t\r\n' < "$PID_FILE" 2>/dev/null || true)
  case "$_sup" in ''|*[!0-9]*) return 1 ;; esac
  kill -0 "$_sup" 2>/dev/null || return 1
  [ -r "/proc/$_sup/cmdline" ] || return 1
  tr '\0' ' ' < "/proc/$_sup/cmdline" 2>/dev/null | grep -q 'hyperlinux-takeover' || return 1
  return 0
}

hyperos_ui_running() {
  [ "$(tprop init.svc.zygote)" = "running" ] || return 1
  [ "$(tprop init.svc.surfaceflinger)" = "running" ] || return 1
  [ "$(tprop init.svc.vendor.qti.hardware.display.composer)" = "running" ] || return 1
  pidof_ok system_server || return 1
  return 0
}

cleanup_stale_session() {
  STALE_CLEARED=0
  _present=0
  for _f in "$SESSION_FILE" "$PID_FILE" "$RETURN_FILE" "$OK_FILE" "$STAGE/logs/wpa.paused"; do
    [ -e "$_f" ] && _present=1
  done
  [ "$_present" = 1 ] || return 0
  takeover_supervisor_alive && return 1
  hyperos_ui_running || return 1
  for _f in "$SESSION_FILE" "$PID_FILE" "$RETURN_FILE" "$OK_FILE" "$STAGE/logs/wpa.paused"; do
    if [ -e "$_f" ]; then
      rm -f "$_f" 2>/dev/null && STALE_CLEARED=1
    fi
  done
  return 0
}

check_target() {
  _dev=$(getprop ro.product.device 2>/dev/null || true)
  [ "$_dev" = "dada" ] || refuse "this takeover targets Xiaomi 15 (dada); found '${_dev:-unknown}'"
  [ -e /dev/dri/card0 ] || refuse "missing /dev/dri/card0 (DRM/KMS not available on this kernel)"
  [ -e /dev/kgsl-3d0 ] || log "warning: /dev/kgsl-3d0 missing; Vulkan GPU acceleration unavailable"
}

check_rootfs() {
  [ -x "$STAGE/rootfs/bin/sh" ] || refuse "missing rootfs: $STAGE/rootfs/bin/sh"
  [ -x "$STAGE/rootfs/usr/bin/deniald" ] || refuse "missing Denial in rootfs: $STAGE/rootfs/usr/bin/deniald"
  [ -x "$STAGE/rootfs/usr/bin/denial-session" ] || refuse "missing denial-session in rootfs"
  [ -f "$STAGE/rootfs/usr/lib/denial/flutter/lib/libapp.so" ] ||
    refuse "missing Flutter bundle in rootfs: /usr/lib/denial/flutter"
}

cmd_start() {
  validate_stage
  check_target
  check_rootfs
  [ "$(id -u 2>/dev/null || echo 1)" = 0 ] || refuse "takeover start requires root (temporary root is enough)"
  mkdir -p "$STAGE/logs" "$STAGE/markers" || refuse "cannot create stage logs/markers"
  [ -L "$STAGE/logs" ] && refuse "stage logs directory must not be a symlink"

  if [ -f "$SESSION_FILE" ] || [ -f "$PID_FILE" ]; then
    if takeover_supervisor_alive; then
      refuse "a takeover session is already active; Return to HyperOS first"
    fi
    if cleanup_stale_session; then
      [ "$STALE_CLEARED" = 1 ] && say "takeover=stale-cleared (supervisor gone; HyperOS verified running)"
    else
      refuse "a stale takeover session marker exists; run hyperlinux-ctl.sh return first"
    fi
  fi

  _cooldown_s=180
  if [ "${HYPERLINUX_ALLOW_RAPID_SWITCH:-0}" != "1" ] && [ -r "$COOLDOWN_FILE" ]; then
    _last=$(tr -d ' \t\r\n' < "$COOLDOWN_FILE" 2>/dev/null || true)
    case "$_last" in
      ''|*[!0-9]*) ;;
      *)
        _now=$(date +%s 2>/dev/null || echo 0)
        if [ "$_now" -gt 0 ] && [ "$_now" -ge "$_last" ] && [ $((_now - _last)) -lt "$_cooldown_s" ]; then
          refuse "takeover cooldown: last return was $((_now - _last))s ago; wait $((_cooldown_s - (_now - _last)))s (override with HYPERLINUX_ALLOW_RAPID_SWITCH=1)"
        fi
        ;;
    esac
  fi
  rm -f "$RETURN_FILE" "$OK_FILE" "$STAGE/logs/wpa.paused" 2>/dev/null || true
  # Clear the RescueParty window before anything is stopped.
  reset_crashrecovery_window

  _setsid=$(command -v setsid 2>/dev/null || true)
  [ -n "$_setsid" ] || _setsid=/system/bin/setsid
  [ -x "$_setsid" ] || refuse "setsid is not available"

  HYPERLINUX_STAGE="$STAGE" HYPERLINUX_ALLOW_CUSTOM_STAGE="${HYPERLINUX_ALLOW_CUSTOM_STAGE:-0}" \
    HYPERLINUX_MODE="${HYPERLINUX_MODE:-denial}" HYPERLINUX_SOFTWARE="${HYPERLINUX_SOFTWARE:-0}" \
    "$_setsid" sh "$SELF" run </dev/null >>"$LOG_FILE" 2>&1 &
  _i=0
  while [ "$_i" -lt 30 ] && [ ! -f "$SESSION_FILE" ]; do
    sleep 0.1
    _i=$((_i + 1))
  done
  if [ -f "$SESSION_FILE" ]; then
    say "takeover=started (HyperOS UI pauses after a short delay; press Volume Up + Volume Down together to return, or reboot)"
    say "takeover log: $LOG_FILE"
    return 0
  fi
  say "takeover=start-failed (see $LOG_FILE)"
  tail -n 5 "$LOG_FILE" 2>/dev/null || true
  return 1
}

# ---- rootfs chroot setup -------------------------------------------------

R="$STAGE/rootfs"

mount_rootfs() {
  mkdir -p "$R/dev" "$R/proc" "$R/sys" "$R/dev/pts" "$R/run" "$R/tmp" "$R/mnt/host"
  mount -o bind /dev "$R/dev" 2>/dev/null || true
  mount -o bind /proc "$R/proc" 2>/dev/null || true
  mount -o bind /sys "$R/sys" 2>/dev/null || true
  mount -o bind "$STAGE" "$R/mnt/host" 2>/dev/null || true
  mount -t devpts devpts "$R/dev/pts" 2>/dev/null || true
  mount -t tmpfs tmpfs "$R/run" 2>/dev/null || true
  chmod 1777 "$R/tmp" 2>/dev/null || true
  mkdir -p "$R/run/user/0"
  chmod 700 "$R/run/user/0"
  mkdir -p "$R/root/.config/denial" 2>/dev/null || true
}

umount_rootfs() {
  for _m in "$R/run" "$R/dev/pts" "$R/mnt/host" "$R/sys" "$R/proc" "$R/dev"; do
    umount "$_m" 2>/dev/null || true
  done
}

CHROOT_PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin

# ---- Denial session ------------------------------------------------------

SESSION_PID=""
CHORD_PID=""
UI_STOPPED=0
RESTORING=0

stop_session() {
  if [ -n "${CHORD_PID:-}" ]; then
    kill -TERM -"$CHORD_PID" 2>/dev/null || kill -TERM "$CHORD_PID" 2>/dev/null || true
    CHORD_PID=""
  fi
  if [ -n "${SESSION_PID:-}" ]; then
    kill -TERM -"$SESSION_PID" 2>/dev/null || kill -TERM "$SESSION_PID" 2>/dev/null || true
    _i=0
    while [ "$_i" -lt 30 ] && kill -0 "$SESSION_PID" 2>/dev/null; do
      sleep 0.1
      _i=$((_i + 1))
    done
    kill -KILL -"$SESSION_PID" 2>/dev/null || kill -KILL "$SESSION_PID" 2>/dev/null || true
    wait "$SESSION_PID" 2>/dev/null || true
    SESSION_PID=""
  fi
  for _p in $(pidof deniald 2>/dev/null) $(pidof denial-session 2>/dev/null) $(pidof Xwayland 2>/dev/null); do
    case "$_p" in ''|*[!0-9]*) continue ;; esac
    kill -KILL "$_p" 2>/dev/null || true
  done
}

start_denial() {
  : > "$DENIAL_LOG" 2>/dev/null || true
  # HyperLinux custom Mesa (see custom/mesa): Turnip Vulkan is the only working
  # Adreno 830 path through kgsl. Denial's compositor is GLES, so it reaches
  # the GPU through zink (GLES -> Vulkan -> Turnip -> /dev/kgsl-3d0); Flutter's
  # Impeller renderer uses Turnip directly. LIBSEAT_BACKEND=builtin avoids
  # needing a VT (/dev/tty0 does not exist on Android).
  if [ "${HYPERLINUX_MODE:-denial}" = "test-only" ]; then
    log "starting deniald TEST_ONLY (no scanout change, software=${HYPERLINUX_SOFTWARE:-0})"
    if [ "${HYPERLINUX_SOFTWARE:-0}" = 1 ]; then
      setsid chroot "$R" /usr/bin/env -i \
        PATH="$CHROOT_PATH" HOME=/root LANG=C.UTF-8 TERM=linux \
        XDG_RUNTIME_DIR=/run/user/0 LIBSEAT_BACKEND=builtin SEATD_VTBOUND=0 \
        RUST_LOG="${HYPERLINUX_RUST_LOG:-denial=info,smithay=warn}" \
        /usr/bin/deniald --device /dev/dri/card0 --output-config /etc/denial/outputs.conf \
        --software-rendering >>"$DENIAL_LOG" 2>&1 &
    else
      setsid chroot "$R" /usr/bin/env -i \
        PATH="$CHROOT_PATH" HOME=/root LANG=C.UTF-8 TERM=linux \
        XDG_RUNTIME_DIR=/run/user/0 LIBSEAT_BACKEND=builtin SEATD_VTBOUND=0 \
        MESA_LOADER_DRIVER_OVERRIDE=zink \
        VK_DRIVER_FILES=/usr/share/vulkan/icd.d/freedreno_icd.aarch64.json \
        RUST_LOG="${HYPERLINUX_RUST_LOG:-denial=info,smithay=warn}" \
        /usr/bin/deniald --device /dev/dri/card0 --output-config /etc/denial/outputs.conf \
        >>"$DENIAL_LOG" 2>&1 &
    fi
    SESSION_PID=$!
    return 0
  fi
  _args="--no-xwayland --no-polkit-agent"
  if [ "${HYPERLINUX_SOFTWARE:-0}" = 1 ]; then
    _args="$_args --software-rendering"
  fi
  log "starting denial-session (profile=mobile software=${HYPERLINUX_SOFTWARE:-0})"
  if [ "${HYPERLINUX_SOFTWARE:-0}" = 1 ]; then
    # shellcheck disable=SC2086
    setsid chroot "$R" /usr/bin/env -i \
      PATH="$CHROOT_PATH" HOME=/root LANG=C.UTF-8 TERM=linux \
      XDG_RUNTIME_DIR=/run/user/0 XDG_CURRENT_DESKTOP=Denial XDG_SESSION_DESKTOP=denial \
      LIBSEAT_BACKEND=builtin SEATD_VTBOUND=0 \
      DENIAL_DRM_DEVICE=/dev/dri/card0 DENIAL_RENDER_DEVICE=/dev/dri/card0 \
      DENIAL_SHELL_PROFILE=mobile DENIAL_POLKIT_AGENT=0 \
      RUST_LOG="${HYPERLINUX_RUST_LOG:-denial=info,smithay=warn}" \
      /usr/bin/denial-session $_args >>"$DENIAL_LOG" 2>&1 &
  else
    # shellcheck disable=SC2086
    setsid chroot "$R" /usr/bin/env -i \
      PATH="$CHROOT_PATH" HOME=/root LANG=C.UTF-8 TERM=linux \
      XDG_RUNTIME_DIR=/run/user/0 XDG_CURRENT_DESKTOP=Denial XDG_SESSION_DESKTOP=denial \
      LIBSEAT_BACKEND=builtin SEATD_VTBOUND=0 \
      MESA_LOADER_DRIVER_OVERRIDE=zink \
      VK_DRIVER_FILES=/usr/share/vulkan/icd.d/freedreno_icd.aarch64.json \
      DENIAL_DRM_DEVICE=/dev/dri/card0 DENIAL_RENDER_DEVICE=/dev/dri/card0 \
      DENIAL_SHELL_PROFILE=mobile DENIAL_POLKIT_AGENT=0 \
      RUST_LOG="${HYPERLINUX_RUST_LOG:-denial=info,smithay=warn}" \
      /usr/bin/denial-session $_args >>"$DENIAL_LOG" 2>&1 &
  fi
  SESSION_PID=$!
}

start_return_chord() {
  [ -n "$(ls /dev/input/event* 2>/dev/null || true)" ] || return 0
  # Entire monitor runs in its own session/process group so stop_session can
  # kill it with a negative PID without touching the supervisor's group.
  setsid sh -c '
    RF="$1"
    ( for d in /dev/input/event*; do
        [ -e "$d" ] || continue
        /system/bin/getevent -l "$d" 2>/dev/null &
      done
      wait ) | while IFS= read -r line; do
      case "$line" in
        *KEY_VOLUMEUP*)
          case "$line" in *" DOWN") UP=1 ;; *" UP") UP=0 ;; esac
          ;;
        *KEY_VOLUMEDOWN*)
          case "$line" in *" DOWN") DOWN=1 ;; *" UP") DOWN=0 ;; esac
          ;;
      esac
      if [ "${UP:-0}" = 1 ] && [ "${DOWN:-0}" = 1 ]; then
        : > "$RF" 2>/dev/null || true
        exit 0
      fi
    done
  ' sh "$RETURN_FILE" </dev/null >/dev/null 2>&1 &
  CHORD_PID=$!
}

restore_hyperos() {
  log "restoring HyperOS..."
  rm -f "$RETURN_FILE" 2>/dev/null || true
  stop_session
  umount_rootfs
  if [ "${UI_STOPPED:-0}" = 1 ]; then
    if start_hyperos_ui; then
      log "takeover session ended cleanly"
    else
      log "HyperOS did not return within 90s; rebooting to restore it"
      rm -f "$SESSION_FILE" "$PID_FILE" "$RETURN_FILE" "$OK_FILE" 2>/dev/null || true
      sync
      reboot
      sleep 30
      echo b > /proc/sysrq-trigger 2>/dev/null || true
    fi
  fi
  rm -f "$SESSION_FILE" "$PID_FILE" "$RETURN_FILE" "$OK_FILE" 2>/dev/null || true
  _now=$(date +%s 2>/dev/null || echo 0)
  printf '%s\n' "$_now" > "$COOLDOWN_FILE" 2>/dev/null || true
  printf '%s\n' "$_now" > "$STAGE/logs/takeover.last" 2>/dev/null || true
}

cmd_run() {
  validate_stage
  check_target
  [ "$(id -u 2>/dev/null || echo 1)" = 0 ] || { log "run requires root"; return 1; }
  # Leave the app/zygote cgroup so stopping zygote does not kill this supervisor.
  if [ -w /sys/fs/cgroup/cgroup.procs ]; then
    echo $$ > /sys/fs/cgroup/cgroup.procs 2>/dev/null || log "warning: could not move supervisor to root cgroup"
  fi
  mkdir -p "$STAGE/logs" "$STAGE/markers" || { log "cannot create stage logs directory"; return 1; }
  [ -L "$STAGE/logs" ] && { log "stage logs directory must not be a symlink"; return 1; }
  SESSION_PID=""
  CHORD_PID=""
  UI_STOPPED=0
  RESTORING=0
  log "takeover supervisor $VERSION starting (pid $$, stage $STAGE, mode=${HYPERLINUX_MODE:-denial})"
  rm -f "$RETURN_FILE" "$OK_FILE" "$STAGE/logs/session.pid" "$SESSION_FILE" "$PID_FILE" 2>/dev/null || true
  echo $$ > "$PID_FILE"
  : > "$SESSION_FILE"
  echo hyperlinux-takeover > /sys/power/wake_lock 2>/dev/null || true
  reset_crashrecovery_window

  on_exit() {
    _st=$?
    log "supervisor exiting (status $_st)"
    if [ "$RESTORING" = 0 ]; then
      RESTORING=1
      trap '' INT TERM HUP
      restore_hyperos
    fi
  }
  on_signal() {
    log "signal received; requesting restore"
    : > "$RETURN_FILE" 2>/dev/null || true
  }
  trap on_exit 0
  trap on_signal INT TERM HUP

  pause_wpa_supplicant

  log "stopping HyperOS framework (zygote) and display (SurfaceFlinger, composer)"
  UI_STOPPED=1
  setprop ctl.stop zygote 2>/dev/null || true
  _i=0
  while [ "$_i" -lt 50 ] && [ "$(tprop init.svc.zygote)" = running ]; do
    sleep 0.1
    _i=$((_i + 1))
  done
  _i=0
  while [ "$_i" -lt 50 ] && pidof_ok system_server; do
    sleep 0.1
    _i=$((_i + 1))
  done
  if pidof_ok system_server; then
    for _p in $(pidof system_server 2>/dev/null); do kill -KILL "$_p" 2>/dev/null || true; done
    sleep 0.5
  fi
  log "zygote=$(tprop init.svc.zygote) system_server=$(pidof system_server 2>/dev/null || echo none)"

  setprop ctl.stop surfaceflinger 2>/dev/null || true
  _i=0
  while [ "$_i" -lt 50 ] && [ "$(tprop init.svc.surfaceflinger)" = running ]; do
    sleep 0.1
    _i=$((_i + 1))
  done
  for _p in $(pidof surfaceflinger 2>/dev/null); do kill -KILL "$_p" 2>/dev/null || true; done
  setprop ctl.stop vendor.qti.hardware.display.composer 2>/dev/null || true
  _i=0
  while [ "$_i" -lt 50 ] && [ "$(tprop init.svc.vendor.qti.hardware.display.composer)" = running ]; do
    sleep 0.1
    _i=$((_i + 1))
  done
  sleep 0.5
  log "surfaceflinger=$(tprop init.svc.surfaceflinger) composer=$(tprop init.svc.vendor.qti.hardware.display.composer)"

  mount_rootfs
  start_return_chord
  start_denial

  while :; do
    if [ -f "$RETURN_FILE" ]; then
      log "return requested"
      break
    fi
    if ! kill -0 "$SESSION_PID" 2>/dev/null; then
      wait "$SESSION_PID" 2>/dev/null
      log "session exited with status $?"
      SESSION_PID=""
      break
    fi
    sleep 0.3
  done
}

recover_hyperos_ui() {
  validate_stage
  if [ "$(id -u 2>/dev/null || echo 1)" != 0 ]; then
    say "takeover=recover-failed (root required)"
    return 2
  fi
  say "takeover=recovering (previous supervisor is gone)"
  echo hyperlinux-takeover > /sys/power/wake_unlock 2>/dev/null || true
  rm -f "$RETURN_FILE" "$OK_FILE" "$SESSION_FILE" "$PID_FILE" 2>/dev/null || true
  for _p in $(pidof deniald 2>/dev/null) $(pidof denial-session 2>/dev/null) $(pidof Xwayland 2>/dev/null); do
    case "$_p" in ''|*[!0-9]*) continue ;; esac
    kill -KILL "$_p" 2>/dev/null || true
  done
  umount_rootfs
  if start_hyperos_ui; then
    _now=$(date +%s 2>/dev/null || echo 0)
    printf '%s\n' "$_now" > "$COOLDOWN_FILE" 2>/dev/null || true
    say "takeover=returned (HyperOS restored)"
    return 0
  fi
  say "takeover=recover-failed (HyperOS did not return; rebooting)"
  rm -f "$SESSION_FILE" "$PID_FILE" "$RETURN_FILE" "$OK_FILE" 2>/dev/null || true
  sync
  reboot
  return 0
}

cmd_return() {
  validate_stage
  if [ ! -f "$SESSION_FILE" ] && [ ! -f "$PID_FILE" ]; then
    say "takeover=idle"
    return 3
  fi
  _sup=$(tr -d ' \t\r\n' < "$PID_FILE" 2>/dev/null || true)
  if takeover_supervisor_alive; then
    : > "$RETURN_FILE" 2>/dev/null || true
    say "takeover=return-requested (pid $_sup; HyperOS is coming back)"
    _i=0
    while [ "$_i" -lt 400 ] && [ -f "$SESSION_FILE" ]; do
      sleep 0.3
      _i=$((_i + 1))
    done
    if [ ! -f "$SESSION_FILE" ]; then
      say "takeover=returned (HyperOS restored)"
    else
      say "takeover=return-in-progress (HyperOS is still restarting; check status)"
    fi
    return 0
  fi
  if cleanup_stale_session; then
    say "takeover=stale-cleared (supervisor gone; HyperOS verified running)"
    return 0
  fi
  recover_hyperos_ui
}

cmd_status() {
  say "stage=$STAGE"
  if takeover_supervisor_alive; then
    say "supervisor=running pid=$(tr -d ' \t\r\n' < "$PID_FILE" 2>/dev/null)"
  else
    say "supervisor=stopped"
  fi
  [ -f "$SESSION_FILE" ] && say "session=active" || say "session=inactive"
  [ -f "$RETURN_FILE" ] && say "return=requested" || true
  if [ -r "$COOLDOWN_FILE" ]; then
    _last=$(tr -d ' \t\r\n' < "$COOLDOWN_FILE" 2>/dev/null || true)
    _now=$(date +%s 2>/dev/null || echo 0)
    case "$_last" in
      ''|*[!0-9]*) ;;
      *) say "cooldown_remaining=$(( _now - _last < 180 ? 180 - (_now - _last) : 0 ))s" ;;
    esac
  fi
  [ -f "$DENIAL_LOG" ] && { say "--- denial.log (tail) ---"; tail -n 15 "$DENIAL_LOG" 2>/dev/null; }
}

case "${1:-status}" in
  start) cmd_start ;;
  return) cmd_return ;;
  status) cmd_status ;;
  run) cmd_run ;;
  *) refuse "usage: hyperlinux-takeover.sh {start|return|status|run}" ;;
esac
