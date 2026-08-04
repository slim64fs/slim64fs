#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${SLIM64_BUILD_DIR:-$($ROOT/tools/build_phase9.sh)}"
FUSE_BIN="$BUILD_DIR/slim64fs-fuse"
MKFS_BIN="$BUILD_DIR/mkfs.slim64fs"

IMG="${IMG:-/tmp/slim64fs-loop-smoke.img}"
MNT="${MNT:-/tmp/slim64fs-loop-smoke-mnt}"
LOOP_DEV="${LOOP_DEV:-}"
FILES="${FILES:-100}"

cleanup() {
  set +e
  sync
  if mountpoint -q "$MNT"; then
    fusermount3 -u "$MNT" >/dev/null 2>&1 || fusermount -u "$MNT" >/dev/null 2>&1 || umount "$MNT" >/dev/null 2>&1
  fi
  if [[ -n "${FUSE_PID:-}" ]]; then
    kill "$FUSE_PID" >/dev/null 2>&1 || true
    wait "$FUSE_PID" >/dev/null 2>&1 || true
  fi
  if [[ -n "$LOOP_DEV" ]]; then
    losetup -d "$LOOP_DEV" >/dev/null 2>&1 || true
  fi
}
trap cleanup EXIT

mkdir -p "$MNT"
truncate -s 1G "$IMG"

if [[ -z "$LOOP_DEV" ]]; then
  LOOP_DEV="$(losetup --find --show "$IMG")"
else
  losetup "$LOOP_DEV" "$IMG"
fi

echo "[smoke_loop] loop device: $LOOP_DEV"
"$MKFS_BIN" "$LOOP_DEV" 262144

"$FUSE_BIN" "$LOOP_DEV" "$MNT" -f -s >/tmp/slim64fs-loop-smoke.log 2>&1 &
FUSE_PID=$!

for _ in $(seq 1 80); do
  if mountpoint -q "$MNT"; then
    break
  fi
  if ! kill -0 "$FUSE_PID" >/dev/null 2>&1; then
    cat /tmp/slim64fs-loop-smoke.log >&2 || true
    exit 1
  fi
  sleep 0.1
done

mountpoint -q "$MNT"

for i in $(seq 1 "$FILES"); do
  printf 'file-%03d\n' "$i" > "$MNT/f$i"
done
sync
fusermount3 -u "$MNT"
wait "$FUSE_PID" || true
FUSE_PID=""

"$FUSE_BIN" "$LOOP_DEV" "$MNT" -f -s >/tmp/slim64fs-loop-smoke.log 2>&1 &
FUSE_PID=$!
for _ in $(seq 1 80); do
  if mountpoint -q "$MNT"; then
    break
  fi
  if ! kill -0 "$FUSE_PID" >/dev/null 2>&1; then
    cat /tmp/slim64fs-loop-smoke.log >&2 || true
    exit 1
  fi
  sleep 0.1
done
mountpoint -q "$MNT"

for i in $(seq 1 "$FILES"); do
  test -f "$MNT/f$i"
  got="$(cat "$MNT/f$i")"
  [[ "$got" == "file-$(printf '%03d' "$i")" ]]
done

echo "[smoke_loop] PASS: $FILES files persisted across umount/remount"
