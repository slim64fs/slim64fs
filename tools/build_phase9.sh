#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="${SLIM64_BUILD_DIR:-/tmp/slim64fs-phase9}"
CC="${CC:-gcc}"
EXTRA_CFLAGS="${EXTRA_CFLAGS:-}"
EXTRA_LDFLAGS="${EXTRA_LDFLAGS:-}"

# Usage:
#   tools/build_phase9.sh          # build everything, print build dir
#   tools/build_phase9.sh --path   # print build dir only, do not build
#   tools/build_phase9.sh --clean  # remove build dir first, then build

case "${1:-}" in
    --path)
        printf '%s\n' "$OUT"
        exit 0
        ;;
    --clean)
        rm -rf "$OUT"
        ;;
    "")
        ;;
    *)
        printf 'Usage: %s [--path|--clean]\n' "$0" >&2
        exit 2
        ;;
esac

mkdir -p "$OUT"

# Optimization level. Release default is -O2 -DNDEBUG (the shipped binary was
# previously built at the compiler default -O0, which also compiled the
# runtime debug assertions in). Set SLIM64_DEBUG=1 for an -O0 -g debug build.
# Note: NDEBUG disables the internal s64_debug_verify_* assertion machinery in
# the namespace hot paths — those checks are debug-only scaffolding.
if [ -n "${SLIM64_DEBUG:-}" ]; then
    OPT_FLAGS=( -O0 -g )
else
    OPT_FLAGS=( -O2 -DNDEBUG )
fi

COMMON=(
    -D_DEFAULT_SOURCE
    -D_POSIX_C_SOURCE=200809L
    -D_XOPEN_SOURCE=700
    -std=c11
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -Wcast-align
    -Werror
    "${OPT_FLAGS[@]}"
    -I"$ROOT/src"
)

if [ -n "$EXTRA_CFLAGS" ]; then
    # shellcheck disable=SC2206
    EXTRA_CFLAGS_ARR=( $EXTRA_CFLAGS )
    COMMON+=( "${EXTRA_CFLAGS_ARR[@]}" )
fi

LDFLAGS_ARR=()
if [ -n "$EXTRA_LDFLAGS" ]; then
    # shellcheck disable=SC2206
    LDFLAGS_ARR=( $EXTRA_LDFLAGS )
fi

CORE=(
    "$ROOT/src/s64_crc32c.c"
    "$ROOT/src/s64_alloc.c"
    "$ROOT/src/s64_meta.c"
    "$ROOT/src/s64_disk.c"
    "$ROOT/src/s64_extent_map.c"
    "$ROOT/src/s64_txn.c"
    "$ROOT/src/s64_dirlog.c"
    "$ROOT/src/s64_fs.c"
    "$ROOT/src/s64_vfs.c"
)

"$CC" "${COMMON[@]}" \
    "${CORE[@]}" \
    "$ROOT/tools/slim64fs_mkfs.c" \
    "${LDFLAGS_ARR[@]}" \
    -o "$OUT/slim64fs-mkfs"

ln -sf slim64fs-mkfs "$OUT/mkfs.slim64fs"

"$CC" "${COMMON[@]}" \
    "$ROOT/src/s64_crc32c.c" \
    "$ROOT/src/s64_disk.c" \
    "$ROOT/src/s64_extent_map.c" \
    "$ROOT/src/s64_txn.c" \
    "$ROOT/src/s64_fs.c" \
    "$ROOT/tools/slim64fs_check.c" \
    "${LDFLAGS_ARR[@]}" \
    -o "$OUT/slim64fs-check"

"$CC" "${COMMON[@]}" \
    "${CORE[@]}" \
    "$ROOT/tools/slim64fs_fsck.c" \
    "${LDFLAGS_ARR[@]}" \
    -o "$OUT/slim64fs-fsck"

"$CC" "${COMMON[@]}" \
    "$ROOT/src/s64_crc32c.c" \
    "$ROOT/src/s64_disk.c" \
    "$ROOT/src/s64_extent_map.c" \
    "$ROOT/src/s64_txn.c" \
    "$ROOT/src/s64_fs.c" \
    "$ROOT/tools/slim64fs_dump.c" \
    "${LDFLAGS_ARR[@]}" \
    -o "$OUT/slim64fs-dump"

"$CC" "${COMMON[@]}" \
    "$ROOT/src/s64_crc32c.c" \
    "$ROOT/src/s64_disk.c" \
    "$ROOT/src/s64_extent_map.c" \
    "$ROOT/src/s64_txn.c" \
    "$ROOT/src/s64_fs.c" \
    "$ROOT/tools/slim64fs_info.c" \
    "${LDFLAGS_ARR[@]}" \
    -o "$OUT/slim64fs-info"

