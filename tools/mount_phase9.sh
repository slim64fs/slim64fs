#!/usr/bin/env bash
set -euo pipefail

BUILD_DIR="${SLIM64_BUILD_DIR:-/tmp/slim64fs-phase9}"
IMG="${1:-${TEST_DEV:-/tmp/slim64fs-test.img}}"
MNT="${2:-${TEST_DIR:-/tmp/slim64fs-test-mnt}}"
LOG="${SLIM64_FUSE_LOG:-/tmp/slim64fs-fuse.log}"
PIDFILE="${SLIM64_FUSE_PIDFILE:-/tmp/slim64fs-fuse.pid}"

mkdir -p "$MNT"
fusermount3 -u "$MNT" >/dev/null 2>&1 || true
"$BUILD_DIR/slim64fs-fuse" "$IMG" "$MNT" -f -s >"$LOG" 2>&1 &
pid=$!
echo "$pid" > "$PIDFILE"

for _ in $(seq 1 50); do
    if mountpoint -q "$MNT"; then
        printf '%s\n' "$MNT"
        exit 0
    fi
    if ! kill -0 "$pid" >/dev/null 2>&1; then
        cat "$LOG" >&2 || true
        exit 1
    fi
    sleep 0.1
done

cat "$LOG" >&2 || true
exit 1
