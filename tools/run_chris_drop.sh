#!/usr/bin/env bash
# run_chris_drop.sh — V9.1.3 Chris camera-drop simulation
#
# Simulates power-cut (SIGKILL on FUSE process) at each crash window:
#   W3 — bitmap before inode on alloc/free (kill during active write)
#   W4 — shadow structures before commit block (kill during/after fsync)
#   W5 — dirlog head zeroed before block free (kill during rmdir/delete)
#   W6 — dirlog block written before used count updated (kill during dir create)
#
# Coarse-first approach: kill windows are time-based, not syscall-intercept.
# Prove harness correctness before tightening timing.
#
# Recovery pass criteria:
#   fsck exit 0 — clean
#   fsck exit 1 — ORPHAN_INODE (tolerable, deferred-reclaim archaeology)
#   fsck exit ≥ 2 — CORRUPTION, hard FAIL
#
# Usage:
#   ./tools/run_chris_drop.sh [--seeds N] [--windows W3,W4,W5,W6]
#
# Env overrides:
#   SLIM64_BUILD_DIR   — path to binaries (default: /tmp/slim64fs-phase9)
#   SLIM64_DROP_IMG    — image path (default: /tmp/slim64fs-drop.img)
#   SLIM64_DROP_MNT    — mount point (default: /tmp/slim64fs-drop-mnt)
#
# Produces:
#   logs/v9/chris_drop_summary.txt       — evidence artifact (appended each run)
#   logs/v9/chris_drop_TIMESTAMP/        — per-run logs (one subdir per window+seed)

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${SLIM64_BUILD_DIR:-/tmp/slim64fs-phase9}"
IMG="${SLIM64_DROP_IMG:-/tmp/slim64fs-drop.img}"
MNT="${SLIM64_DROP_MNT:-/tmp/slim64fs-drop-mnt}"
LOG_DIR="${SLIM64_LOG_DIR:-$ROOT/logs/v9}"
SUMMARY="$LOG_DIR/chris_drop_summary.txt"

N_SEEDS=3
WINDOWS="W3 W4 W5 W6"
DROP_SIZE="${SLIM64_DROP_SIZE:-256M}"

for arg in "$@"; do
    case "$arg" in
        --seeds) shift; N_SEEDS="$1"; shift ;;
        --windows) shift; WINDOWS="${1//,/ }"; shift ;;
        --size) shift; DROP_SIZE="$1"; shift ;;
    esac
done

IS_DROP_BLOCK_DEV=0
[[ -b "$IMG" ]] && IS_DROP_BLOCK_DEV=1
DROP_MOUNT_POLL_MAX=100
[[ "$IS_DROP_BLOCK_DEV" -eq 1 ]] && DROP_MOUNT_POLL_MAX=2400

TIMESTAMP="$(date +%Y%m%d-%H%M%S)"
RUN_LOG_DIR="$LOG_DIR/chris_drop_${TIMESTAMP}"
mkdir -p "$RUN_LOG_DIR" "$LOG_DIR"

GIT_COMMIT="$(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo unknown)"
KERNEL="$(uname -r)"
wall_start="$(date +%s)"

log()  { echo "[$(date +%H:%M:%S)] $*" | tee -a "$RUN_LOG_DIR/run.log"; }
logf() { echo "[$(date +%H:%M:%S)] $*" | tee -a "$RUN_LOG_DIR/run.log" >> "$1"; }

overall_verdict="PASS"

# ── Build ──────────────────────────────────────────────────────────────────────
log "=== Chris Drop Simulation: windows=$WINDOWS seeds=$N_SEEDS ==="
log "Step 0: build"
if ! "$ROOT/tools/build_phase9.sh" > "$RUN_LOG_DIR/build.log" 2>&1; then
    log "FAIL: build failed"
    echo "build FAIL" >> "$SUMMARY"
    exit 2
fi
log "build OK"

# ── Helper: format fresh image ─────────────────────────────────────────────────
format_image() {
    fusermount3 -u "$MNT" >/dev/null 2>&1 || true
    mkdir -p "$MNT"
    if [[ "$IS_DROP_BLOCK_DEV" -eq 1 ]]; then
        "$BUILD_DIR/mkfs.slim64fs" --force "$IMG" >/dev/null 2>&1
    else
        "$BUILD_DIR/mkfs.slim64fs" --size "$DROP_SIZE" --force "$IMG" >/dev/null 2>&1
    fi
}

