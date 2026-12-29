#!/bin/bash
# Build HyperLinux's patched Denial compositor (deniald) from the pinned
# upstream tarball in custom/denial/upstream.env. Run inside the staged Debian
# 13 arm64 rootfs as root (see dev/enter-chroot.sh):
#   sh /mnt/host/custom/denial/build.sh    # builds into /mnt/host/denial-install
#   sh /mnt/host/custom/denial/install.sh  # backs up + installs /usr/bin/deniald
#
# To sync with a newer denialwm/denial release:
#   bash custom/denial/sync-upstream.sh --check   # or --update
#
# Environment:
#   DENIAL_VERSION    upstream version (default from upstream.env)
#   DENIAL_TARBALL_URL override tarball URL
#   DENIAL_SHA256     override expected tarball SHA-256
#   DENIAL_HOST_DIR   directory mounted from the stage (default /mnt/host)
#   DENIAL_SKIP_DEPS  set to 1 to skip apt package installation
set -euo pipefail

SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
PATCH_DIR="$SCRIPT_DIR/patches"

# Load the pinned upstream state; explicit environment values win.
if [ -f "$SCRIPT_DIR/upstream.env" ]; then
  _env_version="${DENIAL_VERSION:-}"
  _env_url="${DENIAL_TARBALL_URL:-}"
  _env_sha="${DENIAL_SHA256:-}"
  # shellcheck disable=SC1091
  . "$SCRIPT_DIR/upstream.env"
  [ -n "$_env_version" ] && DENIAL_VERSION="$_env_version"
  [ -n "$_env_url" ] && DENIAL_TARBALL_URL="$_env_url"
  [ -n "$_env_sha" ] && DENIAL_SHA256="$_env_sha"
fi
VERSION="${DENIAL_VERSION:-0.7.12}"
TARBALL_URL="${DENIAL_TARBALL_URL:-https://github.com/denialwm/denial/archive/refs/tags/v$VERSION.tar.gz}"
SHA256="${DENIAL_SHA256:-}"
HOST="${DENIAL_HOST_DIR:-/mnt/host}"
SRC="$HOST/denial-src"
BUILD="$HOST/denial-build"
INSTALL="$HOST/denial-install"
TARBALL="$HOST/denial-$VERSION.tar.gz"

[ -n "$SHA256" ] || {
  echo "build.sh: no pin for Denial $VERSION; set DENIAL_SHA256 or run sync-upstream.sh --update" >&2
  exit 1
}

rustc_ok() {
  command -v rustc >/dev/null 2>&1 || return 1
  rustc --version | awk '{split($2,a,"."); if (a[1]>1 || (a[1]==1 && a[2]>=98)) ok=1} END{exit !ok}'
}

if [ "${DENIAL_SKIP_DEPS:-0}" != 1 ]; then
  export DEBIAN_FRONTEND=noninteractive
  apt-get update
  apt-get install -y --no-install-recommends \
    build-essential git pkg-config curl ca-certificates \
    libseat-dev libinput-dev libxkbcommon-dev libxkbcommon-x11-dev \
    libgbm-dev libegl-dev libgles-dev libwayland-dev wayland-protocols \
    libudev-dev libdrm-dev libclang-dev clang libpulse-dev \
    libfontconfig-dev libfreetype-dev
  if ! rustc_ok; then
    if [ ! -f /etc/apt/sources.list.d/backports.sources ]; then
      cat > /etc/apt/sources.list.d/backports.sources <<'SRC'
Types: deb
URIs: http://deb.debian.org/debian
Suites: trixie-backports
Components: main
Signed-By: /usr/share/keyrings/debian-archive-keyring.gpg
SRC
      apt-get update
    fi
    apt-get -t trixie-backports install -y --no-install-recommends rustc cargo
  fi
fi

rustc_ok || {
  echo "build.sh: Denial requires Rust >= 1.98 (trixie-backports rustc/cargo)" >&2
  exit 1
}
pkg-config --exists gbm libdrm wayland-client xkbcommon || {
  echo "build.sh: missing pkg-config development files (gbm, libdrm, wayland, xkbcommon)" >&2
  exit 1
}

if [ ! -f "$TARBALL" ]; then
  echo "build.sh: downloading Denial $VERSION"
  curl -fL --retry 3 -o "$TARBALL.part" "$TARBALL_URL"
  mv -f "$TARBALL.part" "$TARBALL"
fi
printf '%s  %s\n' "$SHA256" "$TARBALL" | sha256sum -c -
if [ "$SHA256" = "df6a58a95107a743955c9000aa096dae00e8f1550a8410f2b559123419eb20c1" ] && [ "$VERSION" != "0.7.12" ]; then
  echo "build.sh: warning: DENIAL_SHA256 is the 0.7.12 pin but DENIAL_VERSION=$VERSION" >&2
fi

rm -rf "$SRC" "$BUILD" "$INSTALL"
mkdir -p "$SRC"
tar -xzf "$TARBALL" -C "$SRC" --strip-components=1
for p in "$PATCH_DIR"/*.patch; do
  [ -e "$p" ] || continue
  echo "build.sh: applying $(basename "$p")"
  patch -p1 -d "$SRC" < "$p"
done

cd "$SRC/compositor"
export CARGO_TARGET_DIR="$BUILD/target"
export DENIAL_BUILD_VERSION="hyperlinux-$VERSION"
# Same feature set as the distribution package (default xwayland + flutter).
cargo build --release --locked --bin deniald --features flutter -j"$(nproc)"

mkdir -p "$INSTALL/usr/bin"
install -m 0755 "$CARGO_TARGET_DIR/release/deniald" "$INSTALL/usr/bin/deniald"
sha256sum "$INSTALL/usr/bin/deniald"
echo "build.sh: staged compositor (Denial $VERSION + patches) in $INSTALL/usr/bin/deniald"
echo "build.sh: next run: sh $(dirname -- "$0")/install.sh"
