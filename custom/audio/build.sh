#!/bin/bash
# Build the HyperLinux Android AAudio audio bridge helper (bionic, aarch64).
# Run on the maintainer's Termux shell (clang targets aarch64-linux-android).
set -euo pipefail

SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
CC="${CC:-clang}"
OUT="$SCRIPT_DIR/bin"
mkdir -p "$OUT"
"$CC" --target=aarch64-linux-android29 -O2 -Wall -Wextra \
  -o "$OUT/hyperlinux-audio-bridge.bin" \
  "$SCRIPT_DIR/hyperlinux-audio-bridge.c" \
  -Wl,-rpath,/system/lib64 \
  -L/system/lib64 -laaudio -llog -ldl
cat > "$OUT/hyperlinux-audio-bridge" <<'EOF'
#!/system/bin/sh
# Wrapper: Termux clang adds the Termux lib dir to RUNPATH; use the phone's
# Android AAudio library from /system/lib64 instead.
dir=${0%/*}
case "$dir" in "$0") dir=. ;; esac
exec env LD_LIBRARY_PATH=/system/lib64 "$dir/hyperlinux-audio-bridge.bin" "$@"
EOF
chmod 0755 "$OUT/hyperlinux-audio-bridge" "$OUT/hyperlinux-audio-bridge.bin"
ls -l "$OUT/hyperlinux-audio-bridge" "$OUT/hyperlinux-audio-bridge.bin"
echo "build.sh: built $OUT/hyperlinux-audio-bridge"