# ── Helper: mount image, echo FUSE pid ────────────────────────────────────────
mount_image() {
    local fuse_log="$1"
    "$BUILD_DIR/slim64fs-fuse" "$IMG" "$MNT" -f -s > "$fuse_log" 2>&1 &
    local pid=$!
    echo "$pid" > "$RUN_LOG_DIR/fuse.pid"
    for _ in $(seq 1 "$DROP_MOUNT_POLL_MAX"); do
        if mountpoint -q "$MNT" 2>/dev/null; then
            echo "$pid"
            return 0
        fi
        if ! kill -0 "$pid" 2>/dev/null; then
            return 1
        fi
        sleep 0.05
    done
    return 1
}

# ── Helper: kill FUSE, force-unmount ──────────────────────────────────────────
kill_fuse() {
    local pid="${1:-}"
    if [[ -n "$pid" ]] && kill -0 "$pid" 2>/dev/null; then
        kill -9 "$pid" 2>/dev/null || true
    fi
    fusermount3 -u "$MNT" >/dev/null 2>&1 || true
    sleep 0.3
}

# ── Helper: run fsck, return exit code ────────────────────────────────────────
run_fsck() {
    local fsck_log="$1"
    local rc=0
    "$BUILD_DIR/slim64fs-check" "$IMG" > "$fsck_log" 2>&1 || rc=$?
    echo "$rc"
}

# ── Helper: namespace coherence check (no dangling dirents) ───────────────────
check_namespace() {
    local fsck_log="$1"
    # DIRENT_TO_FREE_INODE in fsck output = dangling dirent = hard fail
    if grep -q "DIRENT_TO_FREE_INODE\|BAD_DIRLOG_BLOCK_RANGE" "$fsck_log" 2>/dev/null; then
        echo "CORRUPT"
    else
        echo "OK"
    fi
}

# ── Workload functions per crash window ───────────────────────────────────────

# W3: alloc/free path — kill during file write (bitmap before inode)
workload_W3() {
    local mnt="$1" seed="$2"
    # Write multiple files to trigger block alloc chain, no fsync
    for i in $(seq 1 20); do
        dd if=/dev/urandom of="$mnt/w3_file_${seed}_${i}" bs=128K count=4 >/dev/null 2>&1 || break
    done
}

# W4: checkpoint path — kill during/after fsync (shadow before commit)
workload_W4() {
    local mnt="$1" seed="$2"
    # Write then fsync in a tight loop to land SIGKILL in checkpoint window
    dd if=/dev/urandom of="$mnt/w4_file_${seed}" bs=128K count=16 >/dev/null 2>&1 || true
    sync "$mnt/w4_file_${seed}" >/dev/null 2>&1 || true
    # Do a second cycle to increase probability of landing in checkpoint
    dd if=/dev/urandom of="$mnt/w4_file2_${seed}" bs=128K count=16 >/dev/null 2>&1 || true
    sync "$mnt/w4_file2_${seed}" >/dev/null 2>&1 || true
}

# W5: dirlog free path — kill during rmdir (dirlog head zeroed before block free)
workload_W5() {
    local mnt="$1" seed="$2"
    # Create a directory with entries, then delete everything to trigger dirlog free
    mkdir -p "$mnt/w5_dir_${seed}"
    for i in $(seq 1 5); do
        dd if=/dev/urandom of="$mnt/w5_dir_${seed}/f${i}" bs=4K count=1 >/dev/null 2>&1 || break
    done
    sync >/dev/null 2>&1 || true
    # Now delete — this exercises the dirlog chain free (W5 ordering)
    rm -rf "$mnt/w5_dir_${seed}" >/dev/null 2>&1 || true
}

# W6: dirlog append path — kill during dir entry creation (block written before used count)
workload_W6() {
    local mnt="$1" seed="$2"
    # Rapidly create many directory entries to stress dirlog append path
    mkdir -p "$mnt/w6_dir_${seed}"
    for i in $(seq 1 50); do
        touch "$mnt/w6_dir_${seed}/e${i}" >/dev/null 2>&1 || break
    done
}

