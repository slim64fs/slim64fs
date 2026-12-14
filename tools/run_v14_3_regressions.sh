#!/usr/bin/env bash
# V14.3 regression gate for the 2026-10-24 audit (audit/20261024_source_audit.md):
#   A1  crafted symlink (first_block=0, size>0) -> readlink must return EIO, daemon lives
#   A2  doomed hole-write fails ENOSPC before copying; successful one does not stay resident
#   A3  concurrent O_CREAT (no O_TRUNC) never truncates the winner's data
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$("$ROOT/tools/build_phase9.sh")"
MKFS="$BUILD_DIR/mkfs.slim64fs"
FUSE="$BUILD_DIR/slim64fs-fuse"
WORK="${1:-/tmp/slim64fs-v14_3}"
rm -rf "$WORK"; mkdir -p "$WORK/mnt"
FAILS=0
pass() { echo "[PASS] $*"; }
fail() { echo "[FAIL] $*"; FAILS=$((FAILS + 1)); }

mount_img() {
    "$FUSE" "$1" "$WORK/mnt" >>"$WORK/fuse.out" 2>&1 &
    for _ in $(seq 1 100); do mountpoint -q "$WORK/mnt" && return 0; sleep 0.1; done
    echo "mount failed"; cat "$WORK/fuse.out"; exit 2
}
umount_img() { fusermount3 -u "$WORK/mnt" 2>/dev/null || true; sleep 0.3; }
daemon_pid() { pgrep -n -f "slim64fs-fuse $1" || true; }

# ---- A1 ----
IMG="$WORK/a1.img"
"$MKFS" --size 64M --force "$IMG" >/dev/null
mount_img "$IMG"; ln -s /target "$WORK/mnt/link"; umount_img
python3 - "$IMG" <<'PY'
# Zero the symlink's first_block in both inode tables, re-CRC both regions and commits.
import sys
img = sys.argv[1]; data = bytearray(open(img, "rb").read())
rd = lambda o, n: int.from_bytes(data[o:o + n], "little")
BM, BMN, IT, ITN, SBM, SIT, IC = rd(56,8), rd(64,8), rd(72,8), rd(80,8), rd(96,8), rd(104,8), rd(88,8)
CA, CB = IT + ITN, rd(112, 8)
ioff = lambda ino: (IT + (ino - 1) // 32) * 4096 + ((ino - 1) % 32) * 128
off = next(ioff(i) for i in range(1, IC + 1) if (rd(ioff(i), 2) & 0o170000) == 0o120000)
for base in (IT, SIT):
    o = base * 4096 + (off - IT * 4096) + 20
    data[o:o + 8] = bytes(8)
T = []
for i in range(256):
    c = i
    for _ in range(8): c = (c >> 1) ^ (0x82F63B78 if c & 1 else 0)
    T.append(c)
def crc(b):
    c = 0xFFFFFFFF
    for x in b: c = (c >> 8) ^ T[(c ^ x) & 0xFF]
    return c ^ 0xFFFFFFFF
reg = lambda s, n: crc(bytes(data[s * 4096:(s + n) * 4096]))
crcs = [reg(BM, BMN), reg(IT, ITN), reg(SBM, BMN), reg(SIT, ITN)]
gen = max(rd(CA * 4096 + 12, 4), rd(CB * 4096 + 12, 4)) + 1
w = bytearray(104)
w[0:8] = (0x533634434D543100).to_bytes(8, "little")
w[8:12] = data[8:12]
w[12:16] = gen.to_bytes(4, "little")
for k, v in enumerate(crcs): w[16 + 4 * k:20 + 4 * k] = v.to_bytes(4, "little")
w[32:36] = crc(bytes(w)).to_bytes(4, "little")
for blk in (CA, CB): data[blk * 4096:blk * 4096 + 104] = w
open(img, "wb").write(data)
PY
mount_img "$IMG"
err=$(python3 -c 'import os,sys,errno
try: print("ok:" + os.readlink(sys.argv[1]))
except OSError as e: print(errno.errorcode.get(e.errno, e.errno))' "$WORK/mnt/link")
if [ "$err" = "EIO" ] && mountpoint -q "$WORK/mnt" && ls "$WORK/mnt" >/dev/null 2>&1; then
    pass "A1 crafted symlink -> EIO, mount alive"
else
    fail "A1 expected EIO and a live mount, got: $err"
fi
umount_img; rm -f "$IMG"

# ---- A2 ----
IMG="$WORK/a2.img"; truncate -s 7G "$IMG"
"$MKFS" --size 7G --force "$IMG" >/dev/null
mount_img "$IMG"; P=$(daemon_pid "$IMG")
truncate -s 2G "$WORK/mnt/big"
t0=$(date +%s%N)
if dd if=/dev/zero of="$WORK/mnt/big" bs=4096 count=1 seek=1572864 conv=notrunc status=none 2>"$WORK/dd.err"; then
    fail "A2 6 GiB rewrite on a 7G volume unexpectedly succeeded"
else
    ms=$(( ($(date +%s%N) - t0) / 1000000 ))
    if grep -q "No space" "$WORK/dd.err" && [ "$ms" -lt 500 ]; then
        pass "A2 doomed hole-write -> ENOSPC in ${ms} ms"
    else
        fail "A2 expected fast ENOSPC, got '$(cat "$WORK/dd.err")' in ${ms} ms"
    fi
fi
rm -f "$WORK/mnt/big"; truncate -s 256M "$WORK/mnt/big"
dd if=/dev/zero of="$WORK/mnt/big" bs=4096 count=1 seek=131072 conv=notrunc status=none
rss=$(awk '/VmRSS/{print $2}' "/proc/$P/status")
if [ "$rss" -lt 65536 ]; then pass "A2 hole-write payload released (RSS ${rss} kB)"
else fail "A2 hole-write payload still resident (RSS ${rss} kB)"; fi
umount_img; rm -f "$IMG"

# ---- A3 ----
IMG="$WORK/a3.img"
"$MKFS" --size 128M --force "$IMG" >/dev/null
mount_img "$IMG"
lost=$(python3 - "$WORK/mnt" 100 <<'PY'
import os, sys, multiprocessing as mp
d, n = sys.argv[1], int(sys.argv[2])
def writer(p, bar):
    bar.wait(); fd = os.open(p, os.O_CREAT | os.O_WRONLY, 0o644)
    os.write(fd, b"WINNER"); os.close(fd)
def opener(p, bar):
    bar.wait()
    for _ in range(20): os.close(os.open(p, os.O_CREAT | os.O_WRONLY, 0o644))
lost = 0
for i in range(n):
    p = os.path.join(d, f"f{i}"); bar = mp.Barrier(2)
    ps = [mp.Process(target=f, args=(p, bar)) for f in (writer, opener)]
    for x in ps: x.start()
    for x in ps: x.join()
    lost += open(p, "rb").read() != b"WINNER"
print(lost)
PY
)
if [ "$lost" = "0" ]; then pass "A3 concurrent O_CREAT preserved data (100/100)"
else fail "A3 concurrent O_CREAT truncated $lost/100"; fi
umount_img; rm -f "$IMG"

echo "PASS/FAIL: $((5 - FAILS))/$FAILS"
[ "$FAILS" -eq 0 ]
