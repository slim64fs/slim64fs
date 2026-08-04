#!/usr/bin/env bash
# run_fsx_v8_1_replay.sh — V8.1 Replay Determinism Frontier (fsx-first)
#
# Controlled fsx crash/recovery expansion focused on:
# - replay determinism across repeated remounts
# - file-size coherence after interrupted mutation history
# - strict post-fsync survival checks
# - explicit recoverable-archaeology warning visibility
#
# This script intentionally avoids broad chaos expansion.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$("$ROOT/tools/build_phase9.sh" --path)"

MODE="mid-crash"                 # mid-crash | post-fsync
IMG=/tmp/slim64fs-fsx-v81.img
MNT=/tmp/slim64fs-fsx-v81-mnt
OPS=4000
SEEDS="7 42 99"
REMOUNTS=3
CRASH_DELAY_MS=250
FSX_BIN="${FSX_BIN:-fsx}"
LOG_DIR="$ROOT/logs/v8"
STAMP="$(date -u '+%Y%m%d-%H%M%S')"
RUN_DIR="$LOG_DIR/fsx_v8_1_$STAMP"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --mode)           MODE="$2"; shift 2 ;;
        --image)          IMG="$2"; shift 2 ;;
        --mount)          MNT="$2"; shift 2 ;;
        --ops)            OPS="$2"; shift 2 ;;
        --seeds)          SEEDS="$2"; shift 2 ;;
        --remounts)       REMOUNTS="$2"; shift 2 ;;
        --crash-delay-ms) CRASH_DELAY_MS="$2"; shift 2 ;;
        --fsx-bin)        FSX_BIN="$2"; shift 2 ;;
        *)                printf 'unknown arg: %s\n' "$1" >&2; exit 2 ;;
    esac
done

if [[ "$MODE" != "mid-crash" && "$MODE" != "post-fsync" ]]; then
    printf 'invalid --mode: %s (expected mid-crash|post-fsync)\n' "$MODE" >&2
    exit 2
fi

MKFS="$BUILD_DIR/mkfs.slim64fs"
FUSE="$BUILD_DIR/slim64fs-fuse"
CHECK="$BUILD_DIR/slim64fs-check"
DUMP="$BUILD_DIR/slim64fs-dump"

for bin in "$MKFS" "$FUSE" "$CHECK" "$DUMP"; do
    [[ -x "$bin" ]] || { printf 'missing binary: %s\n' "$bin" >&2; exit 1; }
done

if ! command -v "$FSX_BIN" >/dev/null 2>&1; then
    printf 'fsx not found. Install xfstests or set FSX_BIN.\n' >&2
    exit 1
fi

mkdir -p "$MNT" "$RUN_DIR"
SUMMARY="$RUN_DIR/summary.txt"
: > "$SUMMARY"

cleanup() {
    fusermount3 -u "$MNT" >/dev/null 2>&1 || fusermount3 -uz "$MNT" >/dev/null 2>&1 || true
}
trap cleanup EXIT

wait_mount() {
    local pid="$1"
    for _ in $(seq 1 120); do
        if mountpoint -q "$MNT"; then
            return 0
        fi
        if ! kill -0 "$pid" >/dev/null 2>&1; then
            return 1
        fi
        sleep 0.05
    done
    return 1
}

start_fuse() {
    local log="$1"
    "$FUSE" "$IMG" "$MNT" -f -s >"$log" 2>&1 &
    echo $!
}

kill_fuse_crash_first() {
    local pid="$1"
    kill -9 "$pid" >/dev/null 2>&1 || true
    wait "$pid" >/dev/null 2>&1 || true
    fusermount3 -uz "$MNT" >/dev/null 2>&1 || true
    sleep 0.10
}

capture_pre_remount_forensics() {
    local seed_dir="$1"
    "$DUMP" --superblock --commits --txn --inodes --dirlog 1 --bitmap "$IMG" \
      > "$seed_dir/postcrash_preremount.dump.txt" 2>&1 || true
    "$CHECK" --verify "$IMG" > "$seed_dir/postcrash_preremount.check.txt" 2>&1 || true
}

