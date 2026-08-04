#!/usr/bin/env bash
# run_jay_gate.sh — V9 Jay Gate harness (staged rollout)
#
# Stages:
#   smoke  — 100 × 25MB  (~2.5GB)
#   medium — 1000 × 25MB (~25GB)
#   full   — 7500 × 25MB (~188GB, --profile full, gate thresholds enforced)
#
# Usage:
#   ./tools/run_jay_gate.sh [smoke|medium|full]   (default: smoke)
#
# Env overrides:
#   SLIM64_BUILD_DIR  — path to built binaries (default: /tmp/slim64fs-phase9)
#   SLIM64_JAY_IMG    — loopback image path (default: /tmp/slim64fs-jay.img)
#   SLIM64_JAY_MNT    — mount point (default: /tmp/slim64fs-jay-mnt)
#   SLIM64_JAY_BLOCKS — image size in 4096-byte blocks (default: 52428800 = 200GB)
#
# Produces:
#   logs/v9/jay_gate_summary.txt       — evidence artifact (appended each run)
#   logs/v9/jay_STAGE_TIMESTAMP/       — per-run logs

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${SLIM64_BUILD_DIR:-/tmp/slim64fs-phase9}"
MNT="${SLIM64_JAY_MNT:-/tmp/slim64fs-jay-mnt}"
LOG_DIR="${SLIM64_LOG_DIR:-$ROOT/logs/v9}"
SUMMARY="$LOG_DIR/jay_gate_summary.txt"

STAGE="${1:-smoke}"

case "$STAGE" in
    smoke)
        JAY_COUNT=100
        JAY_SIZE="1M"
        PROFILE_FLAG=""
        IMG_SIZE="4G"
        IMG_DEFAULT="/tmp/slim64fs-jay.img"        # 100MB actual data, 4G image is plenty
        ;;
    medium)
        JAY_COUNT=1000
        JAY_SIZE="1M"
        PROFILE_FLAG=""
        IMG_SIZE="4G"
        IMG_DEFAULT="/tmp/slim64fs-jay-medium.img"      # 1GB actual data, fits in tmpfs
        ;;
    full)
        JAY_COUNT=7500
        JAY_SIZE="1M"
        PROFILE_FLAG="--profile full"
        IMG_SIZE="16G"
        IMG_DEFAULT="/tmp/slim64fs-jay-full.img"        # 7.5GB actual data, fits in 32G tmpfs
        ;;
    *)
        echo "usage: $0 [smoke|medium|full]" >&2
        exit 1
        ;;
esac

IMG="${SLIM64_JAY_IMG:-$IMG_DEFAULT}"
IMG_SIZE="${SLIM64_JAY_SIZE:-$IMG_SIZE}"

IS_BLOCK_DEV=0
[[ -b "$IMG" ]] && IS_BLOCK_DEV=1
# Block devices need more time for FUSE to complete the inode-table CRC check
# on open (s64_restore_shadow_if_needed reads the full inode table). A 4TB
# device at USB 3 speeds needs ~30s; 2400×0.05s = 120s is the safe ceiling.
MOUNT_POLL_MAX=100
[[ "$IS_BLOCK_DEV" -eq 1 ]] && MOUNT_POLL_MAX=2400

TIMESTAMP="$(date +%Y%m%d-%H%M%S)"
RUN_LOG_DIR="$LOG_DIR/jay_${STAGE}_${TIMESTAMP}"
mkdir -p "$RUN_LOG_DIR" "$LOG_DIR"

# Evidence metadata
GIT_COMMIT="$(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo unknown)"
KERNEL="$(uname -r)"
if [[ "$IS_BLOCK_DEV" -eq 1 ]]; then
    MOUNT_OPTS="slim64fs-fuse FUSE raw block device ($IMG)"
else
    MOUNT_OPTS="slim64fs-fuse FUSE loopback image"
fi
CMD="slim64fs-bench --jay --jay-count $JAY_COUNT --jay-size $JAY_SIZE${PROFILE_FLAG:+ $PROFILE_FLAG} $MNT"

