#!/usr/bin/env bash
# Called by xfstests as: $UMOUNT_PROG <device_or_mountpoint>
# We always unmount by mountpoint since TEST_DEV is an image file.
MNT="/tmp/slim64fs-xfstests-mnt"
fusermount3 -u "$MNT" 2>/dev/null || fusermount -u "$MNT" 2>/dev/null || true
