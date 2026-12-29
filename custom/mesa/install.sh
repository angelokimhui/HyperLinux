#!/bin/sh
# Package and install the HyperLinux custom Mesa runtime payload (Turnip +
# zink for Adreno 830 via kgsl) into the Debian rootfs.
#
# Run inside the staged Debian rootfs as root (see dev/enter-chroot.sh):
#   sh /mnt/host/custom/mesa/build.sh     # once, produces mesa-install
#   sh /mnt/host/custom/mesa/install.sh   # packages mesa-kgsl + installs
#
# Environment:
#   MESA_VERSION       Mesa version that was built (default 26.3.3)
#   MESA_INSTALL_DIR   staged build output (default /mnt/host/mesa-install)
#   MESA_PAYLOAD_DIR   packaged runtime payload (default /mnt/host/mesa-kgsl)
#   MESA_ROOT          rootfs root to install into (default /)
#
# Why this script exists (not just `cp -a`):
#   Debian's Mesa ships GLVND wrapper libraries (libEGL.so.1 -> libEGL.so.1.1.0,
#   libGLESv2.so.2 -> libGLESv2.so.2.1.0) that dlopen libEGL_mesa.so.0 from the
#   Debian Mesa version. Our Mesa builds the real libEGL.so.1 / libGLESv2.so.2
#   with SONAME libEGL.so.1 / libGLESv2.so.2. If the GLVND symlinks stay in
#   place, EGL keeps using Debian's Mesa (26.1.6) together with our newer
#   libgbm/libgallium, and eglInitialize fails ("failed to add any EGLConfigs").
#   So the Debian EGL/GLES files are moved to /root/mesa-debian-backup and the
#   libEGL.so.1 / libGLESv2.so.2 / libgbm.so.1 symlinks are pointed at our libs.
set -eu

VERSION="${MESA_VERSION:-26.3.3}"
INSTALL="${MESA_INSTALL_DIR:-/mnt/host/mesa-install}"
PAYLOAD="${MESA_PAYLOAD_DIR:-/mnt/host/mesa-kgsl}"
ROOT="${MESA_ROOT:-/}"
LIB="usr/lib/aarch64-linux-gnu"
SRC="$INSTALL/$LIB"

[ -f "$SRC/libEGL.so.1.0.0" ] || {
  echo "install.sh: missing staged Mesa at $INSTALL (run build.sh first)" >&2
  exit 1
}
[ -f "$SRC/libgallium-$VERSION.so" ] || {
  echo "install.sh: missing $SRC/libgallium-$VERSION.so" >&2
  exit 1
}
[ -f "$SRC/dri/libdril_dri.so" ] || {
  echo "install.sh: missing $SRC/dri/libdril_dri.so" >&2
  exit 1
}

# ---- 1. package the runtime payload --------------------------------------
rm -rf "$PAYLOAD"
mkdir -p "$PAYLOAD/$LIB/dri" "$PAYLOAD/$LIB/gbm" \
         "$PAYLOAD/usr/share/vulkan/icd.d" "$PAYLOAD/usr/share/drirc.d"

for f in libEGL.so.1.0.0 libGLESv2.so.2.0.0 libGLESv1_CM.so.1.1.0 \
         libgbm.so.1.0.0 "libgallium-$VERSION.so" libvulkan_freedreno.so; do
  [ -e "$SRC/$f" ] && cp -a "$SRC/$f" "$PAYLOAD/$LIB/$f"
done
ln -sfn libEGL.so.1.0.0 "$PAYLOAD/$LIB/libEGL.so.1"
ln -sfn libGLESv2.so.2.0.0 "$PAYLOAD/$LIB/libGLESv2.so.2"
if [ -e "$PAYLOAD/$LIB/libGLESv1_CM.so.1.1.0" ]; then
  ln -sfn libGLESv1_CM.so.1.1.0 "$PAYLOAD/$LIB/libGLESv1_CM.so.1"
fi
ln -sfn libgbm.so.1.0.0 "$PAYLOAD/$LIB/libgbm.so.1"
cp -a "$SRC/dri/." "$PAYLOAD/$LIB/dri/"
: > "$PAYLOAD/$LIB/dri/.hyperlinux-mesa"
cp -a "$SRC/gbm/." "$PAYLOAD/$LIB/gbm/"
if [ -d "$INSTALL/usr/share/drirc.d" ]; then
  cp -a "$INSTALL/usr/share/drirc.d/." "$PAYLOAD/usr/share/drirc.d/"
