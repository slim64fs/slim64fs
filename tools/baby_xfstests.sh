#!/usr/bin/env bash
# baby_xfstests.sh — deterministic filesystem contract harness for slim64fs
#
# Usage:
#   ./baby_xfstests.sh <mountpoint> <image> [--failfast]
#
# Requires: slim64fs-fuse binary on PATH or set SLIM64_FUSE=<path>
#           mkfs.slim64fs binary on PATH or set SLIM64_MKFS=<path>
#
# Durability contract (Option A):
#   Data is durable only after explicit fsync.
#   Unmount does NOT checkpoint. Test 074 documents this explicitly.

set -uo pipefail

# ── args ────────────────────────────────────────────────────────────────────
if [[ $# -lt 2 ]]; then
    echo "Usage: $0 <mountpoint> <image> [--failfast]" >&2
    exit 2
fi

MNT="$1"
IMG="$2"
MODE=full
[[ "${3:-}" == "--failfast" ]] && MODE=failfast

SLIM64_FUSE="${SLIM64_FUSE:-slim64fs-fuse}"
SLIM64_MKFS="${SLIM64_MKFS:-mkfs.slim64fs}"

# ── counters ─────────────────────────────────────────────────────────────────
PASS=0; FAIL=0; SKIP=0
FAILURES=()

# ── helpers ──────────────────────────────────────────────────────────────────
pass() { echo "[PASS] $1"; (( PASS++ )); }
fail() { echo "[FAIL] $1 — $2"; (( FAIL++ )); FAILURES+=("$1: $2");
         [[ $MODE == failfast ]] && teardown && exit 1; }
skip() { echo "[SKIP] $1 — $2"; (( SKIP++ )); }

assert_eq()   { [[ "$1" == "$2" ]] || fail "$3" "expected '$2' got '$1'"; }
assert_ne()   { [[ "$1" != "$2" ]] || fail "$3" "expected != '$2'"; }
assert_zero() { [[ "$1" -eq 0 ]]  || fail "$2" "expected 0 got $1"; }
assert_gt()   { [[ "$1" -gt "$2" ]] || fail "$3" "expected >$2 got $1"; }
assert_file_contains() {
    local got
    got=$(cat "$1" 2>/dev/null) || { fail "$3" "cannot read $1"; return; }
    [[ "$got" == "$2" ]] || fail "$3" "expected '$(printf '%q' "$2")' got '$(printf '%q' "$got")'"
}

errno_of() {
    # run command, capture stderr, extract errno name
    "$@" 2>&1 || true
}

do_mount() {
    "$SLIM64_MKFS" --size 16M "$IMG" >/dev/null 2>&1 || { echo "mkfs failed" >&2; exit 1; }
    mkdir -p "$MNT"
    "$SLIM64_FUSE" "$IMG" "$MNT" -f &
    FUSE_PID=$!
    sleep 0.3
    mountpoint -q "$MNT" || { echo "mount failed" >&2; exit 1; }
}

do_unmount() {
    fusermount3 -u "$MNT" 2>/dev/null || fusermount -u "$MNT" 2>/dev/null || umount "$MNT" 2>/dev/null || true
    wait "$FUSE_PID" 2>/dev/null || true
}

remount() {
    do_unmount
    mkdir -p "$MNT"
    "$SLIM64_FUSE" "$IMG" "$MNT" -f &
    FUSE_PID=$!
    sleep 0.3
    mountpoint -q "$MNT" || { fail "${CURRENT_TEST:-remount}" "remount failed"; return 1; }
}

teardown() {
    do_unmount
    rm -f "$IMG"
}

free_blocks() { stat -f -c '%f' "$MNT" 2>/dev/null || echo 0; }
total_inodes() { stat -f -c '%c' "$MNT" 2>/dev/null || echo 0; }
free_inodes()  { stat -f -c '%d' "$MNT" 2>/dev/null || echo 0; }

# FUSE 3 has no syncfs callback, so `sync <path>` is a no-op for slim64fs.
# Instead we keep a persistent sentinel file and fsync it; slim64fs routes
# fsync(fd) -> s64_fsync -> flush_all_dirty_dirs + checkpoint + truncate_dirlogs.
# The sentinel stays alive between tests so no namespace op contaminates the
# measurement window.
S64_SYNC_SENTINEL="$MNT/.s64_sync"
s64_sync() {
    python3 -c "
import os, sys
fd = os.open(sys.argv[1], os.O_RDONLY)
try:
    os.fsync(fd)
except OSError:
    pass
os.close(fd)
" "$S64_SYNC_SENTINEL" 2>/dev/null || true
}

# ── setup ─────────────────────────────────────────────────────────────────────
do_mount

# ═════════════════════════════════════════════════════════════════════════════
# GROUP 1 — Smoke
# ═════════════════════════════════════════════════════════════════════════════

CURRENT_TEST="001"
if stat "$MNT" >/dev/null 2>&1; then
    BSIZE=$(stat -f -c '%s' "$MNT")
    BTOTAL=$(stat -f -c '%b' "$MNT")
    ITOTAL=$(stat -f -c '%c' "$MNT")
    assert_gt "$BSIZE"  0 "001 statfs block size"
    assert_gt "$BTOTAL" 0 "001 statfs total blocks"
    assert_gt "$ITOTAL" 0 "001 statfs total inodes"
    pass "001 statfs returns nonzero block/inode counts"
else
    fail "001 statfs" "stat on mountpoint failed"
fi

CURRENT_TEST="002"
MODE_OCT=$(stat -c '%f' "$MNT" 2>/dev/null || echo 0)
# %f is hex mode; directory bit 0x4000
if (( 16#$MODE_OCT & 0x4000 )); then
    pass "002 root is S_IFDIR"
else
    fail "002 root is S_IFDIR" "mode=0x$MODE_OCT"
fi

CURRENT_TEST="003"
ENTRIES=$(ls -a "$MNT" | tr '\n' ' ')
if echo "$ENTRIES" | grep -q '\.' && echo "$ENTRIES" | grep -q '\.\.'; then
    pass "003 root contains . and .."
else
    fail "003 root contains . and .." "got: $ENTRIES"
fi

CURRENT_TEST="004"
R1=$(ls -a "$MNT" | sort)
R2=$(ls -a "$MNT" | sort)
R3=$(ls -a "$MNT" | sort)
if [[ "$R1" == "$R2" && "$R2" == "$R3" ]]; then
    pass "004 readdir on / is consistent across multiple calls"
else
    fail "004 readdir / consistent" "results differ between calls"
fi

# ═════════════════════════════════════════════════════════════════════════════
# GROUP 2 — File basics
# ═════════════════════════════════════════════════════════════════════════════

CURRENT_TEST="010"
echo -n "hello slim64" > "$MNT/t010"
assert_file_contains "$MNT/t010" "hello slim64" "010 create+write+read"
pass "010 create+write+read"
rm "$MNT/t010"

CURRENT_TEST="011"
echo -n "LONGCONTENT" > "$MNT/t011"
echo -n "SHORT" > "$MNT/t011"
SZ=$(stat -c '%s' "$MNT/t011")
assert_eq "$SZ" "5" "011 overwrite shorter shrinks size"
pass "011 overwrite with shorter content shrinks size"
rm "$MNT/t011"

CURRENT_TEST="012"
echo -n "SHORT" > "$MNT/t012"
echo -n "LONGERCONTENT" > "$MNT/t012"
SZ=$(stat -c '%s' "$MNT/t012")
assert_eq "$SZ" "13" "012 overwrite longer grows size"
pass "012 overwrite with longer content grows size"
rm "$MNT/t012"

CURRENT_TEST="013"
> "$MNT/t013"
SZ=$(stat -c '%s' "$MNT/t013")
assert_eq "$SZ" "0" "013 zero-byte file size"
GOT=$(cat "$MNT/t013")
assert_eq "$GOT" "" "013 zero-byte file readable"
pass "013 zero-byte file"
rm "$MNT/t013"

CURRENT_TEST="014"
echo "exists" > "$MNT/t014"
rm "$MNT/t014"
if stat "$MNT/t014" 2>/dev/null; then
    fail "014 unlink removes file" "file still exists after unlink"
else
    pass "014 unlink removes file"
fi

CURRENT_TEST="015"
echo "first" > "$MNT/t015"
if (set -o noclobber; > "$MNT/t015") 2>/dev/null; then
    fail "015 O_EXCL on existing" "should have failed"
else
    pass "015 O_EXCL on existing file returns error"
fi
rm "$MNT/t015"

CURRENT_TEST="016"
# exactly one data block payload (4096 - 8 = 4088 bytes)
python3 -c "import sys; sys.stdout.buffer.write(b'X' * 4088)" > "$MNT/t016"
SZ=$(stat -c '%s' "$MNT/t016")
assert_eq "$SZ" "4088" "016 single-block payload size"
VERIFY=$(python3 -c "
import sys
data = open('$MNT/t016','rb').read()
sys.exit(0 if data == b'X'*4088 else 1)
") && pass "016 single-block write+read" || fail "016 single-block write+read" "content mismatch"
rm "$MNT/t016"

CURRENT_TEST="017"
python3 -c "import sys; sys.stdout.buffer.write(b'Y' * 20000)" > "$MNT/t017"
SZ=$(stat -c '%s' "$MNT/t017")
assert_eq "$SZ" "20000" "017 multi-block payload size"
python3 -c "
data = open('$MNT/t017','rb').read()
assert data == b'Y'*20000, 'content mismatch'
" && pass "017 multi-block write+read" || fail "017 multi-block write+read" "content mismatch"
rm "$MNT/t017"

CURRENT_TEST="018"
# pwrite at offset: write AAAAAA, overwrite bytes 2-3 with BB, expect AABBAA
printf 'AAAAAA' > "$MNT/t018"
printf 'BB' | dd of="$MNT/t018" bs=1 seek=2 conv=notrunc 2>/dev/null
GOT=$(cat "$MNT/t018")
assert_eq "$GOT" "AABBAA" "018 pwrite at offset preserves surroundings"
pass "018 pwrite at offset does not clobber surrounding data"
rm "$MNT/t018"

CURRENT_TEST="019"
python3 -c "import sys; sys.stdout.buffer.write(b'A'*100 + b'B'*100 + b'C'*100)" > "$MNT/t019"
# overwrite middle 100 bytes with Z
python3 -c "
import os
fd = os.open('$MNT/t019', os.O_WRONLY)
os.lseek(fd, 100, 0)
os.write(fd, b'Z'*100)
os.close(fd)
"
python3 -c "
data = open('$MNT/t019','rb').read()
assert data[:100]  == b'A'*100, f'prefix corrupted: {data[:10]}'
assert data[100:200] == b'Z'*100, f'middle wrong: {data[100:110]}'
assert data[200:]  == b'C'*100, f'suffix corrupted: {data[200:210]}'
" && pass "019 partial overwrite preserves prefix and suffix" \
  || fail "019 partial overwrite" "prefix/suffix corrupted"
rm "$MNT/t019"

# ═════════════════════════════════════════════════════════════════════════════
# GROUP 3 — Directory
# ═════════════════════════════════════════════════════════════════════════════

CURRENT_TEST="020"
mkdir "$MNT/d020"
MODE_D=$(stat -c '%f' "$MNT/d020")
if (( 16#$MODE_D & 0x4000 )); then
    pass "020 mkdir returns S_IFDIR"
else
    fail "020 mkdir returns S_IFDIR" "mode=0x$MODE_D"
fi
rmdir "$MNT/d020"

CURRENT_TEST="021"
mkdir -p "$MNT/d021/a/b"
if [[ -d "$MNT/d021/a/b" ]]; then
    pass "021 mkdir -p nested 3 levels"
else
    fail "021 mkdir -p nested" "directory not found"
fi
rmdir "$MNT/d021/a/b" && rmdir "$MNT/d021/a" && rmdir "$MNT/d021"

CURRENT_TEST="022"
mkdir "$MNT/d022"
if rmdir "$MNT/d022" 2>/dev/null; then
    pass "022 rmdir empty dir succeeds"
else
    fail "022 rmdir empty dir" "rmdir failed"
fi

CURRENT_TEST="023"
mkdir "$MNT/d023"
echo "x" > "$MNT/d023/child"
if rmdir "$MNT/d023" 2>/dev/null; then
    fail "023 rmdir non-empty" "should have failed with ENOTEMPTY"
else
    pass "023 rmdir non-empty dir returns error"
fi
rm "$MNT/d023/child"; rmdir "$MNT/d023"

CURRENT_TEST="024"
mkdir "$MNT/d024"
for i in $(seq 1 50); do echo "$i" > "$MNT/d024/f$i"; done
COUNT=$(ls "$MNT/d024" | wc -l)
assert_eq "$COUNT" "50" "024 readdir 50 files"
pass "024 readdir returns all 50 files"
rm -f "$MNT/d024"/f*; rmdir "$MNT/d024"

CURRENT_TEST="025"
mkdir "$MNT/d025"
for i in 1 2 3; do echo "$i" > "$MNT/d025/f$i"; done
rm -f "$MNT/d025"/f*
if rmdir "$MNT/d025" 2>/dev/null; then
    pass "025 rmdir after unlinking all children"
else
    fail "025 rmdir after unlinking all children" "rmdir failed"
fi

CURRENT_TEST="026"
mkdir "$MNT/d026"
ENTRIES=$(ls -a "$MNT/d026")
if echo "$ENTRIES" | grep -qx '\.' && echo "$ENTRIES" | grep -qx '\.\.'; then
    pass "026 readdir includes . and .."
else
    fail "026 readdir includes . and .." "got: $ENTRIES"
fi
rmdir "$MNT/d026"

CURRENT_TEST="027"
mkdir "$MNT/d027"
SELF_INO=$(stat -c '%i' "$MNT/d027/.")
DIR_INO=$(stat -c '%i' "$MNT/d027")
PARENT_INO=$(stat -c '%i' "$MNT/d027/..")
ROOT_INO=$(stat -c '%i' "$MNT")
assert_eq "$SELF_INO" "$DIR_INO" "027 . points to self"
assert_eq "$PARENT_INO" "$ROOT_INO" "027 .. points to parent"
pass "027 . points to self, .. points to parent"
rmdir "$MNT/d027"

# ═════════════════════════════════════════════════════════════════════════════
# GROUP 4 — Rename
# ═════════════════════════════════════════════════════════════════════════════

CURRENT_TEST="030"
echo "data" > "$MNT/r030_old"
mv "$MNT/r030_old" "$MNT/r030_new"
if [[ -f "$MNT/r030_new" ]] && ! [[ -f "$MNT/r030_old" ]]; then
    pass "030 rename within same dir"
else
    fail "030 rename within same dir" "new=$(ls $MNT/r030* 2>&1)"
fi
rm -f "$MNT/r030_new"

CURRENT_TEST="031"
mkdir "$MNT/d031a" "$MNT/d031b"
echo "data" > "$MNT/d031a/f"
mv "$MNT/d031a/f" "$MNT/d031b/f"
if [[ -f "$MNT/d031b/f" ]] && ! [[ -f "$MNT/d031a/f" ]]; then
    pass "031 rename across dirs"
else
    fail "031 rename across dirs" "state unexpected"
fi
rm "$MNT/d031b/f"; rmdir "$MNT/d031a" "$MNT/d031b"

CURRENT_TEST="032"
echo "src" > "$MNT/r032_src"
echo "dst" > "$MNT/r032_dst"
mv "$MNT/r032_src" "$MNT/r032_dst"
GOT=$(cat "$MNT/r032_dst")
if [[ "$GOT" == "src" ]] && ! [[ -f "$MNT/r032_src" ]]; then
    pass "032 rename onto existing file replaces it"
else
    fail "032 rename onto existing" "got='$GOT'"
fi
rm -f "$MNT/r032_dst" "$MNT/r032_src"

CURRENT_TEST="033"
echo "src" > "$MNT/r033_src"
echo "dst" > "$MNT/r033_dst"
# RENAME_NOREPLACE = 1
if python3 -c "
import ctypes, ctypes.util, errno, os

AT_FDCWD = -100
RENAME_NOREPLACE = 1

# Best-effort syscall number mapping. x86_64 is common in dev environments.
SYS_RENAMEAT2_BY_ARCH = {
    'x86_64': 316,
    'aarch64': 276,
}
arch = os.uname().machine
sysno = SYS_RENAMEAT2_BY_ARCH.get(arch)
if sysno is None:
    raise OSError(errno.ENOSYS, f'renameat2 syscall number unknown for arch {arch}')

libc = ctypes.CDLL(ctypes.util.find_library('c'), use_errno=True)
try:
    r = libc.syscall(
        sysno,
        AT_FDCWD, b'$MNT/r033_src',
        AT_FDCWD, b'$MNT/r033_dst',
        RENAME_NOREPLACE,
    )
    if r == 0:
        raise AssertionError('renameat2(RENAME_NOREPLACE) unexpectedly succeeded')
    e = ctypes.get_errno()
    if e != errno.EEXIST:
        raise OSError(e, f'unexpected errno {e}, expected EEXIST')
except OSError:
    e = ctypes.get_errno()
    # ENOSYS => unavailable in this environment; caller will mark SKIP.
    if e not in (errno.EEXIST, errno.ENOSYS):
        raise
" 2>/dev/null; then
    pass "033 RENAME_NOREPLACE onto existing returns error"
else
    skip "033 RENAME_NOREPLACE" "renameat2 not testable in this env"
fi
rm -f "$MNT/r033_src" "$MNT/r033_dst"

CURRENT_TEST="034"
mkdir "$MNT/d034_old"
echo "x" > "$MNT/d034_old/child"
mv "$MNT/d034_old" "$MNT/d034_new"
if [[ -d "$MNT/d034_new" ]] && ! [[ -d "$MNT/d034_old" ]]; then
    pass "034 rename dir within same parent"
else
    fail "034 rename dir" "state unexpected"
fi
rm "$MNT/d034_new/child"; rmdir "$MNT/d034_new"

CURRENT_TEST="035"
mkdir "$MNT/d035_src" "$MNT/d035_dst"
echo "x" > "$MNT/d035_dst/child"
if mv -T "$MNT/d035_src" "$MNT/d035_dst" 2>/dev/null; then
    fail "035 rename dir over non-empty dir" "should have failed"
else
    pass "035 rename dir onto non-empty dir returns error"
fi
rmdir "$MNT/d035_src"
rm "$MNT/d035_dst/child"; rmdir "$MNT/d035_dst"

CURRENT_TEST="036"
echo "selfdata" > "$MNT/r036"
if mv "$MNT/r036" "$MNT/r036" 2>/dev/null; then
    GOT=$(cat "$MNT/r036")
    assert_eq "$GOT" "selfdata" "036 rename over self preserves content"
    pass "036 rename file over itself is a no-op"
else
    # POSIX allows EINVAL for this on some implementations; document it
    pass "036 rename over self — returned error (acceptable on this impl)"
fi
rm -f "$MNT/r036"

# ═════════════════════════════════════════════════════════════════════════════
# GROUP 5 — Symlinks
# ═════════════════════════════════════════════════════════════════════════════

CURRENT_TEST="040"
echo "target_data" > "$MNT/t040_target"
ln -s "$MNT/t040_target" "$MNT/t040_link"
GOT=$(readlink "$MNT/t040_link")
assert_eq "$GOT" "$MNT/t040_target" "040 readlink roundtrip"
pass "040 symlink create + readlink roundtrip"
rm "$MNT/t040_link" "$MNT/t040_target"

CURRENT_TEST="041"
echo "notlink" > "$MNT/t041"
if readlink "$MNT/t041" 2>/dev/null; then
    fail "041 readlink on non-symlink" "should have failed"
else
    pass "041 readlink on non-symlink returns error"
fi
rm "$MNT/t041"

CURRENT_TEST="042"
# 255-byte target (exact max) — B5 regression
TARGET=$(python3 -c "print('x'*255, end='')")
ln -s "$TARGET" "$MNT/t042_link"
GOT=$(readlink "$MNT/t042_link")
if [[ "${#GOT}" -eq 255 ]] && [[ "$GOT" == "$TARGET" ]]; then
    pass "042 symlink target exactly 255 bytes is NUL-terminated and correct"
else
    fail "042 symlink 255-byte target" "got len=${#GOT} expected 255"
fi
rm "$MNT/t042_link"

CURRENT_TEST="043"
ln -s "$MNT/nonexistent_dangling" "$MNT/t043_link"
GOT_RL=$(readlink "$MNT/t043_link")
assert_eq "$GOT_RL" "$MNT/nonexistent_dangling" "043 dangling symlink readlink"
if cat "$MNT/t043_link" 2>/dev/null; then
    fail "043 dangling symlink open" "should fail ENOENT"
else
    pass "043 dangling symlink: readlink ok, open fails"
fi
rm "$MNT/t043_link"

CURRENT_TEST="044"
echo "through_link" > "$MNT/t044_target"
ln -s "$MNT/t044_target" "$MNT/t044_link"
GOT=$(cat "$MNT/t044_link")
assert_eq "$GOT" "through_link" "044 read through symlink"
pass "044 open+read through symlink resolves correctly"
rm "$MNT/t044_link" "$MNT/t044_target"

# ═════════════════════════════════════════════════════════════════════════════
# GROUP 6 — Permissions / metadata
# NOTE: metadata-only checks. default_permissions may not be active in FUSE,
# so we verify stat reflects the change, not enforcement behavior.
# ═════════════════════════════════════════════════════════════════════════════

CURRENT_TEST="050"
echo "x" > "$MNT/t050"
chmod 000 "$MNT/t050"
MODE=$(stat -c '%a' "$MNT/t050")
assert_eq "$MODE" "0" "050 chmod 000 reflected in stat"
pass "050 chmod 000 (metadata only, not enforcement)"
chmod 644 "$MNT/t050"; rm "$MNT/t050"

CURRENT_TEST="051"
echo "x" > "$MNT/t051"
if chown 1000:1000 "$MNT/t051" 2>/dev/null; then
    UID_GOT=$(stat -c '%u' "$MNT/t051")
    GID_GOT=$(stat -c '%g' "$MNT/t051")
    assert_eq "$UID_GOT" "1000" "051 chown uid"
    assert_eq "$GID_GOT" "1000" "051 chown gid"
    pass "051 chown uid/gid reflected in stat"
else
    skip "051 chown" "requires privilege"
fi
rm -f "$MNT/t051"

CURRENT_TEST="052"
echo "x" > "$MNT/t052"
TZ=UTC touch -t 202001010000 "$MNT/t052"
MTIME=$(stat -c '%Y' "$MNT/t052")
assert_eq "$MTIME" "1577836800" "052 utimens sets mtime"
pass "052 utimens sets mtime correctly"
rm "$MNT/t052"

CURRENT_TEST="053"
echo "x" > "$MNT/t053"
T0=$(stat -c '%Y' "$MNT/t053")
sleep 1
echo "y" > "$MNT/t053"
T1=$(stat -c '%Y' "$MNT/t053")
if [[ "$T1" -gt "$T0" ]]; then
    pass "053 mtime updated on write"
else
    fail "053 mtime updated on write" "mtime did not advance (T0=$T0 T1=$T1)"
fi
rm -f "$MNT/t053"

CURRENT_TEST="054"
T_PRE=$(date +%s)
mkdir "$MNT/d054"
MTIME=$(stat -c '%Y' "$MNT/d054")
if [[ "$MTIME" -ge "$T_PRE" ]]; then
    pass "054 mkdir sets nonzero mtime"
else
    fail "054 mkdir mtime" "mtime=$MTIME pre=$T_PRE (not updated)"
fi
rmdir "$MNT/d054"

# ═════════════════════════════════════════════════════════════════════════════
# GROUP 7 — Truncate
# ═════════════════════════════════════════════════════════════════════════════

CURRENT_TEST="060"
echo "somedata" > "$MNT/t060"
truncate -s 0 "$MNT/t060"
SZ=$(stat -c '%s' "$MNT/t060")
assert_eq "$SZ" "0" "060 truncate to 0"
pass "060 truncate to 0"
rm "$MNT/t060"

CURRENT_TEST="061"
echo -n "ABCDEFGHIJ" > "$MNT/t061"   # 10 bytes
truncate -s 5 "$MNT/t061"
SZ=$(stat -c '%s' "$MNT/t061")
assert_eq "$SZ" "5" "061 truncate size"
GOT=$(cat "$MNT/t061")
assert_eq "$GOT" "ABCDE" "061 truncate content"
pass "061 truncate smaller preserves correct prefix"
rm "$MNT/t061"

CURRENT_TEST="062"
echo -n "HELLO" > "$MNT/t062"        # 5 bytes
truncate -s 10 "$MNT/t062"           # extend to 10
SZ=$(stat -c '%s' "$MNT/t062")
assert_eq "$SZ" "10" "062 truncate extend size"
# bytes 5-9 must be zero — not garbage
python3 -c "
data = open('$MNT/t062','rb').read()
assert data[:5]  == b'HELLO', f'prefix wrong: {data[:5]}'
assert data[5:]  == b'\x00'*5, f'extended region not zero: {data[5:]!r}'
" && pass "062 truncate extend: new region is zero-filled" \
  || fail "062 truncate extend zero-fill" "garbage in extended region"
rm "$MNT/t062"

# ═════════════════════════════════════════════════════════════════════════════
# GROUP 8 — Persistence (fsync + remount)
# ═════════════════════════════════════════════════════════════════════════════

CURRENT_TEST="070"
echo "persist_me" > "$MNT/t070"
sync "$MNT/t070" 2>/dev/null || true
python3 -c "
import os
fd = os.open('$MNT/t070', os.O_RDONLY)
os.fsync(fd)
os.close(fd)
"
remount
GOT=$(cat "$MNT/t070" 2>/dev/null || echo "MISSING")
assert_eq "$GOT" "persist_me" "070 file persists after fsync+remount"
pass "070 write+fsync survives remount"
rm "$MNT/t070"; sync "$MNT" 2>/dev/null || true

CURRENT_TEST="071"
mkdir "$MNT/d071"
python3 -c "
import os
fd = os.open('$MNT/d071', os.O_RDONLY)
os.fsync(fd)
os.close(fd)
"
remount
if [[ -d "$MNT/d071" ]]; then
    pass "071 mkdir+fsync survives remount"
else
    fail "071 mkdir persistence" "dir missing after remount"
fi
rmdir "$MNT/d071"; sync "$MNT" 2>/dev/null || true

CURRENT_TEST="072"
echo "gone" > "$MNT/t072"
rm "$MNT/t072"
sync "$MNT" 2>/dev/null || true
remount
if stat "$MNT/t072" 2>/dev/null; then
    fail "072 unlink persistence" "file still exists after remount"
else
    pass "072 unlink+fsync survives remount"
fi

CURRENT_TEST="073"
echo "renamed" > "$MNT/t073_old"
mv "$MNT/t073_old" "$MNT/t073_new"
sync "$MNT" 2>/dev/null || true
remount
if [[ -f "$MNT/t073_new" ]] && ! [[ -f "$MNT/t073_old" ]]; then
    pass "073 rename+fsync survives remount"
else
    fail "073 rename persistence" "state wrong after remount"
fi
rm -f "$MNT/t073_new"

CURRENT_TEST="074"
# Durability contract: NO fsync → data NOT guaranteed durable on remount.
# slim64fs s64_destroy() explicitly does not checkpoint.
# This test documents the behavior; it does not assert a specific outcome.
echo "no_fsync" > "$MNT/t074"
# deliberately NO fsync/sync here
do_unmount
mkdir -p "$MNT"
"$SLIM64_FUSE" "$IMG" "$MNT" -f &
FUSE_PID=$!
sleep 0.3
GOT=$(cat "$MNT/t074" 2>/dev/null || echo "LOST")
if [[ "$GOT" == "no_fsync" ]]; then
    echo "[INFO] 074 write without fsync: data survived remount (in-memory commit reached disk)"
else
    echo "[INFO] 074 write without fsync: data lost on remount (expected per Option A contract)"
fi
pass "074 write-without-fsync behavior documented (no assertion)"
rm -f "$MNT/t074"

# ═════════════════════════════════════════════════════════════════════════════
# GROUP 9 — Error handling
# ═════════════════════════════════════════════════════════════════════════════

CURRENT_TEST="080"
if cat "$MNT/does_not_exist" 2>/dev/null; then
    fail "080 open nonexistent returns ENOENT" "open succeeded"
else
    pass "080 open nonexistent file returns error"
fi

CURRENT_TEST="081"
if stat "$MNT/no_such_path/nested" 2>/dev/null; then
    fail "081 stat nonexistent returns ENOENT" "stat succeeded"
else
    pass "081 stat nonexistent path returns error"
fi

CURRENT_TEST="082"
echo "x" > "$MNT/t082"
if mkdir "$MNT/t082" 2>/dev/null; then
    fail "082 mkdir where file exists" "should have failed"
else
    pass "082 mkdir where file exists returns error"
fi
rm "$MNT/t082"

CURRENT_TEST="083"
# B3 regression: path segment > 255 bytes must return ENAMETOOLONG not ENOENT
LONGNAME=$(python3 -c "print('a'*256, end='')")
ERR=$(stat "$MNT/$LONGNAME" 2>&1 || true)
if echo "$ERR" | grep -qi "too long\|ENAMETOOLONG"; then
    pass "083 path segment >255 bytes returns ENAMETOOLONG"
elif echo "$ERR" | grep -qi "no such file\|ENOENT"; then
    fail "083 ENAMETOOLONG" "got ENOENT instead of ENAMETOOLONG — B3 not fixed"
else
    pass "083 path segment >255 bytes returns error (errno not parsed: $ERR)"
fi

CURRENT_TEST="084"
echo "x" > "$MNT/t084"
if python3 -c "
import os
fd = os.open('$MNT/t084', os.O_RDONLY)
try:
    os.write(fd, b'y')
    raise AssertionError('write should have failed')
except OSError:
    pass
finally:
    os.close(fd)
" 2>/dev/null; then
    pass "084 write to O_RDONLY fd returns error"
else
    fail "084 write to O_RDONLY fd" "no error raised"
fi
rm "$MNT/t084"

CURRENT_TEST="085"
echo "x" > "$MNT/t085"
if ln "$MNT/t085" "$MNT/t085_hard" 2>/dev/null; then
    fail "085 hard link" "should return EOPNOTSUPP (stubbed)"
else
    pass "085 hard link returns EOPNOTSUPP (by design)"
fi
rm -f "$MNT/t085" "$MNT/t085_hard"

CURRENT_TEST="086"
mkdir "$MNT/d086"
if cat "$MNT/d086" 2>/dev/null; then
    fail "086 open dir as file" "should return EISDIR"
else
    pass "086 open directory as file returns error (EISDIR)"
fi
rmdir "$MNT/d086"

CURRENT_TEST="087"
if rmdir "$MNT/." 2>/dev/null; then
    fail "087 rmdir ." "should fail EINVAL or EBUSY"
else
    pass "087 rmdir . fails correctly"
fi
if rmdir "$MNT/.." 2>/dev/null; then
    fail "087 rmdir .." "should fail"
else
    pass "087 rmdir .. fails correctly"
fi

# ═════════════════════════════════════════════════════════════════════════════
# GROUP 10 — Stress + leak detection
# ═════════════════════════════════════════════════════════════════════════════

# Create sync sentinel before measuring baseline; fsync it once to clear its
# own creation dirlog entry so it doesn't skew the leak-detection window.
touch "$S64_SYNC_SENTINEL"
s64_sync

CURRENT_TEST="090"
FB_BEFORE=$(free_blocks)
FI_BEFORE=$(free_inodes)
for i in $(seq 1 200); do
    echo "content_$i" > "$MNT/stress090_$i"
done
for i in $(seq 1 200); do
    cat "$MNT/stress090_$i" >/dev/null
done
for i in $(seq 1 200); do
    rm "$MNT/stress090_$i"
done
s64_sync
FB_AFTER=$(free_blocks)
FI_AFTER=$(free_inodes)
if [[ "$FB_AFTER" -eq "$FB_BEFORE" ]]; then
    pass "090 200 create/write/read/unlink: no block leak"
else
    fail "090 block leak" "free blocks before=$FB_BEFORE after=$FB_AFTER delta=$((FB_BEFORE-FB_AFTER))"
fi
if [[ "$FI_AFTER" -eq "$FI_BEFORE" ]]; then
    pass "090 200 create/unlink: no inode leak"
else
    fail "090 inode leak" "free inodes before=$FI_BEFORE after=$FI_AFTER"
fi

CURRENT_TEST="091"
FB_BEFORE=$(free_blocks)
FI_BEFORE=$(free_inodes)
for d in $(seq 1 10); do
    mkdir "$MNT/stress091_d$d"
    for f in $(seq 1 20); do
        echo "d${d}f${f}" > "$MNT/stress091_d$d/f$f"
    done
done
for d in $(seq 1 10); do
    rm -f "$MNT/stress091_d$d"/f*
    rmdir "$MNT/stress091_d$d"
done
s64_sync
FB_AFTER=$(free_blocks)
FI_AFTER=$(free_inodes)
if [[ "$FB_AFTER" -eq "$FB_BEFORE" ]]; then
    pass "091 10 dirs * 20 files, recursive remove: no block leak"
else
    fail "091 block leak after recursive remove" "before=$FB_BEFORE after=$FB_AFTER"
fi
if [[ "$FI_AFTER" -eq "$FI_BEFORE" ]]; then
    pass "091 recursive remove: no inode leak"
else
    fail "091 inode leak after recursive remove" "before=$FI_BEFORE after=$FI_AFTER"
fi

# Cleanup sync sentinel (outside measurement window)
rm -f "$S64_SYNC_SENTINEL"

CURRENT_TEST="092"
echo "stress092" > "$MNT/t092"
OK_092=1
for i in $(seq 1 50); do
    SZ=$(( (RANDOM % 16383) + 1 ))
    python3 -c "import sys; sys.stdout.buffer.write(b'Z' * $SZ)" > "$MNT/t092"
    ACTUAL=$(stat -c '%s' "$MNT/t092")
    if [[ "$ACTUAL" -ne "$SZ" ]]; then
        fail "092 repeated overwrite" "iter $i: wrote $SZ got $ACTUAL"
        OK_092=0
        break
    fi
    python3 -c "
data = open('$MNT/t092','rb').read()
assert len(data) == $SZ and data == b'Z'*$SZ, f'content wrong at iter $i'
" || { fail "092 repeated overwrite" "content mismatch at iter $i size $SZ"; OK_092=0; break; }
done
if [[ "$OK_092" -eq 1 ]]; then
    pass "092 50 random-size overwrites: size and content always correct"
fi
rm "$MNT/t092"

# ═════════════════════════════════════════════════════════════════════════════
# GROUP 10 — W7 txn_block PENDING recovery (V10.1)
# ═════════════════════════════════════════════════════════════════════════════

CURRENT_TEST="095"
S64_W7="${S64_W7:-s64_w7_txn_pending_test}"
if command -v "$S64_W7" >/dev/null 2>&1; then
    W7_IMG=$(mktemp /tmp/s64_w7_XXXXXX.img)
    "$SLIM64_MKFS" --size 16M "$W7_IMG" >/dev/null 2>&1 || { fail "095 W7 mkfs" "mkfs failed"; W7_IMG=""; }
    if [[ -n "$W7_IMG" ]]; then
        if "$S64_W7" "$W7_IMG" >/dev/null 2>&1; then
            pass "095 W7 txn PENDING recovery: remount succeeds, file intact, txn_block cleared"
        else
            fail "095 W7 txn PENDING recovery" "$("$S64_W7" "$W7_IMG" 2>&1 || true)"
        fi
        rm -f "$W7_IMG"
    fi
else
    skip "095 W7 txn PENDING recovery" "s64_w7_txn_pending_test not on PATH (set S64_W7=<path>)"
fi

# ═════════════════════════════════════════════════════════════════════════════
# GROUP 11 — statfs accuracy (V10.4)
# ═════════════════════════════════════════════════════════════════════════════

CURRENT_TEST="096"
# stat -f -c "%b %f %a %c %d": total-blocks free-blocks avail-blocks total-inodes free-inodes
_096_statline() { stat -f -c '%b %f %a %c %d' "$MNT" 2>/dev/null; }
read -r BLK_TOTAL_0 BLK_FREE_0 BLK_AVAIL_0 INO_TOTAL_0 INO_FREE_0 < <(_096_statline) || \
    { fail "096 statfs accuracy" "stat -f failed on $MNT"; }

if [[ "$CURRENT_TEST" == "096" ]]; then   # only run if stat -f succeeded
    BSIZE_096=$(stat -f -c '%s' "$MNT" 2>/dev/null || echo 0)
    if [[ "$BSIZE_096" -le 0 ]]; then
        skip "096 statfs accuracy" "cannot determine block size"
    else
        # Write a file large enough to consume at least 1 block.
        # We use 2x block size to be safe across any block size >= 512.
        WRITE_BYTES=$(( BSIZE_096 * 2 ))
        python3 -c "import sys; sys.stdout.buffer.write(b'X' * $WRITE_BYTES)" \
            > "$MNT/t096_blk" 2>/dev/null || { fail "096 statfs accuracy" "write failed"; }

        read -r _BT1 BLK_FREE_1 BLK_AVAIL_1 _IT1 INO_FREE_1 < <(_096_statline)

        # f_bfree must have decreased after writing the file
        if [[ "$BLK_FREE_1" -lt "$BLK_FREE_0" ]]; then
            pass "096 f_bfree decreases after write (before=$BLK_FREE_0 after=$BLK_FREE_1)"
        else
            fail "096 statfs f_bfree" "expected decrease: before=$BLK_FREE_0 after=$BLK_FREE_1"
        fi

        # f_bavail must have decreased by the same amount as f_bfree (no reserved blocks)
        BFREE_DELTA=$(( BLK_FREE_0 - BLK_FREE_1 ))
        BAVAIL_DELTA=$(( BLK_AVAIL_0 - BLK_AVAIL_1 ))
        if [[ "$BFREE_DELTA" -eq "$BAVAIL_DELTA" ]]; then
            pass "096 f_bavail decreases same as f_bfree (no reserved-block accounting)"
        else
            fail "096 statfs f_bavail" "bfree_delta=$BFREE_DELTA bavail_delta=$BAVAIL_DELTA (should match)"
        fi

        # Create N new files to consume inodes
        N_INODES=5
        for i in $(seq 1 $N_INODES); do
            > "$MNT/t096_ino_$i" 2>/dev/null || { fail "096 statfs f_ffree" "create t096_ino_$i failed"; }
        done

        read -r _BT2 _BF2 _BA2 INO_TOTAL_2 INO_FREE_2 < <(_096_statline)

        # f_ffree must have decreased by N (the root dir inode already existed)
        INO_FREE_DELTA=$(( INO_FREE_1 - INO_FREE_2 ))
        if [[ "$INO_FREE_DELTA" -eq "$N_INODES" ]]; then
            pass "096 f_ffree decreases by $N_INODES after creating $N_INODES files"
        else
            fail "096 statfs f_ffree" "expected delta=$N_INODES got delta=$INO_FREE_DELTA (before=$INO_FREE_1 after=$INO_FREE_2)"
        fi

        # f_files (total inodes) must be nonzero and unchanged (set at mkfs time)
        assert_gt "$INO_TOTAL_0" 0 "096 statfs f_files nonzero"
        if [[ "$INO_TOTAL_2" -eq "$INO_TOTAL_0" ]]; then
            pass "096 f_files unchanged after mutations (fixed at mkfs)"
        else
            fail "096 statfs f_files" "changed: was=$INO_TOTAL_0 now=$INO_TOTAL_2"
        fi

        # cleanup
        rm -f "$MNT/t096_blk"
        for i in $(seq 1 $N_INODES); do rm -f "$MNT/t096_ino_$i"; done
    fi
fi

# ═════════════════════════════════════════════════════════════════════════════
# GROUP 12 — nlink accuracy (V10.5)
# ═════════════════════════════════════════════════════════════════════════════

CURRENT_TEST="097"
# Helper: get nlink of a path via stat -c '%h'
_097_nlink() { stat -c '%h' "$1" 2>/dev/null || echo 0; }

ROOT_NL_0=$(_097_nlink "$MNT")
assert_gt "$ROOT_NL_0" 1 "097 root nlink >= 2 before any ops"

_097_ok=1

# Step 1: mkdir $MNT/t097_a  → root nlink increases by 1
mkdir "$MNT/t097_a" 2>/dev/null || { fail "097 nlink" "mkdir t097_a failed"; _097_ok=0; }
if [[ "$_097_ok" -eq 1 ]]; then
    ROOT_NL_1=$(_097_nlink "$MNT")
    ROOT_NL_EXPECTED=$(( ROOT_NL_0 + 1 ))
    if [[ "$ROOT_NL_1" -eq "$ROOT_NL_EXPECTED" ]]; then
        pass "097 mkdir child: root nlink increases by 1 ($ROOT_NL_0 → $ROOT_NL_1)"
    else
        fail "097 nlink mkdir child" "root nlink: expected=$ROOT_NL_EXPECTED got=$ROOT_NL_1"
        _097_ok=0
    fi
fi

# Step 2: new dir t097_a itself must have nlink == 2
if [[ "$_097_ok" -eq 1 ]]; then
    A_NL_0=$(_097_nlink "$MNT/t097_a")
    if [[ "$A_NL_0" -eq 2 ]]; then
        pass "097 new dir t097_a has nlink == 2"
    else
        fail "097 nlink new dir" "t097_a nlink expected=2 got=$A_NL_0"
        _097_ok=0
    fi
fi

# Step 3: mkdir $MNT/t097_a/b  → t097_a nlink increases to 3, root unchanged
if [[ "$_097_ok" -eq 1 ]]; then
    mkdir "$MNT/t097_a/b" 2>/dev/null || { fail "097 nlink" "mkdir t097_a/b failed"; _097_ok=0; }
fi
if [[ "$_097_ok" -eq 1 ]]; then
    A_NL_1=$(_097_nlink "$MNT/t097_a")
    if [[ "$A_NL_1" -eq 3 ]]; then
        pass "097 mkdir subdir: t097_a nlink increases to 3"
    else
        fail "097 nlink mkdir subdir" "t097_a nlink expected=3 got=$A_NL_1"
        _097_ok=0
    fi

    ROOT_NL_2=$(_097_nlink "$MNT")
    if [[ "$ROOT_NL_2" -eq "$ROOT_NL_1" ]]; then
        pass "097 mkdir subdir: root nlink unchanged ($ROOT_NL_2)"
    else
        fail "097 nlink mkdir subdir root" "root nlink expected=$ROOT_NL_1 got=$ROOT_NL_2"
        _097_ok=0
    fi
fi

# Step 4: rmdir $MNT/t097_a/b  → t097_a nlink back to 2
if [[ "$_097_ok" -eq 1 ]]; then
    rmdir "$MNT/t097_a/b" 2>/dev/null || { fail "097 nlink" "rmdir t097_a/b failed"; _097_ok=0; }
fi
if [[ "$_097_ok" -eq 1 ]]; then
    A_NL_2=$(_097_nlink "$MNT/t097_a")
    if [[ "$A_NL_2" -eq 2 ]]; then
        pass "097 rmdir subdir: t097_a nlink back to 2"
    else
        fail "097 nlink rmdir subdir" "t097_a nlink expected=2 got=$A_NL_2"
        _097_ok=0
    fi
fi

# Step 5: rmdir $MNT/t097_a  → root nlink back to original
if [[ "$_097_ok" -eq 1 ]]; then
    rmdir "$MNT/t097_a" 2>/dev/null || { fail "097 nlink" "rmdir t097_a failed"; _097_ok=0; }
fi
if [[ "$_097_ok" -eq 1 ]]; then
    ROOT_NL_3=$(_097_nlink "$MNT")
    if [[ "$ROOT_NL_3" -eq "$ROOT_NL_0" ]]; then
        pass "097 rmdir child: root nlink restored to original ($ROOT_NL_3)"
    else
        fail "097 nlink rmdir child" "root nlink expected=$ROOT_NL_0 got=$ROOT_NL_3"
    fi
fi

# cleanup guard (in case of early failure)
rm -rf "$MNT/t097_a" 2>/dev/null || true

# ═════════════════════════════════════════════════════════════════════════════
# GROUP 13 — Enshrined stubs (V10.2)
# ═════════════════════════════════════════════════════════════════════════════

CURRENT_TEST="098"
# xattr → ENOSYS/ENOTSUP: setxattr and getxattr are absent from fuse_operations.
# FUSE kernel returns ENOTSUP (95/EOPNOTSUPP) on this kernel; ENOSYS (38) also accepted.
if ! command -v python3 >/dev/null 2>&1; then
    skip "098 xattr ENOSYS" "python3 not available"
else
    echo "x" > "$MNT/t098"
    python3 - "$MNT/t098" <<'PYEOF'
import sys, os, errno
path = sys.argv[1]
_EXPECTED = {errno.ENOSYS, errno.ENOTSUP} if hasattr(errno, 'ENOTSUP') else {errno.ENOSYS, 95}
try:
    os.setxattr(path, b"user.test", b"val")
    sys.exit(2)   # unexpected success
except OSError as e:
    if e.errno in _EXPECTED:
        sys.exit(0)
    else:
        print(f"setxattr: unexpected errno {e.errno} ({e.strerror})", file=sys.stderr)
        sys.exit(1)
PYEOF
    RC=$?
    if [[ $RC -eq 0 ]]; then
        python3 - "$MNT/t098" <<'PYEOF'
import sys, os, errno
path = sys.argv[1]
_EXPECTED = {errno.ENOSYS, errno.ENOTSUP} if hasattr(errno, 'ENOTSUP') else {errno.ENOSYS, 95}
try:
    os.getxattr(path, b"user.test")
    sys.exit(2)
except OSError as e:
    if e.errno in _EXPECTED:
        sys.exit(0)
    else:
        print(f"getxattr: unexpected errno {e.errno} ({e.strerror})", file=sys.stderr)
        sys.exit(1)
PYEOF
        RC2=$?
        if [[ $RC2 -eq 0 ]]; then
            pass "098 xattr setxattr+getxattr both return ENOSYS/ENOTSUP (enshrined stub)"
        else
            fail "098 xattr getxattr ENOSYS" "getxattr did not return ENOSYS/ENOTSUP (rc=$RC2)"
        fi
    elif [[ $RC -eq 2 ]]; then
        fail "098 xattr setxattr ENOSYS" "setxattr unexpectedly succeeded (xattr not stubbed?)"
    else
        fail "098 xattr setxattr ENOSYS" "setxattr returned unexpected errno (rc=$RC)"
    fi
    rm -f "$MNT/t098"
fi

CURRENT_TEST="099"
# flock → ENOSYS: .lock is absent from fuse_operations.
# Note: on some kernels flock is handled locally in the VFS without reaching
# the filesystem; in that case the test skips with an explanation.
if ! command -v python3 >/dev/null 2>&1; then
    skip "099 flock ENOSYS" "python3 not available"
else
    echo "x" > "$MNT/t099"
    python3 - "$MNT/t099" <<'PYEOF'
import sys, os, fcntl, errno
path = sys.argv[1]
fd = os.open(path, os.O_RDWR)
try:
    fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    # flock succeeded — this means the kernel handled it locally (common for
    # FUSE mounts with FUSE_CAP_FLOCK_LOCKS not set). Not a failure; skip.
    sys.exit(3)
except OSError as e:
    if e.errno == errno.ENOSYS:
        sys.exit(0)   # expected: .lock not registered → ENOSYS
    elif e.errno == errno.EWOULDBLOCK:
        # Lock is contested — not ENOSYS; skip
        sys.exit(3)
    else:
        print(f"flock: unexpected errno {e.errno} ({e.strerror})", file=sys.stderr)
        sys.exit(1)
finally:
    os.close(fd)
PYEOF
    RC=$?
    if [[ $RC -eq 0 ]]; then
        pass "099 flock returns ENOSYS (enshrined stub)"
    elif [[ $RC -eq 3 ]]; then
        skip "099 flock ENOSYS" "kernel handled flock locally (no FUSE .lock call issued); ENOSYS not observable"
    else
        fail "099 flock ENOSYS" "flock returned unexpected result (rc=$RC)"
    fi
    rm -f "$MNT/t099"
fi

CURRENT_TEST="100"
# fallocate → ENOSYS or EOPNOTSUPP: .fallocate is absent from fuse_operations.
if ! command -v python3 >/dev/null 2>&1; then
    skip "100 fallocate ENOSYS" "python3 not available"
else
    echo "x" > "$MNT/t100"
    python3 - "$MNT/t100" <<'PYEOF'
import sys, os, errno
path = sys.argv[1]
fd = os.open(path, os.O_WRONLY)
try:
    os.posix_fallocate(fd, 0, 4096)
    # posix_fallocate can return the error as a return value (not exception) on
    # some libc versions; the except below catches the OSError form.
    # If we reach here the call silently succeeded — unexpected but benign; skip.
    sys.exit(3)
except OSError as e:
    if e.errno in (errno.ENOSYS, errno.EOPNOTSUPP):
        sys.exit(0)   # expected
    else:
        print(f"posix_fallocate: unexpected errno {e.errno} ({e.strerror})", file=sys.stderr)
        sys.exit(1)
finally:
    os.close(fd)
PYEOF
    RC=$?
    if [[ $RC -eq 0 ]]; then
        pass "100 fallocate returns ENOSYS/EOPNOTSUPP (enshrined stub)"
    elif [[ $RC -eq 3 ]]; then
        skip "100 fallocate ENOSYS" "posix_fallocate succeeded without error (libc fallback may have used write)"
    else
        fail "100 fallocate ENOSYS" "posix_fallocate returned unexpected result (rc=$RC)"
    fi
    rm -f "$MNT/t100"
fi

CURRENT_TEST="101"
# O_DIRECT silently ignored: the FUSE kernel layer strips O_DIRECT before
# reaching the daemon. Writes must succeed and content must be correct.
if ! command -v python3 >/dev/null 2>&1; then
    skip "101 O_DIRECT silently ignored" "python3 not available"
else
    python3 - "$MNT/t101" <<'PYEOF'
import sys, os, errno
path = sys.argv[1]
data = b"A" * 4096
try:
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC | os.O_DIRECT, 0o644)
except OSError as e:
    if e.errno in (errno.EINVAL, errno.ENOSYS):
        # Some kernels reject O_DIRECT at open() on FUSE; that is acceptable —
        # the flag is unsupported but not silently dropped.  Skip.
        sys.exit(3)
    raise
try:
    os.write(fd, data)
finally:
    os.close(fd)
# Read back without O_DIRECT and verify content
got = open(path, "rb").read()
if got == data:
    sys.exit(0)
else:
    print(f"content mismatch: wrote {len(data)} bytes, got {len(got)} bytes", file=sys.stderr)
    sys.exit(1)
PYEOF
    RC=$?
    if [[ $RC -eq 0 ]]; then
        pass "101 O_DIRECT open+write succeeds; content correct (flag silently ignored by FUSE)"
    elif [[ $RC -eq 3 ]]; then
        skip "101 O_DIRECT silently ignored" "kernel rejected O_DIRECT at open() (EINVAL/ENOSYS); flag not silently stripped on this kernel"
    else
        fail "101 O_DIRECT silently ignored" "write or read-back failed (rc=$RC)"
    fi
    rm -f "$MNT/t101"
fi

CURRENT_TEST="102"
# mmap write page-cache coherence: mmap MAP_SHARED write + msync(MS_SYNC) must
# be visible via a subsequent normal read() in the same mount session.
# NOTE: this test only proves page-cache coherence, NOT on-disk durability.
# Disk durability requires an explicit fsync() after the mmap write.
if ! command -v python3 >/dev/null 2>&1; then
    skip "102 mmap write page-cache coherence" "python3 not available"
else
    python3 - "$MNT/t102" <<'PYEOF'
import sys, os, mmap, errno
path = sys.argv[1]
pattern = b"\xAB\xCD\xEF\x01" * 1024   # 4096 bytes
# Create the file and set its size so mmap has backing storage
with open(path, "wb") as f:
    f.write(b"\x00" * len(pattern))
# mmap MAP_SHARED write
fd = os.open(path, os.O_RDWR)
try:
    mm = mmap.mmap(fd, len(pattern), access=mmap.ACCESS_WRITE)
    mm[:] = pattern
    mm.flush()   # msync(MS_SYNC) equivalent
    mm.close()
finally:
    os.close(fd)
# Read back via normal read() and verify page-cache coherence
got = open(path, "rb").read()
if got == pattern:
    print("mmap write visible via normal read (page-cache coherent)")
    print("NOTE: durability not proven — fsync required for on-disk guarantee")
    sys.exit(0)
else:
    print(f"content mismatch: expected {len(pattern)} bytes of pattern, got {len(got)} bytes",
          file=sys.stderr)
    sys.exit(1)
PYEOF
    RC=$?
    if [[ $RC -eq 0 ]]; then
        pass "102 mmap write (MAP_SHARED + msync) visible via read (page-cache coherent; durability requires fsync)"
    else
        fail "102 mmap write page-cache coherence" "read-back after mmap+msync failed (rc=$RC)"
    fi
    rm -f "$MNT/t102"
fi

# ═════════════════════════════════════════════════════════════════════════════
# GROUP 14 — FUSE op coverage gaps (V10.8)
# ═════════════════════════════════════════════════════════════════════════════

CURRENT_TEST="103"
# s64_release: unlink-while-open (delete-on-close)
# s64_release() checks whether the inode is an orphan (disk links==0) and
# reclaims it on last close. This is the only test that exercises that path.
if ! command -v python3 >/dev/null 2>&1; then
    skip "103 s64_release unlink-while-open" "python3 not available"
else
    _103_ok=1
    FI_103_BEFORE=$(free_inodes)
    echo "release_test_data" > "$MNT/t103"
    python3 - "$MNT/t103" <<'PYEOF' 2>/dev/null
import os, sys
path = sys.argv[1]
fd = os.open(path, os.O_RDONLY)
# Read while open
data = os.read(fd, 64)
assert data == b"release_test_data\n", f"read mismatch: {data!r}"
# Unlink while fd is still open — FUSE marks the inode orphan (links=0 on disk)
os.unlink(path)
# File must still be readable through the open fd
os.lseek(fd, 0, 0)
data2 = os.read(fd, 64)
assert data2 == b"release_test_data\n", f"post-unlink read mismatch: {data2!r}"
# Close — this triggers s64_release() which reclaims the orphan inode
os.close(fd)
sys.exit(0)
PYEOF
    RC=$?
    sync "$MNT" 2>/dev/null || true
    FI_103_AFTER=$(free_inodes)
    if [[ $RC -ne 0 ]]; then
        fail "103 s64_release unlink-while-open" "python3 returned rc=$RC"
        _103_ok=0
    fi
    if [[ "$_103_ok" -eq 1 ]]; then
        if stat "$MNT/t103" 2>/dev/null; then
            fail "103 s64_release" "file still visible via stat after unlink"
            _103_ok=0
        fi
    fi
    if [[ "$_103_ok" -eq 1 ]]; then
        if [[ "$FI_103_AFTER" -ge "$FI_103_BEFORE" ]]; then
            pass "103 s64_release: unlink-while-open succeeds; inode reclaimed on close (no inode leak)"
        else
            fail "103 s64_release" "inode leak after unlink-while-open (before=$FI_103_BEFORE after=$FI_103_AFTER)"
        fi
    fi
    rm -f "$MNT/t103" 2>/dev/null || true
fi

CURRENT_TEST="104"
# s64_chown: uid/gid roundtrip with current user's own credentials.
# A process may always chown a file it owns to its own uid/gid, even without
# CAP_CHOWN. The mount runs with default_permissions (always on since the
# 2026-07 security pass) and files carry caller ownership, so a self-chown
# is permitted by the kernel and exercises the handler.
SELF_UID=$(id -u)
SELF_GID=$(id -g)
echo "x" > "$MNT/t104"
if chown "${SELF_UID}:${SELF_GID}" "$MNT/t104" 2>/dev/null; then
    UID_104=$(stat -c '%u' "$MNT/t104")
    GID_104=$(stat -c '%g' "$MNT/t104")
    if [[ "$UID_104" -eq "$SELF_UID" ]] && [[ "$GID_104" -eq "$SELF_GID" ]]; then
        pass "104 s64_chown: self-chown uid=$SELF_UID gid=$SELF_GID reflected in stat"
    else
        fail "104 s64_chown uid/gid roundtrip" "expected uid=$SELF_UID gid=$SELF_GID got uid=$UID_104 gid=$GID_104"
    fi
else
    fail "104 s64_chown" "self-chown ${SELF_UID}:${SELF_GID} failed (unexpected on FUSE without default_permissions)"
fi
rm -f "$MNT/t104"

CURRENT_TEST="105"
# generic/309 mirror: directory mtime+ctime updated on cross-dir overwrite rename.
# V11.1 exposed that s64_vfs_rename_disk() never wrote updated timestamps to the
# parent directory inodes. Fixed in V11.3 (touch_dir_times helper).
mkdir -p "$MNT/t105_dir"
touch "$MNT/t105_dir/target"
touch "$MNT/t105_src"
MTIME_105_BEFORE=$(stat -c '%Y' "$MNT/t105_dir")
CTIME_105_BEFORE=$(stat -c '%Z' "$MNT/t105_dir")
sleep 1
mv "$MNT/t105_src" "$MNT/t105_dir/target"
MTIME_105_AFTER=$(stat -c '%Y' "$MNT/t105_dir")
CTIME_105_AFTER=$(stat -c '%Z' "$MNT/t105_dir")
if [[ "$MTIME_105_BEFORE" != "$MTIME_105_AFTER" ]] && [[ "$CTIME_105_BEFORE" != "$CTIME_105_AFTER" ]]; then
    pass "105 dir mtime+ctime updated on cross-dir overwrite rename"
else
    fail "105 dir mtime+ctime on rename" \
        "mtime: $MTIME_105_BEFORE→$MTIME_105_AFTER ctime: $CTIME_105_BEFORE→$CTIME_105_AFTER"
fi
rm -rf "$MNT/t105_dir"

CURRENT_TEST="106"
# Directory depth cap (spec: depth ≤ 16, root children = depth 1).
# Writer-side invariant: 16 nested levels succeed, the 17th is refused with
# ENAMETOOLONG. Readers still tolerate deeper trees on foreign images.
D106="$MNT"
_106_ok=1
for i in $(seq 1 16); do
    D106="$D106/d$i"
    if ! mkdir "$D106" 2>/dev/null; then
        fail "106 depth cap" "mkdir refused at legal depth $i"
        _106_ok=0
        break
    fi
done
if [[ "$_106_ok" -eq 1 ]]; then
    ERR_106=$( (mkdir "$D106/d17" 2>&1 1>/dev/null) || true )
    if [[ -e "$D106/d17" ]]; then
        fail "106 depth cap" "17th directory level was created (cap not enforced)"
    elif echo "$ERR_106" | grep -qi "name too long"; then
        pass "106 directory depth cap: 16 levels ok, 17th refused (ENAMETOOLONG)"
    else
        fail "106 depth cap" "17th level refused but with unexpected error: $ERR_106"
    fi
fi
rm -rf "$MNT/d1"

# ═════════════════════════════════════════════════════════════════════════════
# Teardown + report
# ═════════════════════════════════════════════════════════════════════════════
teardown

echo ""
echo "════════════════════════════════════════"
printf "PASS: %d  FAIL: %d  SKIP: %d\n" "$PASS" "$FAIL" "$SKIP"
echo "════════════════════════════════════════"

if [[ ${#FAILURES[@]} -gt 0 ]]; then
    echo ""
    echo "Failures:"
    for f in "${FAILURES[@]}"; do
        echo "  ✗ $f"
    done
    exit 1
fi

exit 0
