#!/usr/bin/env bash
set -euo pipefail

SLIM64_MKFS="${SLIM64_MKFS:-/tmp/slim64fs-phase9/mkfs.slim64fs}"
SLIM64_FUSE="${SLIM64_FUSE:-/tmp/slim64fs-phase9/slim64fs-fuse}"
TEST_DIR="${TEST_DIR:-/tmp/slim64fs-test-mnt}"
SCRATCH_MNT="${SCRATCH_MNT:-/tmp/slim64fs-scratch-mnt}"

# Clear stale loop devices from previous failed runs (mounted ones are protected).
losetup -D 2>/dev/null || true

# xfstests' common/config rejects plain image files for TEST_DEV — need block devices.
truncate -s 2G /tmp/slim64fs-test.img
truncate -s 2G /tmp/slim64fs-scratch.img

TEST_LOOP=$(losetup --find --show /tmp/slim64fs-test.img)
SCRATCH_LOOP=$(losetup --find --show /tmp/slim64fs-scratch.img)

cleanup() {
    fusermount3 -u "$TEST_DIR"    2>/dev/null || true
    fusermount3 -u "$SCRATCH_MNT" 2>/dev/null || true
    losetup -d "$TEST_LOOP"    2>/dev/null || true
    losetup -d "$SCRATCH_LOOP" 2>/dev/null || true
}
trap cleanup EXIT

export TEST_DEV="$TEST_LOOP"
export SCRATCH_DEV="$SCRATCH_LOOP"

mkdir -p "$TEST_DIR" "$SCRATCH_MNT"

# Pre-format TEST_DEV. xfstests init_rc will mount it via _test_mount.
"$SLIM64_MKFS" --size 2G --force "$TEST_LOOP" \
    || { echo "FATAL: mkfs slim64fs on TEST_LOOP ($TEST_LOOP) failed"; exit 1; }

cd /var/lib/xfstests
exec ./check "$@"
