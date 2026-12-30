#!/bin/bash
# Build the HyperLinux return-chord monitor for Android (bionic, aarch64).
# Run on the maintainer shell (clang targets aarch64-linux-android) or CI with CC set to the Android NDK clang.
# The supervisor runs custom/bin/hyperlinux-return-chord as root before Denial.
set -euo pipefail

SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
CC="${CC:-clang}"
OUT="$SCRIPT_DIR/bin"
mkdir -p "$OUT"
"$CC" -O2 -Wall -Wextra -Werror -o "$OUT/hyperlinux-return-chord" \
  "$SCRIPT_DIR/return-chord.c"
ls -l "$OUT/hyperlinux-return-chord"
echo "build.sh: built $OUT/hyperlinux-return-chord"
