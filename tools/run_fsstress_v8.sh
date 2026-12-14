#!/usr/bin/env bash
# run_fsstress_v8.sh — V8.4 fsstress crash loop
#
# Runs fsstress with periodic SIGKILL + remount + slim64fs-check.
# 100 iterations. Data loss acceptable. Metadata corruption is not.
#
# Extends run_fsstress.sh with crash loop behavior.
# fsstress lives in the xfstests tree. Set FSSTRESS_BIN if not on PATH.
#
# Usage:
#   tools/run_fsstress_v8.sh [--iterations N] [--ops N] [--image IMG] [--mount MNT]
#
# Acceptance: slim64fs-check passes every iteration.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$("$ROOT/tools/build_phase9.sh" --path)"

ITERATIONS=100
OPS=500
IMG=/tmp/slim64fs-fsstress.img
MNT=/tmp/slim64fs-fsstress-mnt
FSSTRESS_BIN="${FSSTRESS_BIN:-fsstress}"
LOG_DIR="$ROOT/logs/v8"
LOG="$LOG_DIR/fsstress_v8.log"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --iterations) ITERATIONS="$2"; shift 2 ;;
        --ops)        OPS="$2";        shift 2 ;;
        --image)      IMG="$2";        shift 2 ;;
        --mount)      MNT="$2";        shift 2 ;;
        *)            printf 'unknown arg: %s\n' "$1" >&2; exit 2 ;;
    esac
done

MKFS="$BUILD_DIR/mkfs.slim64fs"
FUSE="$BUILD_DIR/slim64fs-fuse"
CHECK="$BUILD_DIR/slim64fs-check"
PIDFILE=/tmp/slim64fs-fsstress-fuse.pid

for bin in "$MKFS" "$FUSE" "$CHECK"; do
    [[ -x "$bin" ]] || { printf 'missing: %s\n' "$bin" >&2; exit 1; }
done

if ! command -v "$FSSTRESS_BIN" >/dev/null 2>&1; then
    printf 'fsstress not found. Install xfstests or set FSSTRESS_BIN.\n' >&2
    printf 'On Ubuntu: sudo apt install xfstests\n' >&2
    exit 1
fi

mkdir -p "$MNT" "$LOG_DIR"
> "$LOG"

mount_fuse() {
    "$MKFS" --force --size 64M "$IMG" >/dev/null   # disposable test image
    _fuse_start
}

_fuse_start() {
    "$FUSE" "$IMG" "$MNT" -f -s >>"$LOG" 2>&1 &
    local pid=$!
    echo "$pid" > "$PIDFILE"
    for _ in $(seq 1 100); do
        mountpoint -q "$MNT" && return 0
        if ! kill -0 "$pid" >/dev/null 2>&1; then
            return 1
        fi
        sleep 0.1
    done
    return 1
}

# remount_fuse: mount the existing image (no mkfs) to trigger recovery
remount_fuse() {
    _fuse_start
}

lazy_unmount() {
    fusermount3 -uz "$MNT" >/dev/null 2>&1 || \
    fusermount -uz "$MNT" >/dev/null 2>&1 || true
    # wait for mount point to clear
    for _ in $(seq 1 30); do
        mountpoint -q "$MNT" 2>/dev/null || break
        sleep 0.1
    done
}

PASS=0
FAIL=0

printf 'V8.4 fsstress crash loop — %d iterations, %d ops each\n' "$ITERATIONS" "$OPS"
printf 'Log: %s\n' "$LOG"
printf '%s\n' "------------------------------------------------------------"

for i in $(seq 1 "$ITERATIONS"); do
    # fresh mkfs
    if ! mount_fuse; then
        printf '[FAIL] iter=%03d  reason=mount failed\n' "$i" | tee -a "$LOG"
        (( FAIL++ )) || true
        continue
    fi

    FUSE_PID="$(cat "$PIDFILE")"

    # run fsstress in background
    "$FSSTRESS_BIN" -d "$MNT" -n "$OPS" -p 1 -w >>"$LOG" 2>&1 &
    STRESS_PID=$!

    # kill FUSE after a random-ish interval (1–5 seconds)
    DELAY=$(( (RANDOM % 5) + 1 ))
    sleep "$DELAY"
    kill -9 "$FUSE_PID" >/dev/null 2>&1 || true
    wait "$FUSE_PID" 2>/dev/null || true

    # terminate fsstress if still running
    kill "$STRESS_PID" >/dev/null 2>&1 || true
    wait "$STRESS_PID" 2>/dev/null || true

    lazy_unmount

    # check raw crash image: exit 0 (clean), exit 1 (warnings or ORPHAN_INODE
    # deferred-reclaim) are acceptable; exit 2+ (corruption) is a failure
    "$CHECK" "$IMG" >>"$LOG" 2>&1 && chk_rc=0 || chk_rc=$?
    if [[ $chk_rc -ge 2 ]]; then
        cp "$IMG" "$LOG_DIR/fsstress_v8_fail_iter$(printf '%03d' "$i")_postcrash.img" 2>/dev/null || true
        printf '[FAIL] iter=%03d  reason=slim64fs-check failed after crash (rc=%d)\n' "$i" "$chk_rc" | tee -a "$LOG"
        (( FAIL++ )) || true
        continue
    fi

    # recovery remount: mount the crashed image (no mkfs) — triggers shadow restore
    if ! remount_fuse; then
        printf '[FAIL] iter=%03d  reason=recovery remount failed\n' "$i" | tee -a "$LOG"
        (( FAIL++ )) || true
        continue
    fi

    if ! find "$MNT" >/dev/null 2>&1; then
        printf '[FAIL] iter=%03d  reason=find traversal failed after recovery remount\n' "$i" | tee -a "$LOG"
        fusermount3 -uz "$MNT" >/dev/null 2>&1 || true
        (( FAIL++ )) || true
        continue
    fi

    # clean unmount and post-recovery check: exit 1 (ORPHAN_INODE deferred-reclaim)
    # is tolerable; exit 2+ (corruption) is a failure
    fusermount3 -u "$MNT" >/dev/null 2>&1 || lazy_unmount
    sleep 0.2

    "$CHECK" "$IMG" >>"$LOG" 2>&1 && chk_rc=0 || chk_rc=$?
    if [[ $chk_rc -ge 2 ]]; then
        cp "$IMG" "$LOG_DIR/fsstress_v8_fail_iter$(printf '%03d' "$i")_postunmount.img" 2>/dev/null || true
        printf '[FAIL] iter=%03d  reason=slim64fs-check failed after recovery unmount (rc=%d)\n' "$i" "$chk_rc" | tee -a "$LOG"
        (( FAIL++ )) || true
        continue
    fi

    printf '[PASS] iter=%03d\n' "$i" | tee -a "$LOG"
    (( PASS++ )) || true
done

printf '\n%s\n' "------------------------------------------------------------"
printf 'V8.4 fsstress crash loop: %d passed, %d failed of %d\n' \
       "$PASS" "$FAIL" "$ITERATIONS" | tee -a "$LOG"

(( FAIL == 0 )) && exit 0 || exit 1
