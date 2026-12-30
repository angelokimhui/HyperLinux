#!/bin/bash
# Build the HyperLinux Bluetooth HCI attach helper for Android (bionic, aarch64).
set -euo pipefail
SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
CC="${CC:-clang}"
OUT="$SCRIPT_DIR/bin"
mkdir -p "$OUT"
"$CC" -O2 -Wall -Wextra -o "$OUT/hyperlinux-btattach" "$SCRIPT_DIR/hyperlinux-btattach.c"
ls -l "$OUT/hyperlinux-btattach"
echo "build.sh: built $OUT/hyperlinux-btattach"