"$CC" "${COMMON[@]}" \
    "$ROOT/src/s64_crc32c.c" \
    "$ROOT/src/s64_disk.c" \
    "$ROOT/src/s64_extent_map.c" \
    "$ROOT/src/s64_txn.c" \
    "$ROOT/src/s64_fs.c" \
    "$ROOT/tools/slim64fs_salvage.c" \
    "${LDFLAGS_ARR[@]}" \
    -o "$OUT/slim64fs-salvage"

"$CC" "${COMMON[@]}" "${CORE[@]}" \
    "$ROOT/tools/slim64fs_debug.c" \
    "${LDFLAGS_ARR[@]}" \
    -o "$OUT/slim64fs-debug"

"$CC" "${COMMON[@]}" \
    "$ROOT/tools/slim64fs_bench.c" \
    "${LDFLAGS_ARR[@]}" \
    -o "$OUT/slim64fs-bench"

"$CC" "${COMMON[@]}" \
    "$ROOT/src/s64_crc32c.c" \
    "$ROOT/src/s64_disk.c" \
    "$ROOT/tools/s64_migrate_v8_to_v9.c" \
    "${LDFLAGS_ARR[@]}" \
    -o "$OUT/s64-migrate-v8-to-v9"

if [ -r /usr/include/fuse3/fuse.h ]; then
    "$CC" "${COMMON[@]}" "${CORE[@]}" \
        "$ROOT/src/slim64_fuse.c" \
        "${LDFLAGS_ARR[@]}" \
        -o "$OUT/slim64fs-fuse" \
        -I/usr/include/fuse3 \
        -lfuse3 \
        -lpthread

    "$CC" "${COMMON[@]}" -DS64_CRASH_INJECT "${CORE[@]}" \
        "$ROOT/src/slim64_fuse.c" \
        "${LDFLAGS_ARR[@]}" \
        -o "$OUT/slim64fs-fuse-crashinject" \
        -I/usr/include/fuse3 \
        -lfuse3 \
        -lpthread
else
    printf 'Skipping FUSE target: /usr/include/fuse3/fuse.h not found\n' >&2
fi

"$CC" "${COMMON[@]}" "${CORE[@]}" \
    "$ROOT/tests/s64_phase7_test.c" \
    "${LDFLAGS_ARR[@]}" \
    -o "$OUT/s64_phase7_test"

"$CC" "${COMMON[@]}" \
    "$ROOT/src/s64_crc32c.c" \
    "$ROOT/src/s64_disk.c" \
    "$ROOT/src/s64_extent_map.c" \
    "$ROOT/src/s64_txn.c" \
    "$ROOT/src/s64_fs.c" \
    "$ROOT/tests/slim64fs_salvage_test.c" \
    "${LDFLAGS_ARR[@]}" \
    -o "$OUT/slim64fs_salvage_test"

"$CC" "${COMMON[@]}" \
    "${CORE[@]}" \
    "$ROOT/tests/slim64fs_fsck_test.c" \
    "${LDFLAGS_ARR[@]}" \
    -o "$OUT/slim64fs_fsck_test"

"$CC" "${COMMON[@]}" "${CORE[@]}" \
    "$ROOT/tests/slim64fs_fsck_v6_2_1_test.c" \
    "${LDFLAGS_ARR[@]}" \
    -o "$OUT/slim64fs_fsck_v6_2_1_test"

"$CC" "${COMMON[@]}" "${CORE[@]}" \
    "$ROOT/tests/slim64fs_debug_test.c" \
    "${LDFLAGS_ARR[@]}" \
    -o "$OUT/slim64fs_debug_test"

"$CC" "${COMMON[@]}" \
    "$ROOT/tests/slim64fs_bench_test.c" \
    "${LDFLAGS_ARR[@]}" \
    -o "$OUT/slim64fs_bench_test"

"$CC" "${COMMON[@]}" \
    "$ROOT/tools/slim64fs_burnin.c" \
    "${LDFLAGS_ARR[@]}" \
    -o "$OUT/slim64fs-burnin"

"$CC" "${COMMON[@]}" "${CORE[@]}" \
    "$ROOT/tools/s64_w7_txn_pending_test.c" \
    "${LDFLAGS_ARR[@]}" \
    -o "$OUT/s64_w7_txn_pending_test"

printf '%s\n' "$OUT"
