#!/usr/bin/env bash
# tools/real_phase9_smoke.sh (hardened)

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$("$ROOT/tools/build_phase9.sh")"

export TEST_DEV="${TEST_DEV:-/tmp/slim64fs-phase9-real.img}"
export TEST_DIR="${TEST_DIR:-/tmp/slim64fs-phase9-real-mnt}"
STRESS_RUNS="${STRESS_RUNS:-100}"
CRASH_RUNS="${CRASH_RUNS:-20}"

FUSE_BIN="$BUILD_DIR/slim64fs-fuse"
MKFS_BIN="$BUILD_DIR/mkfs.slim64fs"
CHECK_BIN="$BUILD_DIR/slim64fs-check"
PHASE7_BIN="$BUILD_DIR/s64_phase7_test"

PASS=0
FAIL=0

log()  { printf '[phase9] %s\n' "$*"; }
pass() { printf '[PASS] %s\n' "$*"; PASS=$((PASS + 1)); }
fail() { printf '[FAIL] %s\n' "$*"; FAIL=$((FAIL + 1)); }

FUSE_PID=0

# ─────────────────────────────────────────────
# Mount helpers (HARDENED)
# ─────────────────────────────────────────────

mount_fs() {
    mkdir -p "$TEST_DIR"
    "$FUSE_BIN" "$TEST_DEV" "$TEST_DIR" -f &
    FUSE_PID=$!
    sleep 0.3

    if ! mountpoint -q "$TEST_DIR"; then
        fail "mount_fs: not mounted (pid=$FUSE_PID)"
        return 1
    fi

    # HARD CHECK: must be usable
    if ! ls "$TEST_DIR" >/dev/null 2>&1; then
        fail "mount_fs: mounted but not usable"
        return 1
    fi

    # QUICK INVARIANT
    if ! stat "$TEST_DIR" >/dev/null 2>&1; then
        fail "mount_fs: stat failed"
        return 1
    fi
}

clean_unmount() {
    fusermount3 -u "$TEST_DIR" >/dev/null 2>&1 || true
    wait "$FUSE_PID" 2>/dev/null || true
    FUSE_PID=0
}

dirty_unmount() {
    if [[ "${FUSE_PID:-0}" -gt 0 ]]; then
        kill -9 "$FUSE_PID" 2>/dev/null || true
        wait "$FUSE_PID" 2>/dev/null || true
        FUSE_PID=0
    fi
    fusermount3 -u "$TEST_DIR" >/dev/null 2>&1 || true
}

format_image() {
    # 4 MiB == 1024 * 4096-byte blocks (the geometry this gate has always used).
    # --force allows re-formatting the reused TEST_DEV across gates; mkfs's
    # s64_fs_format O_TRUNC+ftruncate handles create-or-resize for regular files.
    echo "[DEBUG] MKFS_BIN=$MKFS_BIN"
    echo "[DEBUG] TEST_DEV=$TEST_DEV"
    echo "[DEBUG] calling: $MKFS_BIN --size 4M --force $TEST_DEV"
    "$MKFS_BIN" --size 4M --force "$TEST_DEV"
}

run_checker() {
    local label="$1"
    if "$CHECK_BIN" "$TEST_DEV" >/dev/null 2>&1; then
        pass "$label: checker clean"
    else
        fail "$label: checker FAILED"
    fi
}

cleanup() {
    dirty_unmount 2>/dev/null || true
}
trap cleanup EXIT

# ─────────────────────────────────────────────
# Gate 1 — Baseline
# ─────────────────────────────────────────────

log "=== Gate 1: Baseline ==="

if ! "$PHASE7_BIN" >/dev/null 2>&1; then
    fail "phase7_test"
    exit 1
fi
pass "phase7_test"

format_image
mount_fs

touch "$TEST_DIR/a"
echo hello > "$TEST_DIR/a"
mkdir "$TEST_DIR/d"
mv "$TEST_DIR/a" "$TEST_DIR/d/"
rm "$TEST_DIR/d/a"
rmdir "$TEST_DIR/d"
printf persist > "$TEST_DIR/persist"
chmod 600 "$TEST_DIR/persist"

clean_unmount
run_checker "baseline"
pass "Gate 1 complete"

# ─────────────────────────────────────────────
# Gate 2 — Stress
# ─────────────────────────────────────────────

log "=== Gate 2: Stress ($STRESS_RUNS runs) ==="

format_image
mount_fs

for run in $(seq 1 "$STRESS_RUNS"); do
    mkdir -p "$TEST_DIR/s_$run"
    printf "data%d" "$run" > "$TEST_DIR/s_$run/f"
    mv "$TEST_DIR/s_$run/f" "$TEST_DIR/s_$run/g"
    result="$(cat "$TEST_DIR/s_$run/g")"
    if [[ "$result" != "data$run" ]]; then
        fail "stress mismatch run $run"
        break
    fi
    rm "$TEST_DIR/s_$run/g"
    rmdir "$TEST_DIR/s_$run"
