#!/usr/bin/env bash
# run_xfstests_v11.sh — xfstests generic runner for slim64fs (V11)
#
# Runs each candidate test against a freshly-mounted slim64fs image.
# Produces per-test logs in logs/v11/raw/v11.1-results/ and a summary.
#
# Strategy: create a thin xfstests overlay at /tmp/s64xt/ where common/rc
# is wrapped to override init_rc. This avoids xfstests' device-type checks
# (which fail for FUSE image-backed filesystems) without modifying the
# installed xfstests package.
#
# Usage: ./tools/run_xfstests_v11.sh [--failfast]

set -uo pipefail

XFSTESTS=/var/lib/xfstests
OVERLAY=/tmp/s64xt
IMG=/tmp/slim64fs-xfstests-test.img
MNT=/tmp/slim64fs-xfstests-mnt
BUILD="${SLIM64_BUILD_DIR:-/tmp/slim64fs-phase9}"
XFSTESTS_IMG_SIZE="${XFSTESTS_IMG_SIZE:-4G}"
PROJ_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
RESULT_DIR="$PROJ_DIR/logs/v11/raw/v11.1-results"
FAILFAST=0
[[ "${1:-}" == "--failfast" ]] && FAILFAST=1

export PATH="$BUILD:$PATH"
mkdir -p "$RESULT_DIR"

# ── overlay setup ─────────────────────────────────────────────────────────────
# Create a symlink farm of the xfstests tree so we can shadow common/rc.
rm -rf "$OVERLAY"
mkdir -p "$OVERLAY/common"
# Symlink every common/ file except rc (we shadow that)
for f in "$XFSTESTS/common/"*; do
    name=$(basename "$f")
    [[ "$name" == "rc" ]] && continue
    ln -s "$f" "$OVERLAY/common/$name"
done
# Symlink top-level dirs/files
for item in tests src ltp tools randomize.awk; do
    [[ -e "$XFSTESTS/$item" ]] && ln -s "$XFSTESTS/$item" "$OVERLAY/$item"
done

# ── custom common/rc wrapper ──────────────────────────────────────────────────
# Source the real rc, then override init_rc to skip mount-type validation.
# xfstests init_rc uses df-based device detection which sees 'slim64fs-fuse'
# as the source (not our image path), so _fs_type always returns empty and
# init_rc tries to remount via system mount — which fails for FUSE daemons.
cat > "$OVERLAY/common/rc" << RCEOF
#!/usr/bin/env bash
# slim64fs wrapper for xfstests common/rc
# Sources the real rc, then overrides init_rc for FUSE image mounts.
. "$XFSTESTS/common/rc"

init_rc() {
    [[ -z "\$TEST_DEV" ]] && { echo "common/rc: TEST_DEV not set"; _exit 1; }
    [[ ! -d "\$TEST_DIR" ]] && { echo "common/rc: TEST_DIR not a directory"; _exit 1; }
    if ! mountpoint -q "\$TEST_DIR" 2>/dev/null; then
        echo "common/rc: \$TEST_DIR is not mounted (slim64fs runner should pre-mount)"
        _exit 1
    fi
    # xfs_io foreign flag setup (tests may use xfs_io -F for non-XFS)
    command -v xfs_io >/dev/null 2>&1 && \
        xfs_io -c stat "\$TEST_DIR" 2>&1 | grep -q "is not on an XFS filesystem" && \
        export XFS_IO_PROG="\${XFS_IO_PROG:-xfs_io} -F"
    true
}
RCEOF

# Write a minimal local.config for the overlay
cat > "$OVERLAY/local.config" << LCEOF
export FSTYP=fuse
export TEST_DEV="$IMG"
export TEST_DIR="$MNT"
export SCRATCH_DEV=/tmp/slim64fs-xfstests-scratch.img
export SCRATCH_MNT=/tmp/slim64fs-xfstests-scratch-mnt
export RESULT_DIR="$RESULT_DIR"
LCEOF

# ── env for tests ─────────────────────────────────────────────────────────────
# TEST_DEV=image path: -o fsname=$IMG makes FUSE expose the image path as mount
# source in findmnt/df. _check_if_dev_already_mounted uses findmnt -S $TEST_DEV
# which then correctly identifies our specific mount.
export FSTYP=fuse
export TEST_DEV="$IMG"
export TEST_DIR="$MNT"
export SCRATCH_DEV=/tmp/slim64fs-xfstests-scratch.img
export SCRATCH_MNT=/tmp/slim64fs-xfstests-scratch-mnt
export RESULT_DIR
export TMPDIR=/tmp

# ── mount helpers ─────────────────────────────────────────────────────────────
_FUSE_PID=0

cleanup_mountpoint() {
    local mnt="$1"
    # Invariant: unconditional lazy FUSE unmount + lazy kernel unmount,
    # then rmdir+mkdir to reset mountpoint inode state.
    fusermount3 -u -z "$mnt" >/dev/null 2>&1 || true
    fusermount -u -z "$mnt" >/dev/null 2>&1 || true
    umount -l "$mnt" >/dev/null 2>&1 || true
    rmdir "$mnt" >/dev/null 2>&1 || true
    mkdir -p "$mnt" >/dev/null 2>&1 || true

    # Hard validation: refuse to proceed on any broken/in-use mountpoint.
    if mountpoint -q "$mnt" 2>/dev/null; then
        echo "[FATAL] cleanup failed: $mnt is still a mountpoint after teardown" >&2
        return 1
    fi
    if ! stat "$mnt" >/dev/null 2>&1; then
        echo "[FATAL] cleanup failed: $mnt is not stat'able after recreate" >&2
        return 1
    fi
    return 0
}