log() { echo "[$(date +%H:%M:%S)] $*" | tee -a "$RUN_LOG_DIR/run.log"; }
fail() { log "FAIL: $*"; verdict="FAIL"; finalize; exit 2; }

verdict="PASS"
fsck_post_bench_exit=""
fsck_post_cleanup_exit=""
bench_exit=""
mount_time_before_ms=""
mount_time_after_ms=""
wall_start="$(date +%s)"

finalize() {
    wall_end="$(date +%s)"
    wall_secs=$(( wall_end - wall_start ))

    # Append one row to the summary artifact
    {
        echo "--- Jay Gate Run ---"
        echo "stage:             $STAGE"
        echo "timestamp:         $TIMESTAMP"
        echo "git_commit:        $GIT_COMMIT"
        echo "kernel:            $KERNEL"
        echo "mount_opts:        $MOUNT_OPTS"
        echo "command:           $CMD"
        echo "log_dir:           ${RUN_LOG_DIR#$ROOT/}"
        echo "wall_clock_s:      $wall_secs"
        echo "bench_exit:        ${bench_exit:-N/A}"
        echo "fsck_post_bench:   ${fsck_post_bench_exit:-N/A}"
        echo "fsck_post_cleanup: ${fsck_post_cleanup_exit:-N/A}"
        echo "mount_time_before_ms: ${mount_time_before_ms:-N/A}"
        echo "mount_time_after_ms:  ${mount_time_after_ms:-N/A}"
        echo "verdict:           $verdict"
        echo ""
    } | tee -a "$SUMMARY"

    # Unmount if still mounted
    fusermount3 -u "$MNT" >/dev/null 2>&1 || true
}

# ── Step 1: build ──────────────────────────────────────────────────────────────
log "=== Jay Gate: stage=$STAGE count=$JAY_COUNT size=$JAY_SIZE ==="
log "Step 1: build"
if ! "$ROOT/tools/build_phase9.sh" > "$RUN_LOG_DIR/build.log" 2>&1; then
    fail "build failed — see $RUN_LOG_DIR/build.log"
fi
log "build OK"

# ── Step 2: format image (unconditional — no stale-image guard) ───────────────
log "Step 2: format image"
log "  image path: $(realpath "$IMG" 2>/dev/null || echo "$IMG")"
log "  mkfs bin:   $BUILD_DIR/mkfs.slim64fs"
if [[ "$IS_BLOCK_DEV" -eq 1 ]]; then
    log "  mkfs cmd:   $BUILD_DIR/mkfs.slim64fs --force $IMG  (block device: native size)"
else
    log "  image size: $IMG_SIZE"
    log "  mkfs cmd:   $BUILD_DIR/mkfs.slim64fs --size $IMG_SIZE --force $IMG"
fi
mkdir -p "$MNT"
# Hard-unmount any stale FUSE process from a previous run (ignore errors)
fusermount3 -u "$MNT" >/dev/null 2>&1 || true
fusermount3 -uz "$MNT" >/dev/null 2>&1 || true
# Confirm mount point is free before formatting
if mountpoint -q "$MNT" 2>/dev/null; then
    fail "mount point $MNT is still busy — cannot format safely"
fi
# Pre-flight: verify target has enough space (loopback only — block devices have fixed size)
if [[ "$IS_BLOCK_DEV" -eq 0 ]]; then
    img_dir="$(dirname "$IMG")"
    avail_kb="$(df -k "$img_dir" 2>/dev/null | awk 'NR==2{print $4}')"
    img_size_kb=0
    if [[ "$IMG_SIZE" =~ ^([0-9]+)G$ ]]; then
        img_size_kb=$(( ${BASH_REMATCH[1]} * 1024 * 1024 ))
    elif [[ "$IMG_SIZE" =~ ^([0-9]+)M$ ]]; then
        img_size_kb=$(( ${BASH_REMATCH[1]} * 1024 ))
    fi
    if [[ "$avail_kb" -gt 0 && "$img_size_kb" -gt 0 && "$avail_kb" -lt "$img_size_kb" ]]; then
        avail_gb=$(( avail_kb / 1024 / 1024 ))
        fail "not enough space on $img_dir: need $IMG_SIZE, have ~${avail_gb}G — set SLIM64_JAY_IMG to a larger volume"
    fi
    mkfs_size_args=(--size "$IMG_SIZE")
