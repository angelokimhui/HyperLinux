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
#   HYPERLINUX_SESSION_TIMEOUT=SEC   Auto-return after SEC seconds of session (0 = off)
#   HYPERLINUX_CHORD_MS=MS           Volume Up+Down hold time (default 1000 ms)
#   HYPERLINUX_CAMERA_BRIDGE=1       Start the Camera2 NDK bridge on logs/camera.sock
#   HYPERLINUX_DEMURA=1            Enable demura helper (default 0 while debugging black-screen)
#   HYPERLINUX_VULKAN_NO_DRM_NODE=0  Disable Stagecraft Vulkan for Turnip kgsl (default 1)
#   HYPERLINUX_DENIAL_PLANES=off|observe|on  Denial hardware-plane policy (default off; direct scanout artifacts on dada)
#   HYPERLINUX_DENIAL_NO_RT=1        Disable Denial realtime CPU scheduling (default 1; avoids starving Android/watchdog)
#   HYPERLINUX_FORCE_8BIT=1           Prefer 8-bit XR24 LINEAR scanout (default 0; experimental/tested separately)
#   HYPERLINUX_XWAYLAND=1            Start Xwayland for X11 apps (default 0 while isolating stability; Wayland apps work without it)
#   HYPERLINUX_DPMS_CYCLE=1          Run startup wlopm DPMS off/on band fix (default 0 until validated)
#   HYPERLINUX_PRE_DPMS=1            Experimental: power off DSI-1 via DRM before Denial starts so its first power-on is the cycle (no visible flicker)
#   HYPERLINUX_SCALE=2.5             Explicit DSI-1 scale override (default: use preserved user outputs.conf, seed 2.5)
#   HYPERLINUX_BT=1                  Experimental: hand over the firmware-initialized Android Bluetooth controller to Linux BlueZ (requires Bluetooth ON before takeover)
#   HYPERLINUX_BT_PROBE=1            Diagnostic: with HYPERLINUX_BT=1 stop Android BT HAL but skip Linux HCI/BlueZ start
#   HYPERLINUX_AUDIO=1               Start PipeWire/WirePlumber/PipeWire-Pulse in the chroot for Linux audio (ALSA UCM SM8750)
#   HYPERLINUX_LOG_SYNC=0           Disable periodic sync of logs during session (default 1 for crash capture)
#   HYPERLINUX_HEALTH_CHECK=0       Disable deniald control-socket health watchdog (default 1)
#   HYPERLINUX_HANKKICK=0           Disable kernel hang_detect heartbeat helper during session (default 1)
#   HYPERLINUX_NETDBUS=0            Disable chroot system D-Bus Wi-Fi/SIM status bridge for Denial (default 1)
#   HYPERLINUX_KEEP_FRAMEWORK=1       Experimental: keep zygote/system_server/wpa alive (cellular+Wi-Fi data path), stop only display owners
#   HYPERLINUX_FREEZE_TELEPHONY=1     Experimental: SIGSTOP com.android.phone before stopping framework so it cannot tear down the cellular PDN
#   HYPERLINUX_FREEZE_FRAMEWORK=1     Experimental: SIGSTOP system_server + phone processes (keeps cellular PDN and avoids SF-death crash), stop only display owners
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

# Experimental: freeze the Android telephony app process so system_server's
# death cannot tear down the modem data call (PDN). The RIL/vendor daemons and
# netd stay running; only the Java phone process that owns DataConnection is
# stopped. It is killed on return before HyperOS restarts cleanly.
freeze_telephony() {
  _tf="$STAGE/logs/telephony.frozen"
  rm -f "$_tf" 2>/dev/null || true
  _frozen=""
  # Move the telephony app processes out of the app/zygote cgroups before
  # stopping zygote: init SIGKILLs every process in /system and /apps on
  # ctl.stop zygote (observed in dmesg for com.android.phone/com.qti.phone),
  # which would otherwise tear down the modem data call. The supervisor uses
  # the same root-cgroup move to survive.
  for _tn in com.android.phone com.qti.phone; do
    for _tp in $(pidof "$_tn" 2>/dev/null); do
      case "$_tp" in ''|*[!0-9]*) continue ;; esac
      if [ -r "/proc/$_tp/cmdline" ] &&
         tr '\0' ' ' < "/proc/$_tp/cmdline" 2>/dev/null | grep -q "$_tn"; then
        if [ -w /sys/fs/cgroup/cgroup.procs ]; then
          echo "$_tp" > /sys/fs/cgroup/cgroup.procs 2>/dev/null || true
        fi
        if kill -STOP "$_tp" 2>/dev/null; then
          printf '%s\n' "$_tp" >> "$_tf" 2>/dev/null || true
          _frozen="${_frozen:+$_frozen }$_tp($_tn)"
        fi
      fi
    done
  done
  if [ -n "$_frozen" ]; then
    chmod 600 "$_tf" 2>/dev/null || true
    log "telephony: moved to root cgroup and froze $_frozen to preserve cellular PDN"
  else
    log "telephony: no phone/qti.phone process to freeze"
  fi
}

release_telephony() {
  _tf="$STAGE/logs/telephony.frozen"
  [ -f "$_tf" ] || return 0
  while IFS= read -r _tp; do
    case "$_tp" in ''|*[!0-9]*) continue ;; esac
    if [ -r "/proc/$_tp/cmdline" ] &&
       tr '\0' ' ' < "/proc/$_tp/cmdline" 2>/dev/null | grep -qE 'com\.android\.phone|com\.qti\.phone'; then
      kill -KILL "$_tp" 2>/dev/null || true
    fi
  done < "$_tf"
  rm -f "$_tf" 2>/dev/null || true
  log "telephony: released frozen com.android.phone"
  return 0
}

# Experimental: keep the Android framework process alive but SIGSTOPped, so the
# telephony data call / modem PDN stays active and system_server cannot crash on
# SurfaceFlinger death (DEAD_OBJECT in WindowManager transitions). init does
# not kill apps because zygote is not stopped; hang-kick keeps Monitor_Hang
# alive while system_server's heartbeat is frozen. On return the frozen
# processes are killed and the framework restarted cleanly.
freeze_framework() {
  _ff="$STAGE/logs/framework.frozen"
  rm -f "$_ff" 2>/dev/null || true
  _frz=""
  for _fn in system_server com.android.phone com.qti.phone; do
    for _fp in $(pidof "$_fn" 2>/dev/null); do
      case "$_fp" in ''|*[!0-9]*) continue ;; esac
      if [ -r "/proc/$_fp/cmdline" ] &&
         tr '\0' ' ' < "/proc/$_fp/cmdline" 2>/dev/null | grep -q "$_fn"; then
        if kill -STOP "$_fp" 2>/dev/null; then
          printf '%s\n' "$_fp" >> "$_ff" 2>/dev/null || true
          _frz="${_frz:+$_frz }$_fp($_fn)"
        fi
      fi
    done
  done
  if [ -n "$_frz" ]; then
    chmod 600 "$_ff" 2>/dev/null || true
    log "framework: froze $_frz to preserve cellular PDN"
  else
    log "framework: no system_server/phone process to freeze"
  fi
}

release_framework_frozen() {
  _ff="$STAGE/logs/framework.frozen"
  [ -f "$_ff" ] || return 0
  while IFS= read -r _fp; do
    case "$_fp" in ''|*[!0-9]*) continue ;; esac
    if [ -r "/proc/$_fp/cmdline" ] &&
       tr '\0' ' ' < "/proc/$_fp/cmdline" 2>/dev/null | grep -qE 'system_server|com\.android\.phone|com\.qti\.phone'; then
      kill -KILL "$_fp" 2>/dev/null || true
    fi
  done < "$_ff"
  rm -f "$_ff" 2>/dev/null || true
  log "framework: released frozen system_server/phone processes"
  return 0
}

# Barebones Android mode (optional, HYPERLINUX_BAREBONES=1): while HyperOS is
# frozen, stop non-essential Android init services and kill user-app processes
# to free RAM/CPU for the Linux session. A whitelist keeps core OS, display
# allocator, network/telephony (PDN), audio HAL and Bluetooth HAL/zygote alive.
# Stopped init services are recorded and restarted when HyperOS returns.
barebones_enter() {
  [ "${HYPERLINUX_BAREBONES:-0}" = 1 ] || return 0
  _bb="$STAGE/logs/barebones.stopped"
  : > "$_bb" 2>/dev/null || true
  chmod 600 "$_bb" 2>/dev/null || true
  _mem0=$(awk '/^MemAvailable:/{print $2; exit}' /proc/meminfo 2>/dev/null || echo 0)
  _proc0=$(ls -d /proc/[0-9]* 2>/dev/null | wc -l)
  log "barebones: entering (MemAvailable=${_mem0}kB processes=$_proc0)"
  _stopped=0
  for _svc in $(getprop 2>/dev/null | sed -n 's/^\[init\.svc\.\([^]]*\)\]: \[running\]$/\1/p'); do
    case "$_svc" in
      # Core system / storage / security / zygote.
      servicemanager|vndservicemanager|hwservicemanager|logd|lmkd|ueventd|adbd|installd|storaged|vold|keystore2|gatekeeperd|weaver_hal_service|vendor.keymint-qti|vendor.keymint-strongbox|vendor.gatekeeper_default|vendor.qseecomd|qseecom-service|tee-supplicant|vendor.secureprocessor|system_suspend|prng_seeder|time_daemon|tombstoned|zygote|zygote_next) continue ;;
      # Display allocator is needed by SurfaceFlinger on return; SF/composer
      # are already stopped by the supervisor before this runs.
      surfaceflinger|vendor.qti.hardware.display.composer|vendor.qti.hardware.display.allocator|vendor.qti.hardware.display.memtrack) continue ;;
      # Audio stack required by the Android AAudio -> AudioReach bridge.
      audioserver|vendor.audio-hal-aidl|vendor.audioadsprpcd_audiopd|vendor.adsprpcd) continue ;;
      # Bluetooth HAL: needed if BT handover is off, already stopped if on.
      vendor.bluetooth-aidl-qti) continue ;;
      # Network + telephony/data path preserving the cellular PDN and Wi-Fi.
      netd|wificond|wpa_supplicant|cnss-daemon|minetd|vendor.wifi_hal_legacy|ipacm|vendor.ipacm|vendor.ipacm-diag|vendor.port-bridge|vendor.dpmd|vendor.cnd|qccsyshal_aidl-service|vendor.qcc-vendor|vendor.qmi*|vendor.qms|vendor.qcrild*|vendor.ims*|vendor.data*) continue ;;
    esac
    setprop ctl.stop "$_svc" 2>/dev/null || true
    printf '%s\n' "$_svc" >> "$_bb" 2>/dev/null || true
    _stopped=$((_stopped + 1))
  done

  # Kill user-app processes (uid >= 10000) to reclaim RAM. Keep the HyperLinux
  # app, frozen phone/BT packages, and any packages requested by the caller.
  _keep="${HYPERLINUX_BAREBONES_KEEP_PKGS:-com.angelokimhui.hyperlinux}"
  _keep="$_keep,com.android.phone,com.qti.phone,com.android.bluetooth,com.xiaomi.bluetooth"
  _killed=0
  for _pd in /proc/[0-9]*; do
    _pid=${_pd#/proc/}
    [ -r "$_pd/status" ] || continue
    _uid=""
    _tgid=""
    # Read status with the shell builtin; avoid forking awk for every thread.
    while IFS= read -r _line; do
      case "$_line" in
        Tgid:*) set -- $_line; _tgid=$2 ;;
        Uid:*) set -- $_line; _uid=$2; break ;;
      esac
    done 2>/dev/null < "$_pd/status"
    [ -n "$_tgid" ] && [ "$_tgid" != "$_pid" ] && continue
    case "$_uid" in ''|*[!0-9]*) continue ;; esac
    [ "$_uid" -ge 10000 ] || continue
    _cmd=$(cat "$_pd/cmdline" 2>/dev/null | tr '\0' ' ' || true)
    [ -n "$_cmd" ] || continue
    _skip=0
    for _k in $(printf '%s' "$_keep" | tr ',' ' '); do
      case "$_cmd" in *"$_k"*) _skip=1; break ;; esac
    done
    [ "$_skip" = 1 ] && continue
    if kill -KILL "$_pid" 2>/dev/null; then
      _killed=$((_killed + 1))
    fi
  done
  sleep 0.3
  _mem1=$(awk '/^MemAvailable:/{print $2; exit}' /proc/meminfo 2>/dev/null || echo 0)
  _proc1=$(ls -d /proc/[0-9]* 2>/dev/null | wc -l)
  log "barebones: stopped $_stopped services, killed $_killed app processes (MemAvailable ${_mem0}->${_mem1}kB processes ${_proc0}->${_proc1})"
}

