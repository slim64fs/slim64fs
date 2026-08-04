#!/usr/bin/env bash
# Called by xfstests as: $MOUNT_PROG [-t fuse] [-o opts] <image> <mountpoint>
# Extract last two positional args.
args=()
while [[ $# -gt 0 ]]; do
    case "$1" in
        -t|-o) shift 2;;
        *) args+=("$1"); shift;;
    esac
done
SRC="${args[-2]:-}"
TGT="${args[-1]:-}"
[[ -z "$SRC" || -z "$TGT" ]] && { echo "mount wrapper: bad args"; exit 1; }
BUILD="${SLIM64_BUILD_DIR:-/tmp/slim64fs-phase9}"
export PATH="$BUILD:$PATH"
fusermount3 -u "$TGT" 2>/dev/null || true
mkfs.slim64fs --force --size 256M "$SRC" >/dev/null 2>&1
slim64fs-fuse "$SRC" "$TGT" -f &
sleep 0.5
mountpoint -q "$TGT"
