#!/bin/sh
# Install the HyperLinux-patched deniald into the rootfs, keeping Debian's
# original binary in /root/denial-debian-backup for rollback.
# Run inside the staged Debian rootfs as root after custom/denial/build.sh.
set -eu

VERSION="${DENIAL_VERSION:-0.7.12}"
HOST="${DENIAL_HOST_DIR:-/mnt/host}"
SRC="${DENIAL_INSTALL_DIR:-$HOST/denial-install}/usr/bin/deniald"
ROOT="${DENIAL_ROOT:-/}"
BACKUP="$ROOT/root/denial-debian-backup"

[ -x "$SRC" ] || {
  echo "install.sh: missing staged binary at $SRC (run build.sh first)" >&2
  exit 1
}

DEST="$ROOT/usr/bin/deniald"
mkdir -p "$BACKUP" "$ROOT/usr/bin"

# Back up the distribution binary once; keep it across idempotent re-installs.
if [ -f "$DEST" ] && [ ! -e "$BACKUP/deniald" ]; then
  cp -a "$DEST" "$BACKUP/deniald"
fi
install -m 0755 "$SRC" "$DEST"

sync
echo "install.sh: installed $DEST (Denial $VERSION + HyperLinux patches)"
if [ -x "$BACKUP/deniald" ]; then
  echo "install.sh: original binary kept at $BACKUP/deniald"
fi
"$DEST" --version || true
