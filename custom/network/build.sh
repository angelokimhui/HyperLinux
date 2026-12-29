#!/bin/bash
# Build the HyperLinux Android-side network/Wi-Fi/SIM helper (bionic aarch64).
set -euo pipefail
SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
CC="${CC:-clang}"
OUT="$SCRIPT_DIR/bin"
mkdir -p "$OUT"
"$CC" -O2 -w -o "$OUT/hyperlinux-network" "$SCRIPT_DIR/hyperlinux-network.c"
ls -l "$OUT/hyperlinux-network"
echo "build.sh: built $OUT/hyperlinux-network"
