#!/bin/bash
set -euo pipefail
SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
CC="${CC:-clang}"
OUT="$SCRIPT_DIR/bin"
mkdir -p "$OUT"
"$CC" -O2 -Wall -Wextra -o "$OUT/hyperlinux-hang-kick" "$SCRIPT_DIR/hyperlinux-hang-kick.c"
ls -l "$OUT/hyperlinux-hang-kick"
