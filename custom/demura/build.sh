#!/bin/bash
# Build the HyperLinux demura/calibration helper for Android (bionic, aarch64).
# Run in Termux (clang targets aarch64-linux-android) or CI with CC set to the
# Android NDK aarch64 clang. The helper embeds the DRM UAPI it needs.
set -euo pipefail

SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
CC="${CC:-clang}"
OUT="$SCRIPT_DIR/bin"
mkdir -p "$OUT"
"$CC" -O2 -w -o "$OUT/hyperlinux-demura" "$SCRIPT_DIR/hyperlinux-demura.c" -lpthread
ls -l "$OUT/hyperlinux-demura"
echo "build.sh: built $OUT/hyperlinux-demura"