barebones_restore_services() {
  _bb="$STAGE/logs/barebones.stopped"
  [ -f "$_bb" ] || return 0
  _n=0
  while IFS= read -r _svc; do
    case "$_svc" in ''|*[!A-Za-z0-9._-]*) continue ;; esac
    setprop ctl.start "$_svc" 2>/dev/null || true
    _n=$((_n + 1))
  done < "$_bb"
  rm -f "$_bb" 2>/dev/null || true
  log "barebones: restart requested for $_n Android services"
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
  if [ "$(tprop init.svc.vendor.bluetooth-aidl-qti)" != running ]; then
    setprop ctl.start vendor.bluetooth-aidl-qti 2>/dev/null || true
  fi
  if [ "$(tprop init.svc.vendor.camera-provider)" != running ]; then
    setprop ctl.start vendor.camera-provider 2>/dev/null || true
  fi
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
      log "services: cameraserver=$(tprop init.svc.cameraserver) camera-provider=$(tprop init.svc.vendor.camera-provider) netd=$(tprop init.svc.netd) wificond=$(tprop init.svc.wificond) wpa=$(tprop init.svc.wpa_supplicant)"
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
NETWORK_BIN="$STAGE/custom/network/bin/hyperlinux-network"
HANGKICK_BIN="$STAGE/custom/hang-kick/bin/hyperlinux-hang-kick"
HANGKICK_PID=""
DBUS_PID=""
NETDBUS_PID=""
SYNC_PID=""
SESSION_DBUS_PID=""
AUDIO_PIPEWIRE_PID=""
AUDIO_WIREPLUMBER_PID=""
AUDIO_PULSE_PID=""
AUDIO_BRIDGE_PID=""
BT_TAKEOVER=0
BT_HCI_PID=""

start_log_sync() {
  [ "${HYPERLINUX_LOG_SYNC:-1}" = 1 ] || return 0
  (
    while :; do
      sync
      sleep 2
    done
  ) &
  SYNC_PID=$!
  printf '%s\n' "$SYNC_PID" > "$STAGE/logs/sync.pid" 2>/dev/null || true
}

stop_log_sync() {
  if [ -n "${SYNC_PID:-}" ]; then
    kill "$SYNC_PID" 2>/dev/null || true
    wait "$SYNC_PID" 2>/dev/null || true
    SYNC_PID=""
  fi
  rm -f "$STAGE/logs/sync.pid" 2>/dev/null || true
}

start_hangkick() {
  [ "${HYPERLINUX_HANKKICK:-1}" = 1 ] || return 0
  if [ ! -x "$HANGKICK_BIN" ]; then
    log "hangkick: warning: helper missing at $HANGKICK_BIN (hang_detect may reboot after ~120s)"
    return 0
  fi
  "$HANGKICK_BIN" >"$STAGE/logs/hangkick.log" 2>&1 &
  HANGKICK_PID=$!
  printf '%s\n' "$HANGKICK_PID" > "$STAGE/logs/hangkick.pid" 2>/dev/null || true
  log "hangkick: started pid=$HANGKICK_PID (kicking /dev/Monitor_Hang every 20s)"
}

stop_hangkick() {
  if [ -n "${HANGKICK_PID:-}" ]; then
    kill -TERM "$HANGKICK_PID" 2>/dev/null || true
    wait "$HANGKICK_PID" 2>/dev/null || true
    HANGKICK_PID=""
  fi
  rm -f "$STAGE/logs/hangkick.pid" 2>/dev/null || true
}

start_network_dbus() {
  [ "${HYPERLINUX_NETDBUS:-1}" = 1 ] || return 0
  [ -x "$R/usr/bin/dbus-daemon" ] || { log "network-dbus: dbus-daemon missing"; return 0; }
  [ -f "$STAGE/custom/rootfs/hyperlinux-network-dbus.py" ] || { log "network-dbus: service script missing"; return 0; }
  mkdir -p "$R/run/dbus" "$R/usr/local/lib/hyperlinux" "$R/etc/hyperlinux"
  cp "$STAGE/custom/rootfs/hyperlinux-network-dbus.py" "$R/usr/local/lib/hyperlinux/network-dbus.py" 2>/dev/null || return 0
  chmod 0755 "$R/usr/local/lib/hyperlinux/network-dbus.py"
  cp "$STAGE/custom/rootfs/dbus-system.conf" "$R/etc/hyperlinux/dbus-system.conf" 2>/dev/null || return 0
  chmod 0644 "$R/etc/hyperlinux/dbus-system.conf"
  rm -f "$R/run/dbus/system_bus_socket" "$R/run/dbus/pid" 2>/dev/null || true
  chroot "$R" /usr/bin/dbus-daemon --config-file=/etc/hyperlinux/dbus-system.conf --nofork --nopidfile \
    >"$STAGE/logs/dbus.log" 2>&1 &
  DBUS_PID=$!
  _i=0
  while [ "$_i" -lt 25 ] && [ ! -S "$R/run/dbus/system_bus_socket" ]; do
    sleep 0.1
    _i=$((_i + 1))
  done
  if [ ! -S "$R/run/dbus/system_bus_socket" ]; then
    log "network-dbus: system bus socket did not appear (see logs/dbus.log)"
    return 0
  fi
  chroot "$R" /usr/bin/env -i PATH="$CHROOT_PATH" HOME=/root LANG=C.UTF-8 \
    DBUS_SYSTEM_BUS_ADDRESS=unix:path=/run/dbus/system_bus_socket \
    /usr/bin/python3 /usr/local/lib/hyperlinux/network-dbus.py \
    >"$STAGE/logs/network-dbus.log" 2>&1 &
  NETDBUS_PID=$!
  printf '%s\n' "$DBUS_PID" > "$STAGE/logs/dbus.pid" 2>/dev/null || true
  printf '%s\n' "$NETDBUS_PID" > "$STAGE/logs/netdbus.pid" 2>/dev/null || true
  log "network-dbus: started system bus pid=$DBUS_PID and status bridge pid=$NETDBUS_PID"
}

stop_network_dbus() {
  if [ -n "${NETDBUS_PID:-}" ]; then
    kill -TERM "$NETDBUS_PID" 2>/dev/null || true
    wait "$NETDBUS_PID" 2>/dev/null || true
    NETDBUS_PID=""
  fi
  if [ -n "${DBUS_PID:-}" ]; then
    kill -TERM "$DBUS_PID" 2>/dev/null || true
    wait "$DBUS_PID" 2>/dev/null || true
    DBUS_PID=""
  fi
  rm -f "$STAGE/logs/dbus.pid" "$STAGE/logs/netdbus.pid" 2>/dev/null || true
}

start_session_dbus() {
  [ -x "$R/usr/bin/dbus-daemon" ] || { log "session-dbus: dbus-daemon missing"; return 0; }
  mkdir -p "$R/run/user/0" "$R/etc/hyperlinux"
  chmod 700 "$R/run/user/0" 2>/dev/null || true
  rm -f "$R/run/user/0/bus" "$R/run/user/0/bus.pid" 2>/dev/null || true
  if [ -f "$STAGE/custom/rootfs/dbus-session.conf" ]; then
    cp "$STAGE/custom/rootfs/dbus-session.conf" "$R/etc/hyperlinux/dbus-session.conf" 2>/dev/null || true
    chmod 0644 "$R/etc/hyperlinux/dbus-session.conf" 2>/dev/null || true
  fi
  chroot "$R" /usr/bin/dbus-daemon --config-file=/etc/hyperlinux/dbus-session.conf --nofork --nopidfile \
    >"$STAGE/logs/session-dbus.log" 2>&1 &
  SESSION_DBUS_PID=$!
  _i=0
  while [ "$_i" -lt 25 ] && [ ! -S "$R/run/user/0/bus" ]; do
    sleep 0.1
    _i=$((_i + 1))
  done
  if [ -S "$R/run/user/0/bus" ]; then
    log "session-dbus: started user bus pid=$SESSION_DBUS_PID"
  else
    log "session-dbus: socket did not appear (see logs/session-dbus.log)"
  fi
}

stop_session_dbus() {
  if [ -n "${SESSION_DBUS_PID:-}" ]; then
    kill -TERM "$SESSION_DBUS_PID" 2>/dev/null || true
    wait "$SESSION_DBUS_PID" 2>/dev/null || true
    SESSION_DBUS_PID=""
  fi
  rm -f "$R/run/user/0/bus" "$R/run/user/0/bus.pid" 2>/dev/null || true
}

# Experimental Bluetooth handover: requires Android Bluetooth to be ON before
# takeover so the vendor HAL has loaded the Brahma firmware and left the
# controller running. Stop the HAL without powering it down, freeze the Android
# BT apps, and attach the kernel HCI UART driver in generic H4 mode at 8 Mbaud
# (the speed the HAL left on ttyHS0); BlueZ then runs in the chroot.
prepare_bluetooth() {
  [ "${HYPERLINUX_BT:-0}" = 1 ] || return 0
  BT_TAKEOVER=0
  if [ ! -e /dev/btpower ] || [ ! -e /dev/ttyHS0 ]; then
    log "bluetooth: /dev/btpower or /dev/ttyHS0 missing; skipping Linux takeover"
    return 0
  fi
  _bon=$(settings get global bluetooth_on 2>/dev/null | tr -d ' \t\r\n')
  if [ "$_bon" != 1 ]; then
    log "bluetooth: Android Bluetooth is OFF; turn it ON before takeover so the controller firmware is initialized; skipping"
    return 0
  fi
  _hal=$(pidof android.hardware.bluetooth@aidl-service-qti 2>/dev/null | tr ' ' '\n' | head -n 1)
  if [ -z "$_hal" ]; then
    log "bluetooth: Android BT HAL not running; skipping Linux takeover"
    return 0
  fi
  _bf="$STAGE/logs/bt.frozen"
  rm -f "$_bf" 2>/dev/null || true
  : > "$_bf" 2>/dev/null || true
  chmod 600 "$_bf" 2>/dev/null || true
  _frz=""
  for _bn in com.android.bluetooth com.xiaomi.bluetooth; do
    for _bp in $(pidof "$_bn" 2>/dev/null); do
      case "$_bp" in ''|*[!0-9]*) continue ;; esac
      if [ -r "/proc/$_bp/cmdline" ] &&
         tr '\0' ' ' < "/proc/$_bp/cmdline" 2>/dev/null | grep -q "$_bn"; then
        if kill -STOP "$_bp" 2>/dev/null; then
          printf '%s\n' "$_bp" >> "$_bf" 2>/dev/null || true
          _frz="${_frz:+$_frz }$_bp($_bn)"
        fi
      fi
    done
  done
  log "bluetooth: froze Android BT apps (${_frz:-none}); stopping vendor HAL without powering controller down (hal pid=$_hal)"
  setprop ctl.stop vendor.bluetooth-aidl-qti 2>/dev/null || true
  for _bp in $(pidof android.hardware.bluetooth@aidl-service-qti 2>/dev/null); do
    kill -KILL "$_bp" 2>/dev/null || true
  done
  sleep 0.2
  if [ -n "$(pidof android.hardware.bluetooth@aidl-service-qti 2>/dev/null)" ]; then
    log "bluetooth: warning: Android BT HAL still present after stop"
  else
    BT_TAKEOVER=1
    : > "$STAGE/logs/bluetooth.log" 2>/dev/null || true
    log "bluetooth: Android HAL stopped; controller firmware remains live for Linux H4 attach"
  fi
}

