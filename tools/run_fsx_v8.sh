#!/usr/bin/env bash
# run_fsx_v8.sh — V8.3 adversarial correctness test via fsx
#
# Runs fsx -N 10000 -S 42 against a mounted slim64fs image.
# Finds: off-by-one after partial write, truncate-then-extend corruption,
# stale data after non-aligned overwrite, size mismatch after mixed append/overwrite.
#
# fsx lives in the xfstests tree. Set FSX_BIN if not on PATH.
#
# Usage:
#   tools/run_fsx_v8.sh [--image IMG] [--mount MNT] [--ops N]
#
# Acceptance: zero assertion failures, zero data mismatches.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$("$ROOT/tools/build_phase9.sh" --path)"

IMG=/tmp/slim64fs-fsx.img
MNT=/tmp/slim64fs-fsx-mnt
OPS=10000
SEED=42
FSX_BIN="${FSX_BIN:-fsx}"
LOG_DIR="$ROOT/logs/v8"
LOG="$LOG_DIR/fsx_v8.log"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --image) IMG="$2";  shift 2 ;;
        --mount) MNT="$2";  shift 2 ;;
        --ops)   OPS="$2";  shift 2 ;;
        *)       printf 'unknown arg: %s\n' "$1" >&2; exit 2 ;;
    esac
done

MKFS="$BUILD_DIR/mkfs.slim64fs"
FUSE="$BUILD_DIR/slim64fs-fuse"
PIDFILE=/tmp/slim64fs-fsx-fuse.pid

for bin in "$MKFS" "$FUSE"; do
    [[ -x "$bin" ]] || { printf 'missing: %s\n' "$bin" >&2; exit 1; }
done

if ! command -v "$FSX_BIN" >/dev/null 2>&1; then
    printf 'fsx not found. Install xfstests or set FSX_BIN.\n' >&2
    printf 'On Ubuntu: sudo apt install xfstests\n' >&2
    exit 1
fi

mkdir -p "$MNT" "$LOG_DIR"

cleanup() {
    fusermount3 -u "$MNT" >/dev/null 2>&1 || fusermount3 -uz "$MNT" >/dev/null 2>&1 || true
}
trap cleanup EXIT

# Format and mount
"$MKFS" "$IMG" --size 64M >/dev/null
"$FUSE" "$IMG" "$MNT" -f -s >"$LOG" 2>&1 &
echo $! > "$PIDFILE"

# Wait for mount
for _ in $(seq 1 100); do
    mountpoint -q "$MNT" && break
    if ! kill -0 "$(cat "$PIDFILE")" >/dev/null 2>&1; then
        printf 'FUSE failed to start. Log:\n' >&2; cat "$LOG" >&2; exit 1
    fi
    sleep 0.1
done
mountpoint -q "$MNT" || { printf 'mount timeout\n' >&2; exit 1; }

printf 'Running: fsx -N %d -S %d %s/fsx_testfile\n' "$OPS" "$SEED" "$MNT"
printf 'Log: %s\n' "$LOG"

set +e
"$FSX_BIN" -N "$OPS" -S "$SEED" "$MNT/fsx_testfile" 2>&1 | tee -a "$LOG"
FSX_RC=${PIPESTATUS[0]}
set -e

fusermount3 -u "$MNT" >/dev/null 2>&1 || true
trap - EXIT

if (( FSX_RC == 0 )); then
    printf '\nfsx V8.3: PASS — %d operations, zero failures\n' "$OPS"
    exit 0
else
    printf '\nfsx V8.3: FAIL — rc=%d (see %s)\n' "$FSX_RC" "$LOG"
    exit 1
fi