do_mount() {
    cleanup_mountpoint "$MNT" || {
        echo "[FATAL] pre-mount cleanup failed for $MNT; aborting run" >&2
        return 2
    }
    rm -f "$IMG"
    "$BUILD/mkfs.slim64fs" --size "$XFSTESTS_IMG_SIZE" "$IMG" >/dev/null 2>&1 \
        || { echo "mkfs failed" >&2; return 1; }
    "$BUILD/slim64fs-fuse" "$IMG" "$MNT" -f -o "fsname=$IMG" &
    _FUSE_PID=$!
    sleep 0.3
    mountpoint -q "$MNT"
}

do_unmount() {
    # Kill all processes with files open on the mount (surviving child procs from test)
    fuser -k -KILL "$MNT" 2>/dev/null || true
    fusermount3 -u "$MNT" 2>/dev/null \
        || fusermount -u "$MNT" 2>/dev/null \
        || umount -l "$MNT" 2>/dev/null \
        || true
    kill -KILL "$_FUSE_PID" 2>/dev/null || true
    wait "$_FUSE_PID" 2>/dev/null || true
    cleanup_mountpoint "$MNT" || return 1
}

cleanup_mountpoint "$MNT" || {
    echo "[FATAL] initial mountpoint cleanup failed: aborting xfstests run" >&2
    exit 2
}

# ── test list ─────────────────────────────────────────────────────────────────
TESTS=(
  001 005 006 007 010 011 013 014 023 024 028 035 036 075 087 088 091 100
  123 125 126 131 133 184 192 193 207 208 209 210 212 221 241 245 249 257
  258 263 308 309 310 313 314 355 360 362 363 364 394 426 443 450 467 471
  477 521 522 532 591 632 637 639 650 676 680 694 701 736 756 763 777
)

PASS=0; FAIL=0; SKIP=0
FAILURES=(); SKIPS=()

echo "slim64fs xfstests V11.1 run"
echo "date: $(date)"
echo "kernel: $(uname -r)"
echo "tests: ${#TESTS[@]}"
echo "---"

# ── run each test with a fresh mount ─────────────────────────────────────────
cd "$OVERLAY"
for t in "${TESTS[@]}"; do
    rm -f "$RESULT_DIR/$t.notrun" "$RESULT_DIR/$t.log"

    if ! do_mount; then
        rc=$?
        if [[ $rc -eq 2 ]]; then
            ((FAIL++))
            FAILURES+=("$t (pre-mount cleanup-fatal)")
            break
        fi
        echo "[FAIL]   generic/$t (infra: mount failed before test start)"
        ((FAIL++))
        FAILURES+=("$t (mount-precheck)")
        [[ $FAILFAST -eq 1 ]] && break
        continue
    fi

    # setsid runs the test in its own process group so timeout --kill-after
    # kills all child processes (AIO threads, etc.) when the test times out.
    timeout --kill-after=5 300 bash -c "setsid bash tests/generic/$t" > "$RESULT_DIR/$t.log" 2>&1
    RC=$?

    if ! do_unmount; then
        echo "[FATAL] cleanup failed after generic/$t; aborting run to prevent invalid results" >&2
        ((FAIL++))
        FAILURES+=("$t (post-test cleanup-fatal)")
        break
    fi

    if [[ -f "$RESULT_DIR/$t.notrun" ]]; then
        REASON=$(cat "$RESULT_DIR/$t.notrun" | tr -d '\n' | cut -c1-80)
        printf "  [NOTRUN] generic/%-4s — %s\n" "$t" "$REASON"
        ((SKIP++))
        SKIPS+=("$t: $REASON")
    elif [[ $RC -ne 0 ]]; then
        printf "  [FAIL]   generic/%-4s (exit %d)\n" "$t" "$RC"
        ((FAIL++))
        FAILURES+=("$t")
        [[ $FAILFAST -eq 1 ]] && break
    else
        printf "  [PASS]   generic/%s\n" "$t"
        ((PASS++))
    fi
done

# ── summary ───────────────────────────────────────────────────────────────────
echo ""
echo "════════════════════════════════════════"
printf "PASS: %d  FAIL: %d  NOTRUN: %d\n" "$PASS" "$FAIL" "$SKIP"
echo "════════════════════════════════════════"
echo "results: $RESULT_DIR"

if [[ ${#FAILURES[@]} -gt 0 ]]; then
    echo ""
    echo "Failures:"
    for f in "${FAILURES[@]}"; do
        echo "  ✗ generic/$f — see $RESULT_DIR/$f.log"
    done
fi

if [[ ${#SKIPS[@]} -gt 0 ]]; then
    echo ""
    echo "Skipped (NOTRUN):"
    for s in "${SKIPS[@]}"; do
        echo "  - $s"
    done
fi

[[ $FAIL -gt 0 ]] && exit 1
exit 0
