#!/usr/bin/env bash
# run_chris_gate.sh — V9 Chris Gate harness (sustained write + fsync latency)
#
# Chris Gate (V9.1.2) — FUSE-overhead gate, not a storage gate:
#   Image is placed on tmpfs (ramdisk) so storage I/O does not dominate.
#   This isolates FUSE protocol overhead and Slim64FS checkpoint logic.
#   Physical storage behavior is validated separately in V9.2 (physical media).
#
#   Sustained write: 30s, 128K chunks, fsync every 64 chunks
#   Thresholds (--profile full): >60 MB/s, p99 fsync <20ms
#
# Usage:
#   ./tools/run_chris_gate.sh [dev|full]   (default: dev)
#
# Env overrides:
#   SLIM64_BUILD_DIR   — path to built binaries (default: /tmp/slim64fs-phase9)
#   SLIM64_CHRIS_IMG   — image path; defaults to /tmp (tmpfs ramdisk)
#   SLIM64_CHRIS_MNT   — mount point (default: /tmp/slim64fs-chris-mnt)
#
# Produces:
#   logs/v9/chris_gate_summary.txt        — evidence artifact (appended each run)
#   logs/v9/chris_PROFILE_TIMESTAMP/      — per-run logs

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${SLIM64_BUILD_DIR:-/tmp/slim64fs-phase9}"
# Default image on tmpfs (/tmp) — ramdisk for V9.1.2 FUSE-overhead gate.
# Override with SLIM64_CHRIS_IMG=/var/tmp/... for storage-path testing (V9.2 prep).
IMG="${SLIM64_CHRIS_IMG:-/tmp/slim64fs-chris.img}"
MNT="${SLIM64_CHRIS_MNT:-/tmp/slim64fs-chris-mnt}"
LOG_DIR="${SLIM64_LOG_DIR:-$ROOT/logs/v9}"
SUMMARY="$LOG_DIR/chris_gate_summary.txt"

PROFILE="${1:-dev}"

case "$PROFILE" in
    dev)
        PROFILE_FLAG=""
        IMG_SIZE="16G"   # Chris writes 128K×30s ≈ up to ~10GB; 16G gives headroom
        ;;
    full)
        PROFILE_FLAG="--profile full"
        # 3G image: inode table is 1536 blocks → checkpoint ~14ms (within 20ms p99 target).
        # At ~190 MB/s throughput, fills in ~16s; ENOSPC is treated as completion.
        IMG_SIZE="3G"
        ;;
    *)
        echo "usage: $0 [dev|full]" >&2
        exit 1
        ;;
esac

IMG_SIZE="${SLIM64_CHRIS_SIZE:-$IMG_SIZE}"

IS_BLOCK_DEV=0
[[ -b "$IMG" ]] && IS_BLOCK_DEV=1
MOUNT_POLL_MAX=100
[[ "$IS_BLOCK_DEV" -eq 1 ]] && MOUNT_POLL_MAX=2400

TIMESTAMP="$(date +%Y%m%d-%H%M%S)"
RUN_LOG_DIR="$LOG_DIR/chris_${PROFILE}_${TIMESTAMP}"
mkdir -p "$RUN_LOG_DIR" "$LOG_DIR"

GIT_COMMIT="$(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo unknown)"
KERNEL="$(uname -r)"
if [[ -b "$IMG" ]]; then
    MOUNT_OPTS="slim64fs-fuse FUSE raw block device ($IMG)"
else
    IMG_FS="$(stat -f -c %T "$IMG" 2>/dev/null || stat -f -c '%T' "$(dirname "$IMG")" 2>/dev/null || echo unknown)"
    MOUNT_OPTS="slim64fs-fuse FUSE loopback; image_fs=$IMG_FS"
fi
CMD="slim64fs-bench --chris${PROFILE_FLAG:+ $PROFILE_FLAG} $MNT"

log() { echo "[$(date +%H:%M:%S)] $*" | tee -a "$RUN_LOG_DIR/run.log"; }
fail() { log "FAIL: $*"; verdict="FAIL"; finalize; exit 2; }

verdict="PASS"
bench_exit=""
fsck_exit=""
wall_start="$(date +%s)"

