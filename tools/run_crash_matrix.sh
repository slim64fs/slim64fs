#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$("$ROOT/tools/build_phase9.sh")"
export SLIM64_BUILD_DIR="$BUILD_DIR"
IMG="${1:-/tmp/slim64fs-crash.img}"
MNT="${2:-/tmp/slim64fs-crash-mnt}"

"$ROOT/tools/reset_phase9_image.sh" "$IMG" >/dev/null
"$ROOT/tools/mount_phase9.sh" "$IMG" "$MNT" >/dev/null
printf durable > "$MNT/file"
sync
"$ROOT/tools/unmount_phase9.sh" "$MNT" >/dev/null

for block in 1 2; do
    cp "$IMG" "$IMG.block$block"
    printf '\377' | dd of="$IMG.block$block" bs=1 seek=$((4096 * block)) count=1 conv=notrunc status=none
    "$ROOT/tools/mount_phase9.sh" "$IMG.block$block" "$MNT" >/dev/null
    test "$(cat "$MNT/file")" = durable
    "$ROOT/tools/unmount_phase9.sh" "$MNT" >/dev/null
    "$BUILD_DIR/slim64fs-check" "$IMG.block$block" >/dev/null
done

printf 'phase9 crash matrix ok\n'
