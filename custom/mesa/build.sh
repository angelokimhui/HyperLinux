#!/bin/bash
# Build the hyperlinux-mesa-kgsl payload: Mesa Turnip/Freedreno with the kgsl
# kernel-mode driver for glibc (Debian 13 arm64 rootfs).
#
# Run inside the staged Debian rootfs as root (see dev/enter-chroot.sh):
#   sh /mnt/host/custom/mesa/build.sh
#
# Environment:
#   MESA_VERSION   upstream version (default 26.3.3)
#   MESA_HOST_DIR  directory mounted from the stage (default /mnt/host)
set -euo pipefail

VERSION="${MESA_VERSION:-26.3.3}"
SHA256="36d5dd6f96244ceb3ab27e93cd20da63c8c57800151d032955d4d7adc81df025"
HOST="${MESA_HOST_DIR:-/mnt/host}"
SRC="$HOST/mesa-src"
BUILD="$HOST/mesa-build"
INSTALL="$HOST/mesa-install"
TARBALL="$HOST/mesa-$VERSION.tar.xz"
SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
PATCH_DIR="$SCRIPT_DIR/patches"

if [ "$VERSION" != "26.3.3" ]; then
  echo "build.sh: only the pinned 26.3.3 tarball hash is recorded; update SHA256 in build.sh" >&2
  exit 1
fi

export DEBIAN_FRONTEND=noninteractive
apt-get install -y --no-install-recommends \
  build-essential meson ninja-build pkg-config python3 python3-mako python3-yaml python3-packaging \
  bison flex patch curl ca-certificates libdrm-dev libexpat1-dev zlib1g-dev libzstd-dev \
  libffi-dev libwayland-dev wayland-protocols libwayland-bin libwayland-egl-backend-dev \
  libudev-dev libxml2-dev glslang-tools spirv-tools

if [ ! -f "$TARBALL" ]; then
  echo "build.sh: downloading Mesa $VERSION"
  curl -fL --retry 3 -o "$TARBALL.part" "https://archive.mesa3d.org/mesa-$VERSION.tar.xz"
  mv -f "$TARBALL.part" "$TARBALL"
fi
echo "$SHA256  $TARBALL" | sha256sum -c -

rm -rf "$SRC" "$BUILD" "$INSTALL"
mkdir -p "$SRC"
tar -xJf "$TARBALL" -C "$SRC" --strip-components=1

for p in "$PATCH_DIR"/*.patch; do
  [ -e "$p" ] || continue
  echo "build.sh: applying $(basename "$p")"
  patch -p1 -d "$SRC" < "$p"
done

# -Dfreedreno-kmds=kgsl is the whole point: it compiles Turnip's kgsl KNL and
# the Freedreno Gallium kgsl path. 0001-build-dril-with-kgsl.patch lets the
# dril/kgsl_dri.so target build without X11/GLX.
meson setup "$BUILD" "$SRC" \
  --prefix=/usr --libdir=lib/aarch64-linux-gnu \
  -Dplatforms=wayland \
  -Dgallium-drivers=freedreno,zink \
  -Dvulkan-drivers=freedreno \
  -Dfreedreno-kmds=kgsl \
  -Dglx=disabled -Dllvm=disabled -Dtools= \
  -Dbuildtype=release -Dstrip=true
ninja -C "$BUILD" -j"$(nproc)"
DESTDIR="$INSTALL" ninja -C "$BUILD" install

echo "build.sh: staged runtime files in $INSTALL"
ls -l "$INSTALL/usr/lib/aarch64-linux-gnu/libvulkan_freedreno.so" \
      "$INSTALL/usr/lib/aarch64-linux-gnu/libgallium-$VERSION.so" \
      "$INSTALL/usr/lib/aarch64-linux-gnu/dri/kgsl_dri.so"