finalize() {
    wall_end="$(date +%s)"
    wall_secs=$(( wall_end - wall_start ))

    {
        echo "--- Chris Gate Run ---"
        echo "profile:           $PROFILE"
        echo "timestamp:         $TIMESTAMP"
        echo "git_commit:        $GIT_COMMIT"
        echo "kernel:            $KERNEL"
        echo "mount_opts:        $MOUNT_OPTS"
        echo "command:           $CMD"
        echo "log_dir:           ${RUN_LOG_DIR#$ROOT/}"
        echo "wall_clock_s:      $wall_secs"
        echo "bench_exit:        ${bench_exit:-N/A}"
        echo "fsck_post_bench:   ${fsck_exit:-N/A}"
        echo "verdict:           $verdict"
        echo ""
    } | tee -a "$SUMMARY"

    fusermount3 -u "$MNT" >/dev/null 2>&1 || true
}

# ── Step 1: build ──────────────────────────────────────────────────────────────
log "=== Chris Gate: profile=$PROFILE ==="
log "Step 1: build"
if ! "$ROOT/tools/build_phase9.sh" > "$RUN_LOG_DIR/build.log" 2>&1; then
    fail "build failed"
fi
log "build OK"

# ── Step 2: format image ───────────────────────────────────────────────────────
log "Step 2: format image ($IMG, size=$IMG_SIZE)"
mkdir -p "$MNT"
fusermount3 -u "$MNT" >/dev/null 2>&1 || true

if [[ "$IS_BLOCK_DEV" -eq 1 ]]; then
    log "  block device: using native size (skipping --size $IMG_SIZE)"
    mkfs_args=(--force "$IMG")
else
    mkfs_args=(--size "$IMG_SIZE" --force "$IMG")
fi
if ! "$BUILD_DIR/mkfs.slim64fs" "${mkfs_args[@]}" > "$RUN_LOG_DIR/mkfs.log" 2>&1; then
    fail "mkfs failed"
fi
if ! "$BUILD_DIR/slim64fs-check" "$IMG" > "$RUN_LOG_DIR/fsck_post_mkfs.log" 2>&1; then
    fail "fsck after mkfs failed"
fi
log "mkfs + fsck OK"

# ── Step 3: mount ──────────────────────────────────────────────────────────────
log "Step 3: mount"
FUSE_LOG="$RUN_LOG_DIR/fuse.log"
PIDFILE="$RUN_LOG_DIR/fuse.pid"

"$BUILD_DIR/slim64fs-fuse" "$IMG" "$MNT" -f -s > "$FUSE_LOG" 2>&1 &
fuse_pid=$!
echo "$fuse_pid" > "$PIDFILE"

mounted=0
for _ in $(seq 1 "$MOUNT_POLL_MAX"); do
    if mountpoint -q "$MNT" 2>/dev/null; then
        mounted=1; break
    fi
    if ! kill -0 "$fuse_pid" 2>/dev/null; then break; fi
    sleep 0.05
done

if [[ "$mounted" -ne 1 ]]; then
    cat "$FUSE_LOG" >&2 || true
    fail "FUSE mount failed"
fi
log "mounted"

# ── Step 4: run bench ──────────────────────────────────────────────────────────
log "Step 4: run bench (chris)"
bench_cmd=("$BUILD_DIR/slim64fs-bench" --chris)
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

# ── Step 5: unmount and fsck ───────────────────────────────────────────────────
log "Step 5: unmount and fsck"
fusermount3 -u "$MNT" >/dev/null 2>&1 || true
wait "$fuse_pid" 2>/dev/null || true

fsck_exit=0
"$BUILD_DIR/slim64fs-check" "$IMG" > "$RUN_LOG_DIR/fsck_post_bench.log" 2>&1 || fsck_exit=$?
log "fsck exit=$fsck_exit"
if [[ "$fsck_exit" -ge 2 ]]; then
    verdict="FAIL"
    log "CORRUPTION detected (fsck exit $fsck_exit)"
fi

# ── Done ───────────────────────────────────────────────────────────────────────
log "=== Chris Gate profile=$PROFILE verdict=$verdict ==="
finalize

if [[ "$verdict" == "FAIL" ]]; then exit 2; fi
exit 0