done

pass "stress runs complete"

clean_unmount
run_checker "stress"
pass "Gate 2 complete"

# ─────────────────────────────────────────────
# Gate 3 — Concurrency
# ─────────────────────────────────────────────

log "=== Gate 3: Concurrency ==="

format_image
mount_fs

for repeat in $(seq 1 50); do
    mkdir -p "$TEST_DIR/conc"
    seq 1 12 | xargs -P 4 -I{} sh -c \
        "printf 'data{}' > \"$TEST_DIR/conc/f{}\""
    seq 1 12 | xargs -P 4 -I{} sh -c \
        "mv \"$TEST_DIR/conc/f{}\" \"$TEST_DIR/conc/g{}\""

    for i in $(seq 1 12); do
        got="$(cat "$TEST_DIR/conc/g$i" 2>/dev/null || echo MISSING)"
        [[ "$got" == "data$i" ]] || fail "concurrency mismatch"
    done

    rm -rf "$TEST_DIR/conc"
done

pass "concurrency clean"

clean_unmount
run_checker "concurrency"
pass "Gate 3 complete"

# ─────────────────────────────────────────────
# Gate 4 — Persistence
# ─────────────────────────────────────────────

log "=== Gate 4: Persistence ==="

format_image
mount_fs

printf persist_data > "$TEST_DIR/pfile"
chmod 640 "$TEST_DIR/pfile"
mkdir "$TEST_DIR/pdir"
printf nested > "$TEST_DIR/pdir/n"
ln -s pfile "$TEST_DIR/plink"

sync
clean_unmount

mount_fs

[[ "$(cat "$TEST_DIR/pfile")" == "persist_data" ]] || fail "persist content"
[[ "$(stat -c %a "$TEST_DIR/pfile")" == "640" ]] || fail "persist mode"
[[ "$(cat "$TEST_DIR/pdir/n")" == "nested" ]] || fail "persist nested"
[[ "$(readlink "$TEST_DIR/plink")" == "pfile" ]] || fail "persist symlink"

pass "persistence OK"

clean_unmount
run_checker "persistence"
pass "Gate 4 complete"

# ─────────────────────────────────────────────
# Gate 5 — Crash / Corruption
# ─────────────────────────────────────────────

log "=== Gate 5: Crash + Corruption ==="

COMMIT_BLOCK_OFFSET=$((6 * 4096))

for crun in $(seq 1 "$CRASH_RUNS"); do
    format_image
    mount_fs

    printf "crash_%d" "$crun" > "$TEST_DIR/cf"
    mkdir "$TEST_DIR/cd"
    printf "nested_%d" "$crun" > "$TEST_DIR/cd/nf"
    sync

    dirty_unmount

    if (( crun % 2 == 0 )); then
        # commit wipe
        dd if=/dev/zero of="$TEST_DEV" \
            bs=1 count=4096 seek=$COMMIT_BLOCK_OFFSET \
            conv=notrunc status=none
    else
        # random corruption
        dd if=/dev/urandom of="$TEST_DEV" \
            bs=512 count=8 seek=$((RANDOM % 100)) \
            conv=notrunc status=none
    fi

    mount_fs || fail "remount failed"

    # HARD VERIFY: traversal + read
    find "$TEST_DIR" -type f -exec cat {} \; >/dev/null 2>&1 || \
        fail "post-crash read failure"

    clean_unmount

    run_checker "crash run $crun"
done

pass "crash recovery OK"
pass "Gate 5 complete"

# ─────────────────────────────────────────────
# Gate 6 — Idempotence
# ─────────────────────────────────────────────

log "=== Gate 6: Idempotence ==="

format_image
mount_fs
printf "idem" > "$TEST_DIR/x"
sync
clean_unmount

for irun in $(seq 1 20); do
    dd if=/dev/zero of="$TEST_DEV" \
        bs=1 count=4096 seek=$COMMIT_BLOCK_OFFSET \
        conv=notrunc status=none

    mount_fs || fail "idempotence remount"

    find "$TEST_DIR" >/dev/null || fail "idempotence traversal"

    sync
    clean_unmount

    run_checker "idempotence $irun"
done

pass "idempotence OK"
pass "Gate 6 complete"

# ─────────────────────────────────────────────
# Summary
# ─────────────────────────────────────────────

printf '\n========================================\n'
printf 'PASS: %d\n' "$PASS"
printf 'FAIL: %d\n' "$FAIL"
printf '========================================\n'

[[ $FAIL -eq 0 ]] && echo "phase9 real smoke ok" || exit 1