# ── Kill delay per window (coarse targeting) ──────────────────────────────────
kill_delay_W3=0.05   # early: kill during write, before any fsync
kill_delay_W4=0.15   # mid: kill after first fsync starts checkpoint
kill_delay_W5=0.12   # after sync, during delete phase
kill_delay_W6=0.08   # during rapid dir entry creation

# ── Main loop ─────────────────────────────────────────────────────────────────
{
    echo "--- Chris Drop Run ---"
    echo "timestamp:   $TIMESTAMP"
    echo "git_commit:  $GIT_COMMIT"
    echo "kernel:      $KERNEL"
    echo "windows:     $WINDOWS"
    echo "seeds:       $N_SEEDS"
    echo "log_dir:     ${RUN_LOG_DIR#$ROOT/}"
    echo ""
} | tee -a "$SUMMARY"

printf "%-8s %-6s %-12s %-12s %-10s %-8s\n" \
    "WINDOW" "SEED" "FSCK_EXIT" "NAMESPACE" "VERDICT" "NOTES" | tee -a "$SUMMARY"

for WINDOW in $WINDOWS; do
    kill_delay_var="kill_delay_${WINDOW}"
    kill_delay="${!kill_delay_var}"
    workload_fn="workload_${WINDOW}"

    for seed in $(seq 1 "$N_SEEDS"); do
        trial_log="$RUN_LOG_DIR/${WINDOW}_seed${seed}.log"
        fuse_log="$RUN_LOG_DIR/${WINDOW}_seed${seed}_fuse.log"
        fsck_log="$RUN_LOG_DIR/${WINDOW}_seed${seed}_fsck.log"

        log "--- $WINDOW seed=$seed kill_delay=${kill_delay}s ---"

        # Format fresh image for each trial
        if ! format_image 2>>"$trial_log"; then
            log "mkfs failed for $WINDOW seed=$seed"
            printf "%-8s %-6s %-12s %-12s %-10s %-8s\n" \
                "$WINDOW" "$seed" "N/A" "N/A" "FAIL" "mkfs" | tee -a "$SUMMARY"
            overall_verdict="FAIL"
            continue
        fi

        # Mount
        fuse_pid=$(mount_image "$fuse_log" 2>>"$trial_log") || {
            log "mount failed for $WINDOW seed=$seed"
            printf "%-8s %-6s %-12s %-12s %-10s %-8s\n" \
                "$WINDOW" "$seed" "N/A" "N/A" "FAIL" "mount" | tee -a "$SUMMARY"
            overall_verdict="FAIL"
            continue
        }

        # Run workload in background, kill after delay
        "$workload_fn" "$MNT" "$seed" >>"$trial_log" 2>&1 &
        workload_pid=$!
        sleep "$kill_delay"
        kill_fuse "$fuse_pid"
        # Reap workload (it will error after FUSE dies — that's expected)
        wait "$workload_pid" 2>/dev/null || true

        # Run fsck
        fsck_rc=$(run_fsck "$fsck_log")
        ns_status=$(check_namespace "$fsck_log")
        cat "$fsck_log" >> "$trial_log"

        # Classify verdict
        if [[ "$fsck_rc" -ge 2 ]] || [[ "$ns_status" == "CORRUPT" ]]; then
            trial_verdict="FAIL"
            notes="fsck=$fsck_rc ns=$ns_status"
            overall_verdict="FAIL"
        elif [[ "$fsck_rc" -eq 1 ]]; then
            trial_verdict="PASS"
            notes="ORPHAN(tolerated)"
        else
            trial_verdict="PASS"
            notes="clean"
        fi

        log "$WINDOW seed=$seed fsck=$fsck_rc ns=$ns_status verdict=$trial_verdict"
        printf "%-8s %-6s %-12s %-12s %-10s %-8s\n" \
            "$WINDOW" "$seed" "$fsck_rc" "$ns_status" "$trial_verdict" "$notes" | tee -a "$SUMMARY"
    done
done

wall_end="$(date +%s)"
wall_secs=$(( wall_end - wall_start ))

{
    echo ""
    echo "overall_verdict: $overall_verdict"
    echo "wall_clock_s:    $wall_secs"
    echo ""
} | tee -a "$SUMMARY"

log "=== Chris Drop verdict=$overall_verdict wall=${wall_secs}s ==="

# Cleanup
fusermount3 -u "$MNT" >/dev/null 2>&1 || true

if [[ "$overall_verdict" == "FAIL" ]]; then exit 2; fi
exit 0