start_bluetooth() {
  [ "${BT_TAKEOVER:-0}" = 1 ] || return 0
  if [ "${HYPERLINUX_BT_PROBE:-0}" = 1 ]; then
    log "bluetooth: probe mode; Android BT HAL stopped, skipping Linux HCI attach"
    return 0
  fi
  _bs="$STAGE/custom/rootfs/hyperlinux-bluetooth.py"
  _bbin="$STAGE/custom/bluetooth/bin/hyperlinux-btattach"
  if [ ! -f "$_bs" ] || [ ! -x "$_bbin" ]; then
    log "bluetooth: helper missing (script=$_bs binary=$_bbin); skipping Linux HCI attach"
    return 0
  fi
  mkdir -p "$STAGE/logs"
  _bverbose=""
  [ "${HYPERLINUX_BT_VERBOSE:-0}" = 1 ] && _bverbose="--verbose"
  setsid "$_bbin" --tty /dev/ttyHS0 --baud 8000000 $_bverbose >"$STAGE/logs/bluetooth-hci.log" 2>&1 &
  BT_HCI_PID=$!
  _i=0
  while [ "$_i" -lt 40 ]; do
    kill -0 "$BT_HCI_PID" 2>/dev/null || break
    [ -e /sys/class/bluetooth/hci0 ] && break
    sleep 0.1
    _i=$((_i + 1))
  done
  if [ -e /sys/class/bluetooth/hci0 ] && kill -0 "$BT_HCI_PID" 2>/dev/null; then
    log "bluetooth: hyperlinux-btattach pid=$BT_HCI_PID attached hci0 (see logs/bluetooth-hci.log)"
  else
    log "bluetooth: hyperlinux-btattach failed to create hci0 (see logs/bluetooth-hci.log)"
  fi
  mkdir -p "$R/usr/local/lib/hyperlinux" "$R/run/hyperlinux"
  cp "$_bs" "$R/usr/local/lib/hyperlinux/bluetooth-takeover.py" 2>/dev/null || { log "bluetooth: could not install BlueZ helper"; return 0; }
  chmod 0755 "$R/usr/local/lib/hyperlinux/bluetooth-takeover.py"
  if chroot "$R" /usr/bin/env -i PATH="$CHROOT_PATH" HOME=/root XDG_RUNTIME_DIR=/run/user/0 \
      DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/0/bus \
      /usr/bin/python3 /usr/local/lib/hyperlinux/bluetooth-takeover.py start /mnt/host/logs/bluetooth.log \
      >/dev/null 2>>"$STAGE/logs/bluetooth.log"; then
    log "bluetooth: Linux BlueZ started (see logs/bluetooth.log)"
  else
    log "bluetooth: Linux BlueZ start failed (see logs/bluetooth.log)"
  fi
}

release_bt_frozen() {
  _bf="$STAGE/logs/bt.frozen"
  [ -f "$_bf" ] || return 0
  while IFS= read -r _bp; do
    case "$_bp" in ''|*[!0-9]*) continue ;; esac
    if [ -r "/proc/$_bp/cmdline" ] &&
       tr '\0' ' ' < "/proc/$_bp/cmdline" 2>/dev/null | grep -qE 'com\.android\.bluetooth|com\.xiaomi\.bluetooth'; then
      kill -KILL "$_bp" 2>/dev/null || true
    fi
  done < "$_bf"
  rm -f "$_bf" 2>/dev/null || true
  log "bluetooth: released frozen Android BT apps"
  return 0
}

cleanup_bluetooth() {
  if [ "${BT_TAKEOVER:-0}" = 1 ]; then
    _bf="$R/usr/local/lib/hyperlinux/bluetooth-takeover.py"
    if [ -f "$_bf" ]; then
      chroot "$R" /usr/bin/env -i PATH="$CHROOT_PATH" HOME=/root \
        /usr/bin/python3 /usr/local/lib/hyperlinux/bluetooth-takeover.py stop /mnt/host/logs/bluetooth.log \
        >/dev/null 2>>"$STAGE/logs/bluetooth.log" || true
    fi
    if [ -n "${BT_HCI_PID:-}" ]; then
      kill -TERM "$BT_HCI_PID" 2>/dev/null || true
      _i=0
      while [ "$_i" -lt 15 ] && kill -0 "$BT_HCI_PID" 2>/dev/null; do
        sleep 0.1
        _i=$((_i + 1))
      done
      kill -KILL "$BT_HCI_PID" 2>/dev/null || true
      wait "$BT_HCI_PID" 2>/dev/null || true
      BT_HCI_PID=""
    fi
    log "bluetooth: stopped Linux BlueZ/HCI stack"
  fi
  BT_TAKEOVER=0
  release_bt_frozen
}

start_audio() {
  [ "${HYPERLINUX_AUDIO:-0}" = 1 ] || return 0
  if [ ! -x "$R/usr/bin/pipewire" ] || [ ! -x "$R/usr/bin/wireplumber" ] || [ ! -x "$R/usr/bin/pipewire-pulse" ]; then
    log "audio: PipeWire/WirePlumber/PipeWire-Pulse missing in rootfs; skipping"
    return 0
  fi
  mkdir -p "$R/run/user/0/pulse" "$R/run/hyperlinux" "$R/etc/pipewire/pipewire.conf.d"
  chmod 700 "$R/run/user/0" "$R/run/user/0/pulse" 2>/dev/null || true
  chmod 0755 "$R/run/hyperlinux" 2>/dev/null || true
  rm -f "$R/run/hyperlinux/audio.pcm" 2>/dev/null || true
  _bridge=0
  if [ "${HYPERLINUX_AUDIO_BRIDGE:-1}" = 1 ] &&
     [ -x "$STAGE/custom/audio/bin/hyperlinux-audio-bridge" ] &&
     [ -f "$STAGE/custom/rootfs/99-hyperlinux-audio-bridge.conf" ]; then
    cp "$STAGE/custom/rootfs/99-hyperlinux-audio-bridge.conf" \
      "$R/etc/pipewire/pipewire.conf.d/99-hyperlinux-audio-bridge.conf" 2>/dev/null && _bridge=1
  fi
  if [ "$_bridge" = 0 ]; then
    rm -f "$R/etc/pipewire/pipewire.conf.d/99-hyperlinux-audio-bridge.conf" 2>/dev/null || true
    if [ "${HYPERLINUX_AUDIO_BRIDGE:-1}" = 1 ]; then
      log "audio: AAudio bridge helper/config missing; speaker bridge disabled"
    fi
  fi
  : > "$STAGE/logs/pipewire.log" 2>/dev/null || true
  : > "$STAGE/logs/wireplumber.log" 2>/dev/null || true
  : > "$STAGE/logs/pipewire-pulse.log" 2>/dev/null || true
  chroot "$R" /usr/bin/env -i PATH="$CHROOT_PATH" HOME=/root \
    XDG_RUNTIME_DIR=/run/user/0 DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/0/bus \
    PULSE_RUNTIME_PATH=/run/user/0/pulse \
    /usr/bin/pipewire >>"$STAGE/logs/pipewire.log" 2>&1 &
  AUDIO_PIPEWIRE_PID=$!
  _i=0
  while [ "$_i" -lt 20 ] && [ ! -S "$R/run/user/0/pipewire-0" ]; do
    sleep 0.1
    _i=$((_i + 1))
  done
  chroot "$R" /usr/bin/env -i PATH="$CHROOT_PATH" HOME=/root \
    XDG_RUNTIME_DIR=/run/user/0 DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/0/bus \
    PULSE_RUNTIME_PATH=/run/user/0/pulse \
    /usr/bin/wireplumber >>"$STAGE/logs/wireplumber.log" 2>&1 &
  AUDIO_WIREPLUMBER_PID=$!
  chroot "$R" /usr/bin/env -i PATH="$CHROOT_PATH" HOME=/root \
    XDG_RUNTIME_DIR=/run/user/0 DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/0/bus \
    PULSE_RUNTIME_PATH=/run/user/0/pulse \
    /usr/bin/pipewire-pulse >>"$STAGE/logs/pipewire-pulse.log" 2>&1 &
  AUDIO_PULSE_PID=$!
  sleep 0.8
  if kill -0 "$AUDIO_PIPEWIRE_PID" 2>/dev/null; then
    log "audio: started PipeWire/WirePlumber/PipeWire-Pulse (see logs/pipewire*.log)"
  else
    log "audio: PipeWire failed to stay running (see logs/pipewire.log)"
  fi
  if [ "$_bridge" = 1 ]; then
    _i=0
    while [ "$_i" -lt 30 ] && [ ! -p "$R/run/hyperlinux/audio.pcm" ]; do
      sleep 0.1
      _i=$((_i + 1))
    done
    if [ -n "${AUDIO_BRIDGE_PID:-}" ] && kill -0 "$AUDIO_BRIDGE_PID" 2>/dev/null; then
      log "audio: Android AAudio bridge already running pid=$AUDIO_BRIDGE_PID"
    elif [ -p "$R/run/hyperlinux/audio.pcm" ]; then
      : > "$STAGE/logs/audio-bridge.log" 2>/dev/null || true
      setsid "$STAGE/custom/audio/bin/hyperlinux-audio-bridge" \
        "$R/run/hyperlinux/audio.pcm" </dev/null >>"$STAGE/logs/audio-bridge.log" 2>&1 &
      AUDIO_BRIDGE_PID=$!
      log "audio: started Android AAudio bridge pid=$AUDIO_BRIDGE_PID (late; framework already frozen)"
    else
      log "audio: pipe-tunnel FIFO missing; Android audio bridge not started"
    fi
    _i=0
    while [ "$_i" -lt 20 ]; do
      if chroot "$R" /usr/bin/env -i PATH="$CHROOT_PATH" HOME=/root \
          XDG_RUNTIME_DIR=/run/user/0 \
          /usr/bin/pw-metadata -n default 0 default.configured.audio.sink \
          '{ "name": "hyperlinux_android_out" }' >/dev/null 2>&1; then
        break
      fi
      sleep 0.1
      _i=$((_i + 1))
    done
  fi
}

stop_audio() {
  if [ -n "${AUDIO_BRIDGE_PID:-}" ]; then
    kill -TERM "$AUDIO_BRIDGE_PID" 2>/dev/null || true
    _i=0
    while [ "$_i" -lt 20 ] && kill -0 "$AUDIO_BRIDGE_PID" 2>/dev/null; do
      sleep 0.1
      _i=$((_i + 1))
    done
    kill -KILL "$AUDIO_BRIDGE_PID" 2>/dev/null || true
    wait "$AUDIO_BRIDGE_PID" 2>/dev/null || true
    AUDIO_BRIDGE_PID=""
  fi
  for _ap in "${AUDIO_PULSE_PID:-}" "${AUDIO_WIREPLUMBER_PID:-}" "${AUDIO_PIPEWIRE_PID:-}"; do
    case "$_ap" in ''|*[!0-9]*) continue ;; esac
    kill -TERM "$_ap" 2>/dev/null || true
    wait "$_ap" 2>/dev/null || true
  done
  AUDIO_PULSE_PID=""
  AUDIO_WIREPLUMBER_PID=""
  AUDIO_PIPEWIRE_PID=""
}

