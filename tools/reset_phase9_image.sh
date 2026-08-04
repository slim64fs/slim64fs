#!/usr/bin/env bash
set -euo pipefail

BUILD_DIR="${SLIM64_BUILD_DIR:-/tmp/slim64fs-phase9}"
IMG="${1:-${TEST_DEV:-/tmp/slim64fs-test.img}}"
BLOCKS="${SLIM64_TEST_BLOCKS:-4096}"

"$BUILD_DIR/mkfs.slim64fs" "$IMG" "$BLOCKS" >/dev/null
"$BUILD_DIR/slim64fs-check" "$IMG" >/dev/null
printf '%s\n' "$IMG"