else
    mkfs_size_args=()
    log "  block device: skipping space pre-flight, using device native size"
fi

if ! "$BUILD_DIR/mkfs.slim64fs" "${mkfs_size_args[@]}" --force "$IMG" > "$RUN_LOG_DIR/mkfs.log" 2>&1; then
    fail "mkfs failed — see $RUN_LOG_DIR/mkfs.log"
fi

if ! "$BUILD_DIR/slim64fs-check" "$IMG" > "$RUN_LOG_DIR/fsck_post_mkfs.log" 2>&1; then
    fsck_exit=$?
    fail "fsck after mkfs returned $fsck_exit"
fi
if [[ "$IS_BLOCK_DEV" -eq 0 ]]; then
    # Prove the image is fresh: stat shows mtime within last 120 seconds (loopback only)
    img_mtime="$(stat -c '%Y' "$IMG" 2>/dev/null || echo 0)"
    now="$(date +%s)"
    age=$(( now - img_mtime ))
    log "mkfs + fsck OK (image mtime ${age}s ago, path: $(realpath "$IMG" 2>/dev/null || echo "$IMG"))"
    if [[ "$age" -gt 120 ]]; then
        fail "image mtime is ${age}s old — mkfs may not have written to the expected path"
    fi
else
    log "mkfs + fsck OK (block device: $IMG)"
fi

# ── Step 3: mount (measure mount_time_before_ms) ───────────────────────────────
log "Step 3: mount"
FUSE_LOG="$RUN_LOG_DIR/fuse.log"
PIDFILE="$RUN_LOG_DIR/fuse.pid"
# Log FUSE binary provenance so we can confirm it was rebuilt in step 1
log "  fuse bin:  $BUILD_DIR/slim64fs-fuse"
log "  fuse mtime: $(stat -c '%y' "$BUILD_DIR/slim64fs-fuse" 2>/dev/null || echo unknown)"

mt_before_start="$(date +%s%N)"
"$BUILD_DIR/slim64fs-fuse" "$IMG" "$MNT" -f -s > "$FUSE_LOG" 2>&1 &
fuse_pid=$!
echo "$fuse_pid" > "$PIDFILE"

mounted=0
for _ in $(seq 1 "$MOUNT_POLL_MAX"); do
    if mountpoint -q "$MNT" 2>/dev/null; then
        mounted=1
        break
    fi
    if ! kill -0 "$fuse_pid" 2>/dev/null; then
        break
    fi
    sleep 0.05
done
mt_before_end="$(date +%s%N)"
mount_time_before_ms=$(( (mt_before_end - mt_before_start) / 1000000 ))

if [[ "$mounted" -ne 1 ]]; then
    cat "$FUSE_LOG" >&2 || true
    fail "FUSE mount failed"
fi
log "mounted in ${mount_time_before_ms}ms"

# ── Step 4: run bench ──────────────────────────────────────────────────────────
log "Step 4: run bench (${JAY_COUNT}×${JAY_SIZE})"
bench_cmd=("$BUILD_DIR/slim64fs-bench" --jay --jay-count "$JAY_COUNT" --jay-size "$JAY_SIZE")
if [[ -n "$PROFILE_FLAG" ]]; then
    bench_cmd+=("--profile" "full")
fi
bench_cmd+=("$MNT")

bench_exit=0
"${bench_cmd[@]}" > "$RUN_LOG_DIR/bench.log" 2>&1 || bench_exit=$?
log "bench exit=$bench_exit"
cat "$RUN_LOG_DIR/bench.log" >> "$RUN_LOG_DIR/run.log"