# Open the Android AAudio stream before freezing system_server: AudioPolicy /
# AudioTrack setup can block on frozen framework services.  The helper then
# waits for PipeWire's FIFO to appear after mount_rootfs/start_audio.
start_audio_bridge_early() {
  [ "${HYPERLINUX_AUDIO:-0}" = 1 ] || return 0
  [ "${HYPERLINUX_AUDIO_BRIDGE:-1}" = 1 ] || return 0
  _bbin="$STAGE/custom/audio/bin/hyperlinux-audio-bridge"
  if [ ! -x "$_bbin" ] || [ ! -f "$STAGE/custom/rootfs/99-hyperlinux-audio-bridge.conf" ]; then
    log "audio-bridge: helper/config missing; Android speaker bridge disabled"
    return 0
  fi
  : > "$STAGE/logs/audio-bridge.log" 2>/dev/null || true
  setsid "$_bbin" "$R/run/hyperlinux/audio.pcm" </dev/null >>"$STAGE/logs/audio-bridge.log" 2>&1 &
  AUDIO_BRIDGE_PID=$!
  _i=0
  while [ "$_i" -lt 40 ]; do
    grep -q "aaudio: opened" "$STAGE/logs/audio-bridge.log" 2>/dev/null && break
    kill -0 "$AUDIO_BRIDGE_PID" 2>/dev/null || break
    sleep 0.1
    _i=$((_i + 1))
  done
  if grep -q "aaudio: opened" "$STAGE/logs/audio-bridge.log" 2>/dev/null; then
    log "audio-bridge: AAudio stream opened before framework freeze (pid=$AUDIO_BRIDGE_PID)"
  else
    log "audio-bridge: AAudio stream did not open early (see logs/audio-bridge.log)"
  fi
}

# The Android stream volume (0..150 on HyperOS) scales everything AAudio
# writes, so a low media volume makes the Linux bridge nearly silent.  Raise
# it only for the session while framework services are still alive and save
# the original value for restore once HyperOS is back.
prepare_media_volume() {
  [ "${HYPERLINUX_AUDIO:-0}" = 1 ] || return 0
  [ "${HYPERLINUX_AUDIO_BRIDGE:-1}" = 1 ] || return 0
  command -v cmd >/dev/null 2>&1 || return 0
  _cur=$(cmd audio get-stream-volume 3 2>/dev/null | sed -n 's/.*->[[:space:]]*\([0-9][0-9]*\).*/\1/p' | tail -n 1)
  _max=$(cmd audio get-max-volume 3 2>/dev/null | sed -n 's/.*->[[:space:]]*\([0-9][0-9]*\).*/\1/p' | tail -n 1)
  case "$_cur" in ''|*[!0-9]*) log "audio-bridge: could not read Android media volume; leaving unchanged"; return 0 ;; esac
  case "$_max" in ''|*[!0-9]*) _max=150 ;; esac
  _want="${HYPERLINUX_MEDIA_VOLUME:-90}"
  case "$_want" in ''|*[!0-9]*) _want=90 ;; esac
  [ "$_want" -gt "$_max" ] && _want="$_max"
  if [ "$_cur" -lt "$_want" ]; then
    printf '%s\n' "$_cur" > "$STAGE/logs/media-volume.orig" 2>/dev/null || true
    cmd audio set-volume 3 "$_want" >/dev/null 2>&1 || true
    log "audio-bridge: Android media volume raised $_cur -> $_want (max $_max) for session"
  else
    rm -f "$STAGE/logs/media-volume.orig" 2>/dev/null || true
    log "audio-bridge: Android media volume $_cur (max $_max) already usable"
  fi
}

restore_media_volume() {
  _f="$STAGE/logs/media-volume.orig"
  [ -f "$_f" ] || return 0
  _orig=$(tr -d ' \t\r\n' < "$_f" 2>/dev/null || true)
  rm -f "$_f" 2>/dev/null || true
  case "$_orig" in ''|*[!0-9]*) return 0 ;; esac
  if command -v cmd >/dev/null 2>&1; then
    cmd audio set-volume 3 "$_orig" >/dev/null 2>&1 || true
    log "audio-bridge: restored Android media volume to $_orig"
  fi
}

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

  # Remove any private route rule/table left by a crashed session before
  # touching anything, so HyperOS traffic is never policed by a stale table.
  cleanup_network
  if [ -f "$STAGE/logs/hangkick.pid" ]; then
    _hk=$(tr -d ' \t\r\n' < "$STAGE/logs/hangkick.pid" 2>/dev/null || true)
    case "$_hk" in
      ''|*[!0-9]*) ;;
      *)
        if [ -r "/proc/$_hk/cmdline" ] &&
           tr '\0' ' ' < "/proc/$_hk/cmdline" 2>/dev/null | grep -q 'hyperlinux-hang-kick'; then
          kill "$_hk" 2>/dev/null || true
        fi
        ;;
    esac
    rm -f "$STAGE/logs/hangkick.pid" 2>/dev/null || true
  fi
  release_telephony 2>/dev/null || true
  release_framework_frozen 2>/dev/null || true
  release_bt_frozen 2>/dev/null || true
  # A reboot/crash can leave a stale demura.env from the dead session; never
  # apply it against HyperOS's current KMS state.
  if [ -f "$STAGE/logs/demura.env" ] &&
     { [ "$(tprop init.svc.surfaceflinger)" = running ] ||
       [ "$(tprop init.svc.vendor.qti.hardware.display.composer)" = running ]; }; then
    rm -f "$STAGE/logs/demura.env" "$STAGE/logs/demura.env.meta" 2>/dev/null || true
  fi
  for _pf in "$STAGE/logs/netdbus.pid" "$STAGE/logs/dbus.pid"; do
    if [ -f "$_pf" ]; then
      _np=$(tr -d ' \t\r\n' < "$_pf" 2>/dev/null || true)
      case "$_np" in
        ''|*[!0-9]*) ;;
        *)
          if [ -r "/proc/$_np/cmdline" ]; then
            _npc=$(tr '\0' ' ' < "/proc/$_np/cmdline" 2>/dev/null || true)
            case "$_pf" in
              *netdbus.pid) printf '%s' "$_npc" | grep -q 'network-dbus.py' && kill "$_np" 2>/dev/null || true ;;
              *dbus.pid) printf '%s' "$_npc" | grep -q 'dbus-daemon' && kill "$_np" 2>/dev/null || true ;;
            esac
          fi
          ;;
      esac
      rm -f "$_pf" 2>/dev/null || true
    fi
  done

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
    HYPERLINUX_SESSION_TIMEOUT="${HYPERLINUX_SESSION_TIMEOUT:-0}" \
    HYPERLINUX_CHORD_MS="${HYPERLINUX_CHORD_MS:-1000}" \
    DENIAL_LIBINPUT_PATH="${DENIAL_LIBINPUT_PATH:-0}" \
    HYPERLINUX_CAMERA_BRIDGE="${HYPERLINUX_CAMERA_BRIDGE:-0}" \
    HYPERLINUX_DEMURA="${HYPERLINUX_DEMURA:-0}" \
    HYPERLINUX_DPMS_CYCLE="${HYPERLINUX_DPMS_CYCLE:-0}" \
    HYPERLINUX_NETWORK="${HYPERLINUX_NETWORK:-1}" \
    HYPERLINUX_HANKKICK="${HYPERLINUX_HANKKICK:-1}" \
    HYPERLINUX_NETDBUS="${HYPERLINUX_NETDBUS:-1}" \
    HYPERLINUX_KEEP_FRAMEWORK="${HYPERLINUX_KEEP_FRAMEWORK:-0}" \
    HYPERLINUX_FREEZE_TELEPHONY="${HYPERLINUX_FREEZE_TELEPHONY:-0}" \
    HYPERLINUX_FREEZE_FRAMEWORK="${HYPERLINUX_FREEZE_FRAMEWORK:-0}" \
    HYPERLINUX_PRE_DPMS="${HYPERLINUX_PRE_DPMS:-0}" \
    HYPERLINUX_SCALE="${HYPERLINUX_SCALE:-}" \
    HYPERLINUX_BT="${HYPERLINUX_BT:-0}" \
    HYPERLINUX_BT_PROBE="${HYPERLINUX_BT_PROBE:-0}" \
    HYPERLINUX_BT_VERBOSE="${HYPERLINUX_BT_VERBOSE:-0}" \
    HYPERLINUX_AUDIO="${HYPERLINUX_AUDIO:-0}" \
    HYPERLINUX_AUDIO_BRIDGE="${HYPERLINUX_AUDIO_BRIDGE:-1}" \
    HYPERLINUX_MEDIA_VOLUME="${HYPERLINUX_MEDIA_VOLUME:-90}" \
    HYPERLINUX_BAREBONES="${HYPERLINUX_BAREBONES:-0}" \
    HYPERLINUX_BAREBONES_KEEP_PKGS="${HYPERLINUX_BAREBONES_KEEP_PKGS:-com.angelokimhui.hyperlinux}" \
    HYPERLINUX_XWAYLAND="${HYPERLINUX_XWAYLAND:-0}" \
    HYPERLINUX_LOG_SYNC="${HYPERLINUX_LOG_SYNC:-1}" \
    HYPERLINUX_VULKAN_NO_DRM_NODE="${HYPERLINUX_VULKAN_NO_DRM_NODE:-1}" \
    HYPERLINUX_DENIAL_PLANES="${HYPERLINUX_DENIAL_PLANES:-off}" \
    HYPERLINUX_DENIAL_NO_RT="${HYPERLINUX_DENIAL_NO_RT:-1}" \
    HYPERLINUX_FORCE_8BIT="${HYPERLINUX_FORCE_8BIT:-0}" \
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
  # Clear any leftover stacked mounts from a crashed session or a dev shell
  # before laying down a clean set of binds and a fresh /run tmpfs.
  umount_rootfs
  mkdir -p "$R/dev" "$R/proc" "$R/sys" "$R/dev/pts" "$R/run" "$R/tmp" "$R/mnt/host"
  mount -o bind /dev "$R/dev" 2>/dev/null || true
  mount -o bind /proc "$R/proc" 2>/dev/null || true
  mount -o bind /sys "$R/sys" 2>/dev/null || true
  mount -o bind "$STAGE" "$R/mnt/host" 2>/dev/null || true
  mount -t devpts devpts "$R/dev/pts" 2>/dev/null || true
  mount -t tmpfs tmpfs "$R/run" 2>/dev/null || true
  chmod 1777 "$R/tmp" 2>/dev/null || true
  mkdir -p "$R/tmp/.X11-unix" "$R/tmp/.ICE-unix" 2>/dev/null || true
  chmod 1777 "$R/tmp/.X11-unix" "$R/tmp/.ICE-unix" 2>/dev/null || true
  mkdir -p "$R/run/user/0"
  chmod 700 "$R/run/user/0"
  mkdir -p "$R/root/.config/denial" 2>/dev/null || true
}

