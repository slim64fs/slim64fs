#!/bin/bash
# sanity_all.sh

WORK=/tmp/fs_sanity
mkdir -p $WORK

ok=0
fail=0

test_fs() {
    local name=$1
    local img=$WORK/${name}.img
    local mnt=$WORK/mnt_${name}
    mkdir -p $mnt

    echo -n "[$name] format... "
    dd if=/dev/zero of=$img bs=1M count=64 status=none
    $2 $img
    echo -n "mount... "
    $3 $img $mnt
    echo -n "write... "
    echo "hello $name" > $mnt/test.txt
    echo -n "read... "
    val=$(cat $mnt/test.txt)
    if [ "$val" = "hello $name" ]; then
        echo "OK"
        ok=$((ok+1))
    else
        echo "FAIL (got: $val)"
        fail=$((fail+1))
    fi
    fusermount -u $mnt 2>/dev/null || umount $mnt 2>/dev/null
}

# fat32 — mkfs.fat needs -F 32
fat32_fmt() { mkfs.fat -F 32 -q "$1"; }
fat32_mnt() { fusefat "$1" "$2"; }
test_fs "fat32" fat32_fmt fat32_mnt

# exfat
exfat_fmt() { mkfs.exfat -q "$1" > /dev/null 2>&1; }
exfat_mnt() { mount.exfat-fuse "$1" "$2"; }
test_fs "exfat" exfat_fmt exfat_mnt

# ext2
ext2_fmt() { mkfs.ext2 -q "$1"; }
ext2_mnt() { fuse2fs "$1" "$2" -o fakeroot,rw; }
test_fs "ext2" ext2_fmt ext2_mnt

echo ""
echo "Results: $ok passed, $fail failed"
