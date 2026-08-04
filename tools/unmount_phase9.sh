#!/usr/bin/env bash
set -euo pipefail

MNT="${1:-${TEST_DIR:-/tmp/slim64fs-test-mnt}}"
PIDFILE="${SLIM64_FUSE_PIDFILE:-/tmp/slim64fs-fuse.pid}"

sync || true
fusermount3 -u "$MNT" >/dev/null 2>&1 || true
if [[ -f "$PIDFILE" ]]; then
    pid="$(cat "$PIDFILE")"
    for _ in $(seq 1 30); do
        kill -0 "$pid" >/dev/null 2>&1 || break
        sleep 0.1
    done
    rm -f "$PIDFILE"
fi
