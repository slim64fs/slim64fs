#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$("$ROOT/tools/build_phase9.sh")"
IMG="${1:-/tmp/slim64fs-optiona-rollback.img}"

"$ROOT/tools/reset_phase9_image.sh" "$IMG" >/dev/null

COMMON=(-D_DEFAULT_SOURCE -std=c11 -Wall -Wextra -I"$ROOT/src")
CORE=(
    "$ROOT/src/s64_crc32c.c"
    "$ROOT/src/s64_meta.c"
    "$ROOT/src/s64_disk.c"
    "$ROOT/src/s64_extent_map.c"
    "$ROOT/src/s64_txn.c"
    "$ROOT/src/s64_dirlog.c"
    "$ROOT/src/s64_fs.c"
    "$ROOT/src/s64_vfs.c"
)
gcc "${COMMON[@]}" "${CORE[@]}" "$ROOT/tools/s64_optiona_rollback_test.c" -o "$BUILD_DIR/s64_optiona_rollback_test"

"$BUILD_DIR/s64_optiona_rollback_test" "$IMG"