fi
cat > "$PAYLOAD/usr/share/vulkan/icd.d/freedreno_icd.aarch64.json" <<'JSON'
{
    "ICD": {
        "api_version": "1.4.363",
        "library_arch": "64",
        "library_path": "/usr/lib/aarch64-linux-gnu/libvulkan_freedreno.so"
    },
    "file_format_version": "1.0.1"
}
JSON

# ---- 2. install into the rootfs ------------------------------------------
DEST="$ROOT/$LIB"
BACKUP="$ROOT/root/mesa-debian-backup"
mkdir -p "$DEST" "$BACKUP/lib" \
         "$ROOT/usr/share/vulkan/icd.d" "$ROOT/usr/share/drirc.d"

# Debian GLVND wrappers and libEGL_mesa: back up once, then remove so they
# cannot shadow the real Mesa libEGL.so.1 / libGLESv2.so.2.
for f in libEGL.so.1.1.0 libEGL_mesa.so.0 libEGL_mesa.so.0.0.0 \
         libGLESv2.so.2.1.0 libGLESv1_CM.so.1.1.0; do
  if [ -e "$DEST/$f" ] || [ -L "$DEST/$f" ]; then
    if [ ! -e "$BACKUP/lib/$f" ] && [ ! -L "$BACKUP/lib/$f" ]; then
      cp -a "$DEST/$f" "$BACKUP/lib/$f"
    fi
    rm -f "$DEST/$f"
  fi
done

# Same-name Debian libs: keep the original only if it differs from ours.
for f in libgbm.so.1.0.0 libvulkan_freedreno.so; do
  if [ -f "$DEST/$f" ] && [ -f "$PAYLOAD/$LIB/$f" ] &&
     ! cmp -s "$DEST/$f" "$PAYLOAD/$LIB/$f"; then
    if [ ! -e "$BACKUP/lib/$f" ]; then cp -a "$DEST/$f" "$BACKUP/lib/$f"; fi
  fi
done

# Debian's libgallium-<other version>.so is not needed once our EGL/GLES/gbm
# all point at libgallium-$VERSION.so.
for f in "$DEST"/libgallium-*.so; do
  [ -e "$f" ] || continue
  b=${f##*/}
  [ "$b" = "libgallium-$VERSION.so" ] && continue
  if [ ! -e "$BACKUP/lib/$b" ]; then
    mv "$f" "$BACKUP/lib/$b"
  else
    rm -f "$f"
  fi
done

# Replace the dri directory only when it is not already ours (marker file).
if [ -d "$DEST/dri" ] && [ ! -f "$DEST/dri/.hyperlinux-mesa" ]; then
  if [ ! -e "$BACKUP/dri" ]; then
    mv "$DEST/dri" "$BACKUP/dri"
  else
    rm -rf "$DEST/dri"
  fi
fi
mkdir -p "$DEST/dri"

# Back up Debian's gbm backend once if it differs from ours.
if [ -f "$DEST/gbm/dri_gbm.so" ] && [ -f "$PAYLOAD/$LIB/gbm/dri_gbm.so" ] &&
   ! cmp -s "$DEST/gbm/dri_gbm.so" "$PAYLOAD/$LIB/gbm/dri_gbm.so"; then
  if [ ! -e "$BACKUP/gbm/dri_gbm.so" ]; then
    mkdir -p "$BACKUP/gbm"
    cp -a "$DEST/gbm/dri_gbm.so" "$BACKUP/gbm/"
  fi
fi
mkdir -p "$DEST/gbm"

# Remove symlinks before copying so cp -a replaces them instead of following.
for l in libEGL.so.1 libGLESv2.so.2 libGLESv1_CM.so.1 libgbm.so.1; do
  rm -f "$DEST/$l"
done
cp -a "$PAYLOAD/$LIB/." "$DEST/"

cp -a "$PAYLOAD/usr/share/drirc.d/." "$ROOT/usr/share/drirc.d/"
cp -a "$PAYLOAD/usr/share/vulkan/icd.d/freedreno_icd.aarch64.json" \
      "$ROOT/usr/share/vulkan/icd.d/"

if [ "$ROOT" = "/" ]; then
  ldconfig
else
  ldconfig -r "$ROOT"
fi

sync
echo "install.sh: payload packaged at $PAYLOAD"
echo "install.sh: installed into $ROOT (Debian Mesa backed up in /root/mesa-debian-backup)"
ls -l "$DEST/libEGL.so.1" "$DEST/libGLESv2.so.2" "$DEST/libgbm.so.1" \
      "$DEST/libvulkan_freedreno.so" "$DEST/dri/libdril_dri.so"
