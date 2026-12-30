#!/bin/bash
# Build the HyperLinux Android-side camera helper (Camera2 NDK, bionic aarch64).
# Run on the maintainer shell (clang targets aarch64-linux-android) or CI with the Android NDK clang.
# Links against the phone's /system/lib64 Camera2/Media NDK libraries.
set -euo pipefail

SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
CC="${CC:-clang}"
OUT="$SCRIPT_DIR/bin"
mkdir -p "$OUT"
"$CC" --target=aarch64-linux-android29 -O2 -w -I"$SCRIPT_DIR" \
  -o "$OUT/hyperlinux-camera.bin" \
  "$SCRIPT_DIR/hyperlinux-camera.c" "$SCRIPT_DIR/hostlinks-camera.c" \
  -Wl,-rpath,/system/lib64 \
  -L/system/lib64 -lcamera2ndk -lmediandk -landroid -lbinder_ndk -llog \
  -ldl
cat > "$OUT/hyperlinux-camera" <<'EOF'
#!/system/bin/sh
# Wrapper: the host clang adds its own lib dir to RUNPATH; use the phone's
# Android NDK libraries from /system/lib64 for Camera2/Media.
dir=${0%/*}
case "$dir" in "$0") dir=. ;; esac
exec env LD_LIBRARY_PATH=/system/lib64 "$dir/hyperlinux-camera.bin" "$@"
EOF
chmod 0755 "$OUT/hyperlinux-camera" "$OUT/hyperlinux-camera.bin"
ls -l "$OUT/hyperlinux-camera" "$OUT/hyperlinux-camera.bin"
echo "build.sh: built $OUT/hyperlinux-camera"