umount_rootfs() {
  # enter.sh or older sessions may have stacked mounts on the same target
  # (each mount -t tmpfs/bind adds a layer); peel every layer so a fresh
  # session never inherits a hidden /run or stale bind mount.
  for _m in "$R/run" "$R/dev/pts" "$R/mnt/host" "$R/sys" "$R/proc" "$R/dev"; do
    _i=0
    while [ "$_i" -lt 16 ] && grep -Fq " $_m " /proc/mounts 2>/dev/null; do
      umount "$_m" 2>/dev/null || break
      _i=$((_i + 1))
    done
  done
}

# Denial runs as root in the chroot, so denial-session treats the writable
# /root/.config/denial/outputs.conf as direct user state (the /etc drop-in is
# ignored in that case). Install the current stage config before each start
# and also keep the system drop-in for non-root sessions.
install_output_config() {
  _src="$STAGE/custom/rootfs/90-hyperlinux.conf"
  [ -f "$_src" ] || { log "udev: no custom outputs config at $_src"; return 0; }
  _dst="$R/root/.config/denial/outputs.conf"
  mkdir -p "$R/root/.config/denial" "$R/etc/denial/outputs.conf.d"
  cp "$_src" "$R/etc/denial/outputs.conf.d/90-hyperlinux.conf"
  chmod 0644 "$R/etc/denial/outputs.conf.d/90-hyperlinux.conf"
  # The root session reads its writable outputs.conf directly. Seed it once
  # from the default, then preserve the user's own scale saved by Denial
  # Settings across sessions. Only ensure mandatory virtual-connector/primary
  # lines without touching an existing DSI-1 scale line.
  if [ ! -f "$_dst" ]; then
    cp "$_src" "$_dst"
    log "outputs: seeded new Denial output config (default scale=2.5)"
  fi
  for _line in 'disabled=Virtual-1' 'disabled=Virtual-2'; do
    grep -Fqx "$_line" "$_dst" 2>/dev/null || printf '%s\n' "$_line" >> "$_dst"
  done
  # Denial rejects duplicate primary= entries; keep exactly one.
  _ptmp="$_dst.tmp"
  awk '!/^primary=/' "$_dst" > "$_ptmp" 2>/dev/null || true
  printf 'primary=DSI-1\n' >> "$_ptmp"
  mv -f "$_ptmp" "$_dst"
  if [ -n "${HYPERLINUX_SCALE:-}" ]; then
    case "${HYPERLINUX_SCALE}" in
      *[!0-9.]*|'') log "outputs: ignoring invalid HYPERLINUX_SCALE=${HYPERLINUX_SCALE}" ;;
      *)
        _tmp="$_dst.tmp"
        grep -v '^scale=DSI-1,' "$_dst" > "$_tmp" 2>/dev/null || true
        printf 'scale=DSI-1,%s\n' "$HYPERLINUX_SCALE" >> "$_tmp"
        mv -f "$_tmp" "$_dst"
        log "outputs: applied HYPERLINUX_SCALE=${HYPERLINUX_SCALE}"
        ;;
    esac
  elif ! grep -q '^scale=DSI-1,' "$_dst" 2>/dev/null; then
    _def=$(grep -m1 '^scale=DSI-1,' "$_src" 2>/dev/null || echo 'scale=DSI-1,2.5')
    printf '%s\n' "$_def" >> "$_dst"
    log "outputs: seeded missing DSI-1 scale from default (${_def})"
  else
    _sc=$(grep -m1 '^scale=DSI-1,' "$_dst" 2>/dev/null | cut -d= -f2 | cut -d, -f2)
    log "outputs: preserving user DSI-1 scale=${_sc:-unknown}"
  fi
  chmod 0644 "$_dst"
  _tool="$STAGE/custom/rootfs/hyperlinux-network-status"
  if [ -f "$_tool" ]; then
    mkdir -p "$R/usr/local/bin"
    cp "$_tool" "$R/usr/local/bin/hyperlinux-network-status" 2>/dev/null || true
    chmod 0755 "$R/usr/local/bin/hyperlinux-network-status" 2>/dev/null || true
  fi
}

# libinput uses a udev context; libudev only considers input devices
# "initialized" when /run/udev/data has a database entry for them. The chroot
# has no udevd, so create minimal database entries (volatile /run tmpfs) for
# every /dev/input/eventN. Without them libinput skips the touchscreen and keys.
setup_chroot_udev() {
  mkdir -p "$R/run/udev/data"
  _usec=$(date +%s 2>/dev/null || echo 0)
  _usec="${_usec}000000"
  _n=0
  for _s in /sys/class/input/event*; do
    [ -e "$_s" ] || continue
    _dev=$(cat "$_s/dev" 2>/dev/null || true)
    case "$_dev" in
      *:*) ;;
      *) continue ;;
    esac
    _maj=${_dev%%:*}
    _min=${_dev##*:}
    _db="$R/run/udev/data/c${_maj}:${_min}"
    _name=$(cat "$_s/device/name" 2>/dev/null || true)
    _key=$(cat "$_s/device/capabilities/key" 2>/dev/null || true)
    _rel=$(cat "$_s/device/capabilities/rel" 2>/dev/null || true)
    _sw=$(cat "$_s/device/capabilities/sw" 2>/dev/null || true)
    {
      echo "E:ID_INPUT=1"
      echo "E:ID_SEAT=seat0"
      echo "G:seat"
      # libinput also needs the input subtype tag; ID_INPUT alone is not enough.
      case "$_name" in
        *[Tt]ouch*|*Touchscreen*)
          echo "E:ID_INPUT_TOUCHSCREEN=1"
          ;;
        *)
          case "$_key" in
            *[1-9a-fA-F]*) echo "E:ID_INPUT_KEY=1" ;;
          esac
          ;;
      esac
      case "$_rel" in
        *[1-9a-fA-F]*) echo "E:ID_INPUT_MOUSE=1" ;;
      esac
      case "$_sw" in
        *[1-9a-fA-F]*) echo "E:ID_INPUT_SWITCH=1" ;;
      esac
      echo "I:$_usec"
      echo "V:1"
    } > "$_db"
    _n=$((_n + 1))
  done
  # WirePlumber/PipeWire's api.alsa.enum.udev skips ALSA cards whose udev
  # database entry lacks SOUND_INITIALIZED. The chroot has no udevd, so create
  # the/card entry explicitly (udev keys non-devnode objects as +sound:cardN).
  _sound_n=0
  for _sc in /sys/class/sound/card*; do
    [ -e "$_sc" ] || continue
    _sname=${_sc##*/}
    {
      echo "E:SOUND_INITIALIZED=1"
      echo "E:ID_SEAT=seat0"
      echo "E:ID_SND=1"
    } > "$R/run/udev/data/+sound:${_sname}"
    _sound_n=$((_sound_n + 1))
  done
  log "udev: initialized minimal /run/udev database for ${_n} input event devices and ${_sound_n} sound card(s)"
}

save_demura_snapshot() {
  [ "${HYPERLINUX_MODE:-denial}" = "denial" ] || { log "demura: skipped in non-denial mode"; return 0; }
  [ "${HYPERLINUX_DEMURA:-0}" = 1 ] || { log "demura: snapshot disabled"; return 0; }
  _dbin="$STAGE/custom/demura/bin/hyperlinux-demura"
  if [ ! -x "$_dbin" ]; then
    log "demura: helper missing at $_dbin; skipping panel calibration snapshot"
    return 0
  fi
  mkdir -p "$STAGE/logs" 2>/dev/null || true
  rm -f "$STAGE/logs/calib.bin" "$STAGE/logs/hfc.bin" "$STAGE/logs/demura.env" "$STAGE/logs/demura.env.meta" 2>/dev/null || true
  : > "$STAGE/logs/demura.log" 2>/dev/null || true
  if "$_dbin" --save-calib "$STAGE/logs/calib.bin" --save-hfc "$STAGE/logs/hfc.bin" >>"$STAGE/logs/demura.log" 2>&1; then
    log "demura: captured live calibration/HFC snapshot (before stopping HyperOS)"
  else
    log "demura: snapshot failed; continuing without demura (see logs/demura.log)"
  fi
}

apply_demura() {
  DEMURA_PLANES=""
  [ "${HYPERLINUX_MODE:-denial}" = "denial" ] || return 0
  [ "${HYPERLINUX_DEMURA:-0}" = 1 ] || return 0
  _dbin="$STAGE/custom/demura/bin/hyperlinux-demura"
  [ -x "$_dbin" ] || return 0
  if [ ! -s "$STAGE/logs/calib.bin" ] || [ ! -s "$STAGE/logs/hfc.bin" ]; then
    log "demura: no fresh snapshot; skipping apply"
    return 0
  fi
  if "$_dbin" --apply "$STAGE/logs/calib.bin" "$STAGE/logs/hfc.bin" "$STAGE/logs/demura.env" >>"$STAGE/logs/demura.log" 2>&1 &&
     [ -s "$STAGE/logs/demura.env.meta" ]; then
    DEMURA_PLANES=$(grep -m1 '^HYPERLINUX_DEMURA_PLANES=' "$STAGE/logs/demura.env" 2>/dev/null | cut -d= -f2-)
    DEMURA_META="/mnt/host/logs/demura.env.meta"
    [ -n "$DEMURA_PLANES" ] && DEMURA_ACTIVE=1
    log "demura: calibration/HFC attached before Denial start (hidden planes=${DEMURA_PLANES:-none}, meta ready)"
  else
    log "demura: apply or runtime metadata failed; cleaning up and continuing without demura (see logs/demura.log)"
    cleanup_demura
  fi
}

cleanup_demura() {
  DEMURA_ACTIVE=0
  DEMURA_META=""
  _dbin="$STAGE/custom/demura/bin/hyperlinux-demura"
  if [ ! -f "$STAGE/logs/demura.env" ]; then
    DEMURA_PLANES=""
    return 0
  fi
  # Never touch KMS planes while HyperOS display services are running (for
  # example after a reboot left a stale demura.env): those are SurfaceFlinger's
  # own HFC planes now.
  if [ "$(tprop init.svc.surfaceflinger)" = running ] ||
     [ "$(tprop init.svc.vendor.qti.hardware.display.composer)" = running ]; then
    log "demura: HyperOS display already running; skipping HFC cleanup"
    rm -f "$STAGE/logs/demura.env" "$STAGE/logs/demura.env.meta" 2>/dev/null || true
    DEMURA_PLANES=""
    return 0
  fi
  _dpid=$(grep -m1 '^HYPERLINUX_DEMURA_PID=' "$STAGE/logs/demura.env" 2>/dev/null | cut -d= -f2)
  case "$_dpid" in
    ''|*[!0-9]*) _dpid="" ;;
  esac
  if [ -n "$_dpid" ] && kill -0 "$_dpid" 2>/dev/null &&
     tr '\0' ' ' < "/proc/$_dpid/cmdline" 2>/dev/null | grep -q 'hyperlinux-demura'; then
    kill -TERM "$_dpid" 2>/dev/null || true
    _i=0
    while [ "$_i" -lt 30 ] && kill -0 "$_dpid" 2>/dev/null; do
      sleep 0.1
      _i=$((_i + 1))
    done
    if kill -0 "$_dpid" 2>/dev/null; then
      kill -KILL "$_dpid" 2>/dev/null || true
      log "demura: holder $_dpid did not exit cleanly; killed"
    else
      log "demura: holder $_dpid detached HFC skip planes/framebuffers before HyperOS restart"
    fi
    rm -f "$STAGE/logs/demura.env" "$STAGE/logs/demura.env.meta" 2>/dev/null || true
    DEMURA_PLANES=""
    return 0
  fi
  if [ -x "$_dbin" ]; then
    if "$_dbin" --cleanup "$STAGE/logs/demura.env" >>"$STAGE/logs/demura.log" 2>&1; then
      log "demura: detached HFC skip planes/framebuffer before HyperOS restart"
    else
      log "demura: cleanup failed; HyperOS display restart will reset planes (see logs/demura.log)"
    fi
  fi
  rm -f "$STAGE/logs/demura.env" "$STAGE/logs/demura.env.meta" 2>/dev/null || true
  DEMURA_PLANES=""
}

