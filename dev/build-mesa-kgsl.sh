#!/bin/bash
# Compatibility wrapper: the canonical Mesa-kgsl recipe lives in
# custom/mesa/build.sh (patches + pinned source + configure flags).
set -euo pipefail
SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
exec sh "$SCRIPT_DIR/../custom/mesa/build.sh" "$@"
