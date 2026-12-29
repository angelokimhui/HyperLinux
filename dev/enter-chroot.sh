#!/system/bin/sh
# Development helper: enter the staged Debian rootfs with the bind mounts and
# clean environment Denial needs. Run as root (temporary root is enough).
#
#   su -c 'sh dev/enter-chroot.sh /bin/bash -c "vulkaninfo --summary"'
#
# The stage defaults to /data/local/tmp/hyperlinux and can be overridden with
# HYPERLINUX_STAGE. Nothing outside the stage is written; /run and /tmp inside
# the chroot are volatile tmpfs mounts.
set -eu

STAGE="${HYPERLINUX_STAGE:-/data/local/tmp/hyperlinux}"
R="$STAGE/rootfs"

[ -d "$R" ] || { echo "enter-chroot: missing rootfs at $R" >&2; exit 1; }

mkdir -p "$R/dev" "$R/proc" "$R/sys" "$R/dev/pts" "$R/run" "$R/tmp" "$R/mnt/host"
mount -o bind /dev "$R/dev" 2>/dev/null || true
mount -o bind /proc "$R/proc" 2>/dev/null || true
mount -o bind /sys "$R/sys" 2>/dev/null || true
mount -o bind "$STAGE" "$R/mnt/host" 2>/dev/null || true
mount -t devpts devpts "$R/dev/pts" 2>/dev/null || true
mount -t tmpfs tmpfs "$R/run" 2>/dev/null || true
chmod 1777 "$R/tmp" 2>/dev/null || true

exec chroot "$R" /usr/bin/env -i \
  PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
  HOME=/root TERM="${TERM:-xterm-256color}" LANG=C.UTF-8 \
  "$@"
