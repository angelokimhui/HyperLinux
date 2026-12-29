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
# Never stack a second tmpfs/bind on an active takeover session: hiding
# rootfs/run would cut the running compositor off from its Wayland socket and
# udev database. Mount only what is not already a mount point.
mounted() { grep -Fq " $1 " /proc/mounts 2>/dev/null; }
mounted "$R/dev" || mount -o bind /dev "$R/dev" 2>/dev/null || true
mounted "$R/proc" || mount -o bind /proc "$R/proc" 2>/dev/null || true
mounted "$R/sys" || mount -o bind /sys "$R/sys" 2>/dev/null || true
mounted "$R/mnt/host" || mount -o bind "$STAGE" "$R/mnt/host" 2>/dev/null || true
mounted "$R/dev/pts" || mount -t devpts devpts "$R/dev/pts" 2>/dev/null || true
mounted "$R/run" || mount -t tmpfs tmpfs "$R/run" 2>/dev/null || true
chmod 1777 "$R/tmp" 2>/dev/null || true

exec chroot "$R" /usr/bin/env -i \
  PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
  HOME=/root TERM="${TERM:-xterm-256color}" LANG=C.UTF-8 \
  "$@"