log_network_state() {
  _label="$1"
  _log="$STAGE/logs/network.log"
  mkdir -p "$STAGE/logs" 2>/dev/null || true
  {
    echo "=== $_label $(date 2>/dev/null || echo '--:--:--') ==="
    ip -o addr 2>/dev/null | grep -E 'inet ' || true
    ip route 2>/dev/null || true
    echo "-- policy rules (head) --"
    ip rule 2>/dev/null | head -15 || true
    echo "-- table 51820 --"
    ip route show table 51820 2>/dev/null || true
    echo "-- resolv.conf --"
    cat "$R/etc/resolv.conf" 2>/dev/null || true
    echo "-- services --"
    echo "wlan0=$(cat /sys/class/net/wlan0/operstate 2>/dev/null || echo unknown) rmnet_data2=$(cat /sys/class/net/rmnet_data2/operstate 2>/dev/null || echo unknown) netd=$(tprop init.svc.netd) wificond=$(tprop init.svc.wificond) wpa=$(tprop init.svc.wpa_supplicant)"
  } >> "$_log" 2>&1 || true
  log "network: $_label logged to $_log"
}

# Capture the live Android DNS servers for the chroot and log network state.
# The Linux session shares Android's network namespace and IP routes, but
# netd's resolver is tied to the stopped framework; resolv.conf needs real
# nameservers (local router DNS first, public fallback).
prepare_network() {
  mkdir -p "$STAGE/logs" "$STAGE/network" "$R/etc"
  if [ "${HYPERLINUX_NETWORK:-1}" = 1 ] && [ -x "$NETWORK_BIN" ]; then
    if ! "$NETWORK_BIN" --prepare "$STAGE" "$R" >>"$STAGE/logs/network.log" 2>&1; then
      log "network: prepare helper failed; falling back to DNS snapshot"
    fi
  fi
  if [ ! -s "$STAGE/network/dns" ] && [ "${HYPERLINUX_NETWORK:-1}" = 1 ]; then
    _dns=$(dumpsys connectivity 2>/dev/null |
      sed -n 's/.*DnsAddresses: \[\([^]]*\)\].*/\1/p' |
      tr ' ,' '\n\n' | grep -E '^/[0-9A-Fa-f:.]+$' |
      while IFS= read -r _a; do printf '%s\n' "${_a#/}"; done |
      sort -u || true)
    {
      for _a in $_dns; do echo "nameserver $_a"; done
      echo "nameserver 1.1.1.1"
      echo "nameserver 8.8.8.8"
    } > "$STAGE/network/dns"
  fi
  if [ ! -s "$STAGE/network/dns" ]; then
    printf 'nameserver 1.1.1.1\nnameserver 8.8.8.8\n' > "$STAGE/network/dns"
  fi
}

apply_network() {
  mkdir -p "$R/etc" "$R/run/hyperlinux/network" "$R/etc/hyperlinux"
  if [ "${HYPERLINUX_NETWORK:-1}" = 1 ] && [ -x "$NETWORK_BIN" ]; then
    "$NETWORK_BIN" --apply "$STAGE" "$R" >>"$STAGE/logs/network.log" 2>&1 ||
      log "network: apply helper failed; writing DNS/state fallback"
  fi
  {
    echo "# HyperLinux: DNS captured from Android connectivity before takeover"
    cat "$STAGE/network/dns" 2>/dev/null || printf 'nameserver 1.1.1.1\nnameserver 8.8.8.8\n'
  } > "$R/etc/resolv.conf"
  chmod 0644 "$R/etc/resolv.conf"
  for _f in state.json wifi.json cellular.json cellular.bin status.txt plan dns; do
    [ -f "$STAGE/network/$_f" ] || continue
    cp "$STAGE/network/$_f" "$R/run/hyperlinux/network/$_f" 2>/dev/null || true
    cp "$STAGE/network/$_f" "$R/etc/hyperlinux/$_f" 2>/dev/null || true
  done
  sync 2>/dev/null || true
  log_network_state "session-start"
}

cleanup_network() {
  if [ "${HYPERLINUX_NETWORK:-1}" = 1 ] && [ -x "$NETWORK_BIN" ]; then
    "$NETWORK_BIN" --cleanup "$STAGE" "$R" >>"$STAGE/logs/network.log" 2>&1 ||
      log "network: cleanup helper failed"
  fi
}

# Experimental: cycle the panel before Denial shows UI. With SF/composer
# stopped there is no DRM master, so modetest can set the DSI-1 connector's
# DPMS property to Off; Denial's normal startup then powers it on fresh,
# making the off/on cycle happen while the screen is still black instead of
# flickering after the desktop appears.
pre_denial_dpms() {
  [ "${HYPERLINUX_PRE_DPMS:-0}" = 1 ] || return 0
  [ "${HYPERLINUX_MODE:-denial}" = "denial" ] || return 0
  if [ "${DEMURA_ACTIVE:-0}" = 1 ]; then
    log "display: demura active; skipping pre-Denial DPMS (validate separately)"
    return 0
  fi
  [ -x "$R/usr/bin/modetest" ] || { log "display: modetest missing; skipping pre-Denial DPMS"; return 0; }
  _cl=$(chroot "$R" /usr/bin/env -i PATH="$CHROOT_PATH" HOME=/root /usr/bin/modetest -M msm_drm -c 2>&1 || true)
  _cid=$(printf '%s\n' "$_cl" | awk '$1 ~ /^[0-9]+$/ && /DSI-1/ {print $1; exit}')
  if [ -z "$_cid" ]; then
    log "display: pre-DPMS could not find DSI-1 connector; skipping"
    return 0
  fi
  log "display: pre-DPMS powering off DSI-1 connector $_cid before Denial starts"
  if chroot "$R" /usr/bin/env -i PATH="$CHROOT_PATH" HOME=/root /usr/bin/modetest -M msm_drm -w "$_cid:DPMS:3" \
      >"$STAGE/logs/pre-dpms.log" 2>&1 &&
     ! grep -aqE 'failed to set|not found|No such|cannot' "$STAGE/logs/pre-dpms.log"; then
    log "display: pre-DPMS off accepted (panel dark until Denial powers on)"
  else
    log "display: pre-DPMS modetest off failed (see logs/pre-dpms.log)"
  fi
}

network_self_test() {
  [ "${HYPERLINUX_NETWORK:-1}" = 1 ] || return 0
  {
    echo "=== self-test $(date 2>/dev/null || echo '--:--:--') ==="
    chroot "$R" /usr/bin/env -i PATH="$CHROOT_PATH" HOME=/root /usr/bin/ip route get 1.1.1.1 2>&1 || true
    chroot "$R" /usr/bin/env -i PATH="$CHROOT_PATH" HOME=/root /usr/bin/python3 - <<'PYNET' 2>&1 || true
import socket, struct
for host, port in (("1.1.1.1", 80), ("8.8.8.8", 53)):
    try:
        s = socket.create_connection((host, port), timeout=2)
        print(f"tcp {host}:{port} ok {s.getsockname()[0]}")
        s.close()
    except Exception as e:
        print(f"tcp {host}:{port} FAIL {e!r}")
ns = None
try:
    for line in open("/etc/resolv.conf"):
        f = line.split()
        if len(f) >= 2 and f[0] == "nameserver":
            try:
                socket.inet_aton(f[1]); ns = f[1]; break
            except OSError:
                pass
except Exception:
    pass
if ns:
    try:
        tid = 0x4859
        q = struct.pack("!HHHHHH", tid, 0x0100, 1, 0, 0, 0)
        for part in "example.com".split("."):
            q += bytes([len(part)]) + part.encode()
        q += b"\0" + struct.pack("!HH", 1, 1)
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.settimeout(2)
        s.sendto(q, (ns, 53))
        d, _ = s.recvfrom(512)
        rcode = d[3] & 0xF
        an = struct.unpack("!H", d[6:8])[0]
        print(f"dns example.com via {ns} rcode={rcode} answers={an}")
        s.close()
    except Exception as e:
        print(f"dns via {ns} FAIL {e!r}")
else:
    print("dns FAIL no IPv4 nameserver in /etc/resolv.conf")
PYNET
  } >> "$STAGE/logs/network.log" 2>&1
  _st=$(tail -n 12 "$STAGE/logs/network.log" | grep -cE ' ok |dns example.com' || true)
  if [ "$_st" -gt 0 ]; then
    log "network: self-test connected (see logs/network.log)"
  else
    log "network: self-test failed (see logs/network.log)"
  fi
}

CHROOT_PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin

# ---- Denial session ------------------------------------------------------

SESSION_PID=""
CHORD_PID=""
CAMERA_PID=""
UI_STOPPED=0
RESTORING=0

stop_session() {
  if [ -n "${CHORD_PID:-}" ]; then
    kill -TERM -"$CHORD_PID" 2>/dev/null || kill -TERM "$CHORD_PID" 2>/dev/null || true
    CHORD_PID=""
  fi
  if [ -n "${CAMERA_PID:-}" ]; then
    kill -TERM -"$CAMERA_PID" 2>/dev/null || kill -TERM "$CAMERA_PID" 2>/dev/null || true
    wait "$CAMERA_PID" 2>/dev/null || true
    CAMERA_PID=""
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
  stop_audio
  stop_session_dbus
  stop_network_dbus
}

start_camera_bridge() {
  [ "${HYPERLINUX_CAMERA_BRIDGE:-0}" = 1 ] || return 0
  _cbin="$STAGE/custom/camera/bin/hyperlinux-camera"
  if [ ! -x "$_cbin" ]; then
    log "camera: bridge requested but $_cbin is missing"
    return 0
  fi
  _clog="$STAGE/logs/camera.log"
  rm -f "$STAGE/logs/camera.sock" 2>/dev/null || true
  setsid "$_cbin" --bridge "$STAGE/logs/camera.sock" </dev/null >>"$_clog" 2>&1 &
  CAMERA_PID=$!
  log "camera: bridge started pid=$CAMERA_PID (socket $STAGE/logs/camera.sock)"
}