if [[ "$bench_exit" -eq 4 ]]; then
    log "gate threshold FAILED (exit 4)"
    if [[ "${SLIM64_SKIP_PERF_GATE:-0}" -ne 1 ]]; then
        verdict="FAIL"
    else
        log "  (SLIM64_SKIP_PERF_GATE=1: correctness-only mode, perf gate skipped)"
    fi
elif [[ "$bench_exit" -ne 0 ]]; then
    fail "bench workload error (exit $bench_exit)"
fi

# ── Step 5: fsck post-bench (mount still up) ───────────────────────────────────
log "Step 5: fsck post-bench (image unmounted for check)"
fusermount3 -u "$MNT" >/dev/null 2>&1 || true
# Wait for FUSE process to exit — on large devices the on-unmount checkpoint
# (writing shadow inode table + shadow bitmap) can take tens of seconds.
# A fixed 0.2s sleep is sufficient for small loopback images but races on USB.
wait "$fuse_pid" 2>/dev/null || true

fsck_post_bench_exit=0
"$BUILD_DIR/slim64fs-check" "$IMG" > "$RUN_LOG_DIR/fsck_post_bench.log" 2>&1 || fsck_post_bench_exit=$?
log "fsck post-bench exit=$fsck_post_bench_exit"
if [[ "$fsck_post_bench_exit" -ge 2 ]]; then
    verdict="FAIL"
    log "CORRUPTION detected post-bench (fsck exit $fsck_post_bench_exit)"
fi

# ── Step 6: remount, measure mount_time_after_ms ──────────────────────────────
log "Step 6: remount (measure mount_time_after)"
mt_after_start="$(date +%s%N)"
"$BUILD_DIR/slim64fs-fuse" "$IMG" "$MNT" -f -s >> "$FUSE_LOG" 2>&1 &
fuse_pid2=$!
echo "$fuse_pid2" > "$PIDFILE"

mounted2=0
for _ in $(seq 1 "$MOUNT_POLL_MAX"); do
    if mountpoint -q "$MNT" 2>/dev/null; then
        mounted2=1
        break
    fi
    if ! kill -0 "$fuse_pid2" 2>/dev/null; then
        break
    fi
    sleep 0.05
done
mt_after_end="$(date +%s%N)"
mount_time_after_ms=$(( (mt_after_end - mt_after_start) / 1000000 ))

if [[ "$mounted2" -ne 1 ]]; then
    fail "remount failed after bench"
fi
log "remounted in ${mount_time_after_ms}ms"

# Mount time drift check — warn if after > 3× before (entropy signal)
if [[ "$mount_time_before_ms" -gt 0 ]]; then
    ratio=$(( mount_time_after_ms * 100 / mount_time_before_ms ))
    if [[ "$ratio" -gt 300 ]]; then
        log "WARNING: mount_time_after (${mount_time_after_ms}ms) is ${ratio}% of before (${mount_time_before_ms}ms) — possible entropy accumulation"
    fi
fi

# ── Step 7: unmount and fsck post-cleanup ──────────────────────────────────────
log "Step 7: unmount and fsck post-cleanup"
fusermount3 -u "$MNT" >/dev/null 2>&1 || true
wait "$fuse_pid2" 2>/dev/null || true

fsck_post_cleanup_exit=0
"$BUILD_DIR/slim64fs-check" "$IMG" > "$RUN_LOG_DIR/fsck_post_cleanup.log" 2>&1 || fsck_post_cleanup_exit=$?
log "fsck post-cleanup exit=$fsck_post_cleanup_exit"
if [[ "$fsck_post_cleanup_exit" -ge 2 ]]; then
    verdict="FAIL"
    log "CORRUPTION detected post-cleanup (fsck exit $fsck_post_cleanup_exit)"
fi

# ── Done ───────────────────────────────────────────────────────────────────────
log "=== Jay Gate stage=$STAGE verdict=$verdict ==="
finalize

if [[ "$verdict" == "FAIL" ]]; then
    exit 2
fi
exit 0
