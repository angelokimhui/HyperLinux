#!/bin/bash
# Diagnostic: try to run Denial inside Weston's headless backend, without
# taking over the display. This does NOT work on the Xiaomi 15 before takeover:
# deniald always opens /dev/dri/card0 through libseat and needs DRM master, so
# while HyperOS SurfaceFlinger owns the display it fails with
# "Failed to open device: Resource temporarily unavailable" / EPERM.
# Kept as a record of the pre-takeover backend probe (see docs/backend-status.md).
# Run inside the rootfs chroot as root.
set -u
export XDG_RUNTIME_DIR=/run/user/0
mkdir -p "$XDG_RUNTIME_DIR"; chmod 700 "$XDG_RUNTIME_DIR"
export DENIAL_SHELL_PROFILE=mobile
export XDG_CURRENT_DESKTOP=Denial
export XDG_SESSION_DESKTOP=denial

weston --backend=headless-backend.so --use-pixman \
  --socket=wayland-host --width=1200 --height=2670 --no-config \
  >/root/weston.log 2>&1 &
WPID=$!
for _ in $(seq 1 30); do
  [ -S "$XDG_RUNTIME_DIR/wayland-host" ] && break
  sleep 0.2
done
ls -l "$XDG_RUNTIME_DIR"
export WAYLAND_DISPLAY=wayland-host

echo "=== deniald (software, headless wayland) ==="
timeout 30 deniald --wayland --no-xwayland --no-polkit-agent \
  --flutter-bundle /usr/lib/denial/flutter --software-rendering --frames 30 2>&1 | head -60
echo "rc=$?"
echo "=== weston log tail ==="
tail -15 /root/weston.log
kill "$WPID" 2>/dev/null
wait "$WPID" 2>/dev/null
