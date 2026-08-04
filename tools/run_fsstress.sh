#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$("$ROOT/tools/build_phase9.sh")"
export SLIM64_BUILD_DIR="$BUILD_DIR"
IMG="${1:-/tmp/slim64fs-fsstress.img}"
MNT="${2:-/tmp/slim64fs-fsstress-mnt}"

"$ROOT/tools/reset_phase9_image.sh" "$IMG" >/dev/null
"$ROOT/tools/mount_phase9.sh" "$IMG" "$MNT" >/dev/null
trap '"$ROOT/tools/unmount_phase9.sh" "$MNT" >/dev/null 2>&1 || true' EXIT

mkdir -p "$MNT/stress"
for i in $(seq 1 19); do
    printf "payload-%s" "$i" > "$MNT/stress/f$i"
    if (( i % 3 == 0 )); then mv "$MNT/stress/f$i" "$MNT/stress/g$i"; fi
    if (( i % 5 == 0 )); then ln -s "g$((i-2))" "$MNT/stress/l$i" 2>/dev/null || true; fi
    if (( i % 7 == 0 )); then rm -f "$MNT/stress/f$((i-6))"; fi
done
sync
"$ROOT/tools/unmount_phase9.sh" "$MNT" >/dev/null
trap - EXIT
"$BUILD_DIR/slim64fs-check" "$IMG" >/dev/null
printf 'phase9 fsstress-lite ok\n'