# One-time startup DPMS off/on through Denial's wlr-output-power-management.
# On this panel the cold HyperOS->Denial handoff can leave a full-width
# 20-40px noise band; a DPMS off/on cycle (proven by the 21:03 session, where
# idle lock powered DSI-1 off and settings reload powered it back on) clears
# it while keeping the same XR30 scanout path. wlopm is optional; skip if
# missing.
cycle_display_power() {
  [ "${HYPERLINUX_DPMS_CYCLE:-0}" = 1 ] || return 0
  [ "${HYPERLINUX_MODE:-denial}" = "denial" ] || return 0
  if [ "${DEMURA_ACTIVE:-0}" = 1 ]; then
    log "display: demura active; skipping startup DPMS cycle (validate separately)"
    return 0
  fi
  [ -x "$R/usr/bin/wlopm" ] || { log "display: wlopm missing; skipping startup DPMS cycle"; return 0; }
  _w=""
  _i=0
  while [ "$_i" -lt 80 ]; do
    kill -0 "$SESSION_PID" 2>/dev/null || return 0
    _w=$(ls "$R/run/user/0"/wayland-* 2>/dev/null | grep -v '\.lock$' | head -n 1)
    [ -n "$_w" ] && [ -S "$_w" ] && break
    sleep 0.1
    _i=$((_i + 1))
  done
  [ -n "$_w" ] || { log "display: no Wayland socket; skipping DPMS cycle"; return 0; }
  _wn=${_w##*/}
  _c_run() {
    chroot "$R" /usr/bin/env -i PATH="$CHROOT_PATH" HOME=/root \
      XDG_RUNTIME_DIR=/run/user/0 WAYLAND_DISPLAY="$_wn" "$@" 2>/dev/null
  }
  # Wait until the control socket answers and the shell has settled. Toggling
  # the panel ~2.5s after socket creation blacked it out: the wake gate waits
  # for Flutter's lock-layout acknowledgement, which was not ready yet.
  _i=0
  while [ "$_i" -lt 100 ]; do
    kill -0 "$SESSION_PID" 2>/dev/null || return 0
    if _c_run /usr/bin/denialctl --json status >/dev/null 2>&1; then break; fi
    sleep 0.1
    _i=$((_i + 1))
  done
  sleep 5
  # Wait for the initial output power-on (it can lag the control socket,
  # especially under load, and a one-shot check skipped the band fix).
  _ready=0
  _i=0
  while [ "$_i" -lt 60 ]; do
    kill -0 "$SESSION_PID" 2>/dev/null || return 0
    _out=$(_c_run /usr/bin/denialctl --json outputs || true)
    if printf '%s' "$_out" | grep -Eq '"powered"[[:space:]]*:[[:space:]]*true'; then
      _ready=1
      break
    fi
    sleep 0.2
    _i=$((_i + 1))
  done
  if [ "$_ready" != 1 ]; then
    log "display: DSI-1 not powered before cycle; skipping DPMS cycle"
    return 0
  fi
  if ! _c_run /usr/bin/wlopm --off DSI-1; then
    log "display: wlopm power-off failed; skipping DPMS cycle"
    return 0
  fi
  # Wait briefly for Denial to apply power-off, then send power-on at once and
  # poll for the fresh wake frame instead of sleeping fixed seconds. The old
  # 1s sleeps made the blackout feel ~5s and falsely declared attempt 1 failed
  # before the wake frame had been submitted.
  _i=0
  while [ "$_i" -lt 12 ]; do
    sleep 0.1
    _out=$(_c_run /usr/bin/denialctl --json outputs || true)
    if ! printf '%s' "$_out" | grep -Eq '"powered"[[:space:]]*:[[:space:]]*true'; then
      break
    fi
    _i=$((_i + 1))
  done
  _ok=0
  _try=1
  while [ "$_try" -le 4 ]; do
    _c_run /usr/bin/wlopm --on DSI-1 || true
    _i=0
    while [ "$_i" -lt 12 ]; do
      sleep 0.1
      _out=$(_c_run /usr/bin/denialctl --json outputs || true)
      if printf '%s' "$_out" | grep -Eq '"powered"[[:space:]]*:[[:space:]]*true'; then
        _ok=1
        break
      fi
      _i=$((_i + 1))
    done
    [ "$_ok" = 1 ] && break
    log "display: DSI-1 still powered off after wlopm --on (attempt $_try/4)"
    _try=$((_try + 1))
  done
  if [ "$_ok" = 1 ]; then
    log "display: cycled DSI-1 DPMS off/on and verified output powered on"
  else
    log "display: failed to power DSI-1 back on after DPMS cycle; returning to HyperOS"
    : > "$RETURN_FILE" 2>/dev/null || true
  fi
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
        DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/0/bus PULSE_RUNTIME_PATH=/run/user/0/pulse \
        DENIAL_LIBINPUT_PATH="${DENIAL_LIBINPUT_PATH:-0}" \
        HYPERLINUX_DEMURA_PLANES="${DEMURA_PLANES:-}" \
        HYPERLINUX_DEMURA_META="${DEMURA_META:-}" \
        HYPERLINUX_VULKAN_NO_DRM_NODE="${HYPERLINUX_VULKAN_NO_DRM_NODE:-1}" \
        DENIAL_PLANES="${HYPERLINUX_DENIAL_PLANES:-off}" \
        DENIAL_NO_RT="${HYPERLINUX_DENIAL_NO_RT:-1}" \
        HYPERLINUX_FORCE_8BIT="${HYPERLINUX_FORCE_8BIT:-0}" \
        RUST_LOG="${HYPERLINUX_RUST_LOG:-denial=info,smithay=warn,smithay::backend::libinput=info}" \
        /usr/bin/deniald --device /dev/dri/card0 --output-config /root/.config/denial/outputs.conf \
        --software-rendering >>"$DENIAL_LOG" 2>&1 &
    else
      setsid chroot "$R" /usr/bin/env -i \
        PATH="$CHROOT_PATH" HOME=/root LANG=C.UTF-8 TERM=linux \
        XDG_RUNTIME_DIR=/run/user/0 LIBSEAT_BACKEND=builtin SEATD_VTBOUND=0 \
        DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/0/bus PULSE_RUNTIME_PATH=/run/user/0/pulse \
        DENIAL_LIBINPUT_PATH="${DENIAL_LIBINPUT_PATH:-0}" \
        HYPERLINUX_DEMURA_PLANES="${DEMURA_PLANES:-}" \
        HYPERLINUX_DEMURA_META="${DEMURA_META:-}" \
        HYPERLINUX_VULKAN_NO_DRM_NODE="${HYPERLINUX_VULKAN_NO_DRM_NODE:-1}" \
        DENIAL_PLANES="${HYPERLINUX_DENIAL_PLANES:-off}" \
        DENIAL_NO_RT="${HYPERLINUX_DENIAL_NO_RT:-1}" \
        HYPERLINUX_FORCE_8BIT="${HYPERLINUX_FORCE_8BIT:-0}" \
        MESA_LOADER_DRIVER_OVERRIDE=zink \
        VK_DRIVER_FILES=/usr/share/vulkan/icd.d/freedreno_icd.aarch64.json \
        RUST_LOG="${HYPERLINUX_RUST_LOG:-denial=info,smithay=warn,smithay::backend::libinput=info}" \
        /usr/bin/deniald --device /dev/dri/card0 --output-config /root/.config/denial/outputs.conf \
        >>"$DENIAL_LOG" 2>&1 &
    fi
    SESSION_PID=$!
    return 0
  fi
  _args="--no-polkit-agent"
  # Xwayland is present in the rootfs and lets X11 apps (thunar, mousepad, ...)
  # run under Denial. Set HYPERLINUX_XWAYLAND=0 to keep the old X-free session.
  if [ "${HYPERLINUX_XWAYLAND:-0}" != 1 ]; then
    _args="$_args --no-xwayland"
  fi
  if [ "${HYPERLINUX_SOFTWARE:-0}" = 1 ]; then
    _args="$_args --software-rendering"
  fi
  log "starting denial-session (profile=mobile software=${HYPERLINUX_SOFTWARE:-0})"
  if [ "${HYPERLINUX_SOFTWARE:-0}" = 1 ]; then
    # shellcheck disable=SC2086
    setsid chroot "$R" /usr/bin/env -i \
      PATH="$CHROOT_PATH" HOME=/root LANG=C.UTF-8 TERM=linux \
      XDG_RUNTIME_DIR=/run/user/0 XDG_CURRENT_DESKTOP=Denial XDG_SESSION_DESKTOP=denial XDG_SESSION_TYPE=wayland \
      DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/0/bus PULSE_RUNTIME_PATH=/run/user/0/pulse \
      MOZ_ENABLE_WAYLAND=1 \
      LIBSEAT_BACKEND=builtin SEATD_VTBOUND=0 \
      DENIAL_LIBINPUT_PATH="${DENIAL_LIBINPUT_PATH:-0}" \
      HYPERLINUX_DEMURA_PLANES="${DEMURA_PLANES:-}" \
      HYPERLINUX_DEMURA_META="${DEMURA_META:-}" \
      HYPERLINUX_VULKAN_NO_DRM_NODE="${HYPERLINUX_VULKAN_NO_DRM_NODE:-1}" \
      DENIAL_PLANES="${HYPERLINUX_DENIAL_PLANES:-off}" \
      DENIAL_NO_RT="${HYPERLINUX_DENIAL_NO_RT:-1}" \
      HYPERLINUX_FORCE_8BIT="${HYPERLINUX_FORCE_8BIT:-0}" \
      DENIAL_DRM_DEVICE=/dev/dri/card0 DENIAL_RENDER_DEVICE=/dev/dri/card0 \
      DENIAL_SHELL_PROFILE=mobile DENIAL_POLKIT_AGENT=0 \
      RUST_LOG="${HYPERLINUX_RUST_LOG:-denial=info,smithay=warn,smithay::backend::libinput=info}" \
      /usr/bin/denial-session $_args >>"$DENIAL_LOG" 2>&1 &
  else
    # shellcheck disable=SC2086
    setsid chroot "$R" /usr/bin/env -i \
      PATH="$CHROOT_PATH" HOME=/root LANG=C.UTF-8 TERM=linux \
      XDG_RUNTIME_DIR=/run/user/0 XDG_CURRENT_DESKTOP=Denial XDG_SESSION_DESKTOP=denial XDG_SESSION_TYPE=wayland \
      DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/0/bus PULSE_RUNTIME_PATH=/run/user/0/pulse \
      MOZ_ENABLE_WAYLAND=1 \
      LIBSEAT_BACKEND=builtin SEATD_VTBOUND=0 \
      DENIAL_LIBINPUT_PATH="${DENIAL_LIBINPUT_PATH:-0}" \
      HYPERLINUX_DEMURA_PLANES="${DEMURA_PLANES:-}" \
      HYPERLINUX_DEMURA_META="${DEMURA_META:-}" \
      HYPERLINUX_VULKAN_NO_DRM_NODE="${HYPERLINUX_VULKAN_NO_DRM_NODE:-1}" \
      DENIAL_PLANES="${HYPERLINUX_DENIAL_PLANES:-off}" \
      DENIAL_NO_RT="${HYPERLINUX_DENIAL_NO_RT:-1}" \
      HYPERLINUX_FORCE_8BIT="${HYPERLINUX_FORCE_8BIT:-0}" \
      MESA_LOADER_DRIVER_OVERRIDE=zink \
      VK_DRIVER_FILES=/usr/share/vulkan/icd.d/freedreno_icd.aarch64.json \
      DENIAL_DRM_DEVICE=/dev/dri/card0 DENIAL_RENDER_DEVICE=/dev/dri/card0 \
      DENIAL_SHELL_PROFILE=mobile DENIAL_POLKIT_AGENT=0 \
      RUST_LOG="${HYPERLINUX_RUST_LOG:-denial=info,smithay=warn,smithay::backend::libinput=info}" \
      /usr/bin/denial-session $_args >>"$DENIAL_LOG" 2>&1 &
  fi
  SESSION_PID=$!
}

start_return_chord() {
  [ -n "$(ls /dev/input/event* 2>/dev/null || true)" ] || return 0
  CHORD_LOG="$STAGE/logs/chord.log"
  rm -f "$CHORD_LOG" 2>/dev/null || true
  CHORD_BIN="$STAGE/custom/return-chord/bin/hyperlinux-return-chord"
  if [ -x "$CHORD_BIN" ]; then
    setsid "$CHORD_BIN" "$RETURN_FILE" "${HYPERLINUX_CHORD_MS:-1000}" </dev/null >>"$CHORD_LOG" 2>&1 &
    CHORD_PID=$!
    return 0
  fi
  log "warning: $CHORD_BIN missing; falling back to getevent chord monitor"
  # Fallback monitor runs in its own session/process group so stop_session can
  # kill it with a negative PID without touching the supervisor's group.
  setsid sh -c '
    RF="$1"
    ( for d in /dev/input/event*; do
        [ -e "$d" ] || continue
        /system/bin/getevent -l "$d" 2>&1 &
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
  ' sh "$RETURN_FILE" </dev/null >>"$CHORD_LOG" 2>&1 &
  CHORD_PID=$!
}

restore_hyperos() {
  log "restoring HyperOS..."
  stop_log_sync
  rm -f "$RETURN_FILE" 2>/dev/null || true
  stop_session
  cleanup_demura
  cleanup_bluetooth
  cleanup_network
  umount_rootfs
  release_telephony
  if { [ "${HYPERLINUX_KEEP_FRAMEWORK:-0}" = 1 ] || [ "${FRAMEWORK_FROZEN:-0}" = 1 ]; } && pidof_ok system_server; then
    log "stopping retained/frozen HyperOS framework before clean display/framework restart"
    setprop ctl.stop zygote 2>/dev/null || true
    _i=0
    while [ "$_i" -lt 50 ] && pidof_ok system_server; do
      sleep 0.1
      _i=$((_i + 1))
    done
    if pidof_ok system_server; then
      for _p in $(pidof system_server 2>/dev/null); do kill -KILL "$_p" 2>/dev/null || true; done
      sleep 0.5
    fi
    setprop ctl.stop surfaceflinger 2>/dev/null || true
    release_framework_frozen
  else
    release_framework_frozen
  fi
  if [ "${UI_STOPPED:-0}" = 1 ]; then
    if start_hyperos_ui; then
      log_network_state "after-restore"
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
  restore_media_volume
  barebones_restore_services
  stop_hangkick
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
  CHORD_RESTARTS=0
  CAMERA_PID=""
  HANGKICK_PID=""
  DBUS_PID=""
  NETDBUS_PID=""
  SESSION_DBUS_PID=""
  AUDIO_PIPEWIRE_PID=""
  AUDIO_WIREPLUMBER_PID=""
  AUDIO_PULSE_PID=""
  AUDIO_BRIDGE_PID=""
  BT_TAKEOVER=0
  BT_HCI_PID=""
  DEMURA_PLANES=""
  DEMURA_META=""
  DEMURA_ACTIVE=0
  DEMURA_RETRY=0
  UI_STOPPED=0
  RESTORING=0
  KEEP_SS_PID=""
  FRAMEWORK_FROZEN=0
  log "takeover supervisor $VERSION starting (pid $$, stage $STAGE, mode=${HYPERLINUX_MODE:-denial})"
  rm -f "$RETURN_FILE" "$OK_FILE" "$STAGE/logs/session.pid" "$SESSION_FILE" "$PID_FILE" "$STAGE/logs/barebones.stopped" 2>/dev/null || true
  echo $$ > "$PID_FILE"
  : > "$SESSION_FILE"
  start_log_sync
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

  log_network_state "before-takeover"
  prepare_network
  prepare_bluetooth
  start_hangkick
  save_demura_snapshot
  # Prepare Android media volume and open AudioTrack/AAudio while HyperOS
  # framework services are still alive.
  prepare_media_volume
  start_audio_bridge_early
  # Arm the return chord before stopping anything so it is live immediately.
  start_return_chord
  if [ "${HYPERLINUX_KEEP_FRAMEWORK:-0}" = 1 ]; then
    # Experimental: keeping system_server/zygote alive preserves the telephony
    # data call (cellular PDN) and wpa_supplicant association; stopping only
    # SurfaceFlinger/composer still frees DRM/KMS for Denial. Hang-kick runs as
    # a safety net in case system_server dies while its display is gone.
    log "keeping HyperOS framework alive (network/telephony path stays up); stopping display owners only"
    set -- $(pidof system_server 2>/dev/null)
    KEEP_SS_PID="${1:-}"
  elif [ "${HYPERLINUX_FREEZE_FRAMEWORK:-0}" = 1 ]; then
    pause_wpa_supplicant
    freeze_framework
    log "freezing HyperOS framework (system_server+phone) and stopping display owners (SurfaceFlinger, composer)"
    FRAMEWORK_FROZEN=1
  else
    pause_wpa_supplicant
    if [ "${HYPERLINUX_FREEZE_TELEPHONY:-0}" = 1 ]; then
      freeze_telephony
    fi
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
    if [ -f "$STAGE/logs/telephony.frozen" ]; then
      _alive=""
      while IFS= read -r _tp; do
        case "$_tp" in ''|*[!0-9]*) continue ;; esac
        if kill -0 "$_tp" 2>/dev/null; then _alive="${_alive:+$_alive }$_tp"; fi
      done < "$STAGE/logs/telephony.frozen"
      log "telephony: frozen PIDs alive after framework stop: ${_alive:-none}"
    fi
  fi
  UI_STOPPED=1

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
  if [ "$FRAMEWORK_FROZEN" = 1 ] && [ -f "$STAGE/logs/framework.frozen" ]; then
    _alive=""
    while IFS= read -r _fp; do
      case "$_fp" in ''|*[!0-9]*) continue ;; esac
      if kill -0 "$_fp" 2>/dev/null; then _alive="${_alive:+$_alive }$_fp"; fi
    done < "$STAGE/logs/framework.frozen"
    log "framework: frozen PIDs alive after display stop: ${_alive:-none}"
  fi

  if [ "${HYPERLINUX_BAREBONES:-0}" = 1 ]; then
    barebones_enter
  fi

  apply_demura
  mount_rootfs
  install_output_config
  apply_network
  start_session_dbus
  start_network_dbus
  setup_chroot_udev
  start_bluetooth
  start_audio
  start_camera_bridge
  pre_denial_dpms
  start_denial
  cycle_display_power
  # Diagnostic runs after the display is up so dead-network timeouts never
  # delay Denial appearing; bounded timeouts keep the return chord responsive.
  network_self_test

  _session_start=$(date +%s 2>/dev/null || echo 0)
  _health_fail=0
  _health_last=0
  while :; do
    if [ -f "$RETURN_FILE" ]; then
      log "return requested"
      break
    fi
    if [ "${HYPERLINUX_KEEP_FRAMEWORK:-0}" = 1 ] && [ -n "${KEEP_SS_PID:-}" ]; then
      set -- $(pidof system_server 2>/dev/null)
      if [ "${1:-}" != "$KEEP_SS_PID" ]; then
        log "framework: system_server died/restarted during kept-framework session; returning"
        break
      fi
    fi
    if [ "${HYPERLINUX_MODE:-denial}" = "denial" ] && [ "${HYPERLINUX_HEALTH_CHECK:-1}" = 1 ]; then
      _now=$(date +%s 2>/dev/null || echo 0)
      if [ "$_now" -gt 0 ] && [ "$_session_start" -gt 0 ] &&
         [ $((_now - _session_start)) -ge 10 ] && [ $((_now - _health_last)) -ge 5 ]; then
        _health_last=$_now
        if timeout 2 chroot "$R" /usr/bin/env -i PATH="$CHROOT_PATH" HOME=/root              XDG_RUNTIME_DIR=/run/user/0 /usr/bin/denialctl --json status >/dev/null 2>&1; then
          _health_fail=0
        else
          _health_fail=$((_health_fail + 1))
          log "health: deniald control socket check failed ($_health_fail/3)"
          if [ "$_health_fail" -ge 3 ]; then
            log "health: deniald unresponsive; returning to HyperOS"
            break
          fi
        fi
      fi
    fi
    if ! kill -0 "$SESSION_PID" 2>/dev/null; then
      wait "$SESSION_PID" 2>/dev/null
      _st=$?
      log "session exited with status $_st"
      SESSION_PID=""
      _now=$(date +%s 2>/dev/null || echo 0)
      if [ "$_st" != 0 ] && [ "${DEMURA_ACTIVE:-0}" = 1 ] && [ "${DEMURA_RETRY:-0}" = 0 ] &&
         [ "$_now" -gt 0 ] && [ "$_session_start" -gt 0 ] &&
         [ $((_now - _session_start)) -lt 30 ]; then
        log "demura: Denial failed quickly with HFC attached; cleaning demura and retrying once without it"
        cleanup_demura
        DEMURA_RETRY=1
        start_denial
        cycle_display_power
        _session_start=$(date +%s 2>/dev/null || echo 0)
        continue
      fi
      break
    fi
    if [ "${HYPERLINUX_SESSION_TIMEOUT:-0}" -gt 0 ] 2>/dev/null; then
      _now=$(date +%s 2>/dev/null || echo 0)
      if [ "$_now" -gt 0 ] && [ "$_session_start" -gt 0 ] &&
         [ $((_now - _session_start)) -ge "${HYPERLINUX_SESSION_TIMEOUT}" ]; then
        log "session timeout (${HYPERLINUX_SESSION_TIMEOUT}s) reached; returning to HyperOS"
        break
      fi
    fi
    if [ -n "${CHORD_PID:-}" ] && ! kill -0 "$CHORD_PID" 2>/dev/null; then
      CHORD_PID=""
      if [ "${CHORD_RESTARTS:-0}" -lt 5 ]; then
        CHORD_RESTARTS=$((CHORD_RESTARTS + 1))
        log "chord: monitor exited; restarting return chord monitor ($CHORD_RESTARTS/5)"
        start_return_chord
      fi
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
  if [ -f "$STAGE/logs/sync.pid" ]; then
    _sp=$(tr -d ' \t\r\n' < "$STAGE/logs/sync.pid" 2>/dev/null || true)
    case "$_sp" in ''|*[!0-9]*) ;; *) kill "$_sp" 2>/dev/null || true ;; esac
    rm -f "$STAGE/logs/sync.pid" 2>/dev/null || true
  fi
  if [ -f "$STAGE/logs/hangkick.pid" ]; then
    _hk=$(tr -d ' \t\r\n' < "$STAGE/logs/hangkick.pid" 2>/dev/null || true)
    case "$_hk" in ''|*[!0-9]*) ;; *) kill "$_hk" 2>/dev/null || true ;; esac
    rm -f "$STAGE/logs/hangkick.pid" 2>/dev/null || true
  fi
  for _pf in "$STAGE/logs/netdbus.pid" "$STAGE/logs/dbus.pid"; do
    if [ -f "$_pf" ]; then
      _np=$(tr -d ' \t\r\n' < "$_pf" 2>/dev/null || true)
      case "$_np" in ''|*[!0-9]*) ;; *) kill "$_np" 2>/dev/null || true ;; esac
      rm -f "$_pf" 2>/dev/null || true
    fi
  done
  echo hyperlinux-takeover > /sys/power/wake_unlock 2>/dev/null || true
  rm -f "$RETURN_FILE" "$OK_FILE" "$SESSION_FILE" "$PID_FILE" 2>/dev/null || true
  for _p in $(pidof deniald 2>/dev/null) $(pidof denial-session 2>/dev/null) $(pidof Xwayland 2>/dev/null); do
    case "$_p" in ''|*[!0-9]*) continue ;; esac
    kill -KILL "$_p" 2>/dev/null || true
  done
  cleanup_demura
  cleanup_bluetooth
  cleanup_network
  umount_rootfs
  if start_hyperos_ui; then
    barebones_restore_services
    log_network_state "after-recover"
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
  [ -f "$STAGE/logs/chord.log" ] && { say "--- chord.log ---"; tail -n 8 "$STAGE/logs/chord.log" 2>/dev/null; }
  [ -f "$DENIAL_LOG" ] && { say "--- denial.log (tail) ---"; tail -n 15 "$DENIAL_LOG" 2>/dev/null; }
}

case "${1:-status}" in
  start) cmd_start ;;
  return) cmd_return ;;
  status) cmd_status ;;
  run) cmd_run ;;
  *) refuse "usage: hyperlinux-takeover.sh {start|return|status|run}" ;;
esac