classify_precheck_warning() {
    local check_file="$1"
    if rg -q 'DIRTY_BITMAP|DIRTY_INODE_TABLE' "$check_file"; then
        printf 'WARN: C2_MIDWRITE_RECOVERABLE_DIRTY_PRIMARY'
    else
        printf 'WARN: none'
    fi
}

manifest_mount_state() {
    local out="$1"
    (
        cd "$MNT"
        find . -mindepth 1 -printf '%y|%m|%s|%p\n' | sort
        find . -type f -print0 | sort -z | xargs -0 -r sha256sum
    ) > "$out"
}

manifest_hash() {
    local manifest="$1"
    sha256sum "$manifest" | awk '{print $1}'
}

parse_check_hard_fail() {
    local check_file="$1"
    if rg -q '\[CORRUPT|\[UNREACHABLE|\[FAIL' "$check_file"; then
        return 0
    fi
    return 1
}

passes=0
fails=0

printf 'V8.1 fsx replay determinism run\n' | tee -a "$SUMMARY"
printf 'mode=%s ops=%s seeds="%s" remounts=%s crash_delay_ms=%s\n\n' \
  "$MODE" "$OPS" "$SEEDS" "$REMOUNTS" "$CRASH_DELAY_MS" | tee -a "$SUMMARY"

