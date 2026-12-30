#!/bin/bash
# Build HyperLinux's custom Mesa (Turnip/Freedreno with the kgsl kernel-mode
# driver + zink) for glibc (Debian 13 arm64 rootfs).
#
# Run inside the staged Debian rootfs as root (see dev/enter-chroot.sh):
#   sh /mnt/host/custom/mesa/build.sh     # builds into /mnt/host/mesa-install
#   sh /mnt/host/custom/mesa/install.sh   # packages + installs into the rootfs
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

# Debian 13's wayland-scanner predates the `frozen` XML attribute used by
# Mesa's bundled wayland-protocols; `--strict` validation would abort ninja.
find "$SRC/subprojects" -type f -name '*.xml' -exec sed -i 's/ frozen="[^"]*"//g' {} + 2>/dev/null || true

# -Dfreedreno-kmds=kgsl is the whole point: it compiles Turnip's kgsl KNL so
# Vulkan reaches the Adreno 830 through /dev/kgsl-3d0. Mesa has no Gallium
# freedreno kgsl winsys, so Denial's GLES compositor goes through zink
# (GLES -> Vulkan -> Turnip -> kgsl); the freedreno Gallium driver is kept as
# the msm fallback, and softpipe provides the kms_swrast / swrast drivers for
# Denial's --software-rendering fallback without needing LLVM. The patch
# 0001-build-dril-with-kgsl.patch lets the dril target (libdril_dri.so +
# zink_dri.so / msm_dri.so / kgsl_dri.so / kms_swrast_dri.so) build without
# X11/GLX, and -Dglvnd=disabled makes Mesa build the real libEGL.so.1 /
# libGLESv2.so.2 (not libEGL_mesa.so.0 wrappers) that install.sh wires up.
meson setup "$BUILD" "$SRC" \
  --prefix=/usr --libdir=lib/aarch64-linux-gnu \
  -Dplatforms=wayland \
  -Dgallium-drivers=freedreno,zink,softpipe \
  -Dvulkan-drivers=freedreno \
  -Dfreedreno-kmds=kgsl \
  -Dglvnd=disabled \
  -Dglx=disabled -Dllvm=disabled -Dtools= \
  -Dbuildtype=release -Dstrip=true
# Meson downloads the wayland-protocols wrap during setup, so strip `frozen`
# from those XML files too before invoking wayland-scanner.
find "$SRC/subprojects" "$BUILD/subprojects" -type f -name '*.xml' -exec sed -i 's/ frozen="[^"]*"//g' {} + 2>/dev/null || true
find "$BUILD" -type f -name 'color-management-v1.xml' -exec sed -i 's/ frozen="[^"]*"//g' {} + 2>/dev/null || true
ninja -C "$BUILD" -j"$(nproc)"
DESTDIR="$INSTALL" ninja -C "$BUILD" install

echo "build.sh: staged runtime files in $INSTALL"
echo "build.sh: next run: sh $(dirname -- "$0")/install.sh"
ls -l "$INSTALL/usr/lib/aarch64-linux-gnu/libvulkan_freedreno.so" \
      "$INSTALL/usr/lib/aarch64-linux-gnu/libgallium-$VERSION.so" \
      "$INSTALL/usr/lib/aarch64-linux-gnu/libEGL.so.1.0.0" \
      "$INSTALL/usr/lib/aarch64-linux-gnu/dri/libdril_dri.so" \
      "$INSTALL/usr/lib/aarch64-linux-gnu/dri/zink_dri.so"