for seed in $SEEDS; do
    seed_dir="$RUN_DIR/seed_${seed}"
    mkdir -p "$seed_dir"
    fuse_log="$seed_dir/fuse.log"
    fsx_log="$seed_dir/fsx.log"

    printf '[seed=%s] setup\n' "$seed" | tee -a "$SUMMARY"
    "$MKFS" "$IMG" --size 64M --force >/dev/null

    fuse_pid="$(start_fuse "$fuse_log")"
    if ! wait_mount "$fuse_pid"; then
        printf '[seed=%s] FAIL mount startup\n\n' "$seed" | tee -a "$SUMMARY"
        kill_fuse_crash_first "$fuse_pid"
        fails=$((fails + 1))
        continue
    fi

    printf 'SLIM64FS_V81_BASELINE\n' > "$MNT/baseline"
    sync "$MNT/baseline" 2>/dev/null || true

    target="$MNT/fsx_testfile"
    set +e
    "$FSX_BIN" -N "$OPS" -S "$seed" "$target" > "$fsx_log" 2>&1 &
    fsx_pid=$!

    if [[ "$MODE" == "mid-crash" ]]; then
        sleep "$(awk "BEGIN { printf \"%.3f\", $CRASH_DELAY_MS/1000 }")"
        kill_fuse_crash_first "$fuse_pid"
        wait "$fsx_pid" >/dev/null 2>&1
        fsx_rc=$?
    else
        wait "$fsx_pid"
        fsx_rc=$?
        # Force data boundary for post-fsync mode before crash.
        sync "$target" 2>/dev/null || true
        kill_fuse_crash_first "$fuse_pid"
    fi
    set -e

    capture_pre_remount_forensics "$seed_dir"

    warn_class="$(classify_precheck_warning "$seed_dir/postcrash_preremount.check.txt")"

    # Repeated-remount determinism checks.
    deterministic_ok=1
    replay_ok=1
    size_ok=1
    postsync_warn_ok=1
    manifest_ref=""
    hash_ref=""

    for i in $(seq 1 "$REMOUNTS"); do
        remount_log="$seed_dir/remount_${i}.fuse.log"
        check_out="$seed_dir/remount_${i}.check.txt"
        manifest="$seed_dir/remount_${i}.manifest.txt"

        fuse_pid="$(start_fuse "$remount_log")"
        if ! wait_mount "$fuse_pid"; then
            replay_ok=0
            kill_fuse_crash_first "$fuse_pid"
            break
        fi

        if [[ ! -f "$MNT/baseline" ]]; then
            replay_ok=0
        fi

        if [[ -f "$MNT/fsx_testfile" ]]; then
            stat -c '%s' "$MNT/fsx_testfile" > "$seed_dir/remount_${i}.filesize.txt"
        else
            printf 'absent\n' > "$seed_dir/remount_${i}.filesize.txt"
        fi

        manifest_mount_state "$manifest"
        mh="$(manifest_hash "$manifest")"
        printf '%s\n' "$mh" > "$seed_dir/remount_${i}.manifest.sha256"

        fusermount3 -u "$MNT" >/dev/null 2>&1 || fusermount3 -uz "$MNT" >/dev/null 2>&1 || true
        wait "$fuse_pid" >/dev/null 2>&1 || true

        "$CHECK" --verify "$IMG" > "$check_out" 2>&1 || true
        if parse_check_hard_fail "$check_out"; then
            replay_ok=0
        fi

        if [[ -z "$manifest_ref" ]]; then
            manifest_ref="$manifest"
            hash_ref="$mh"
        else
            if ! cmp -s "$manifest_ref" "$manifest"; then
                deterministic_ok=0
            fi
            if [[ "$mh" != "$hash_ref" ]]; then
                deterministic_ok=0
            fi
        fi
    done

    if [[ "$REMOUNTS" -ge 2 ]]; then
        size_ref="$(cat "$seed_dir/remount_1.filesize.txt" 2>/dev/null || echo missing)"
        for i in $(seq 2 "$REMOUNTS"); do
            cur="$(cat "$seed_dir/remount_${i}.filesize.txt" 2>/dev/null || echo missing)"
            if [[ "$cur" != "$size_ref" ]]; then
                size_ok=0
            fi
        done
    fi

    verdict="PASS"
    reason=""
    if [[ "$MODE" == "post-fsync" && "$warn_class" != "WARN: none" ]]; then
        postsync_warn_ok=0
    fi

    if [[ "$MODE" == "post-fsync" && "$fsx_rc" -ne 0 ]]; then
        verdict="FAIL"
        reason="post-fsync fsx run failed rc=$fsx_rc"
    elif [[ "$postsync_warn_ok" -ne 1 ]]; then
        verdict="FAIL"
        reason="post-fsync warning escalation detected ($warn_class)"
    elif [[ "$replay_ok" -ne 1 ]]; then
        verdict="FAIL"
        reason="remount/check replay coherence failure"
    elif [[ "$deterministic_ok" -ne 1 ]]; then
        verdict="FAIL"
        reason="nondeterministic repeated-remount manifest"
    elif [[ "$size_ok" -ne 1 ]]; then
        verdict="FAIL"
        reason="file-size mismatch across remounts"
    fi

    if [[ "$verdict" == "PASS" ]]; then
        if [[ "$warn_class" == "WARN: none" ]]; then
            printf '[PASS] seed=%s mode=%s fsx_rc=%s\n' "$seed" "$MODE" "$fsx_rc" | tee -a "$SUMMARY"
        else
            printf '[PASS:%s] seed=%s mode=%s fsx_rc=%s\n' "${warn_class#WARN: }" "$seed" "$MODE" "$fsx_rc" | tee -a "$SUMMARY"
        fi
        passes=$((passes + 1))
    else
        printf '[FAIL] seed=%s mode=%s reason=%s fsx_rc=%s\n' "$seed" "$MODE" "$reason" "$fsx_rc" | tee -a "$SUMMARY"
        cp -f "$IMG" "$seed_dir/image_after_failure.img" >/dev/null 2>&1 || true
        fails=$((fails + 1))
    fi

    printf '  artifacts: %s\n\n' "$seed_dir" | tee -a "$SUMMARY"
done

printf 'TOTAL pass=%d fail=%d\n' "$passes" "$fails" | tee -a "$SUMMARY"
printf 'Summary: %s\n' "$SUMMARY"

if (( fails > 0 )); then
    exit 1
fi
