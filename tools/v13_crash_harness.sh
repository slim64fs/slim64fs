#!/usr/bin/env bash
# V13.1 — Cross-directory rename crash harness
#
# Determines whether a crash between to_parent flush and from_parent flush
# produces a namespace duplicate (file visible in both directories).
#
# MECHANISM:
#   maybe_flush_dir() only flushes when dir_dirty_ops >= S64_DIR_FLUSH_BATCH (64).
#   With a fresh /dst/, the rename contributes only 1 dirty op → flush is a no-op.
#   To trigger an actual flush during the rename, we pre-populate /dst/ with
#   exactly 63 dummy files (without an intervening fsync). The rename's
#   mark_dir_dirty pushes the count to 64, triggering the flush. At that
#   point, /dst/'s directory block is written to disk with file.txt included,
#   while /src/'s directory block (flushed during the setup fsync) still has
#   file.txt too → duplicate on recovery.
#
# STEP SEQUENCE:
#   1. Format fresh image
#   2. Mount daemon with crash hook ARMED (S64_CRASH_AFTER_DST_FLUSH=1 inherited)
#   3. mkdir /src /dst; create /src/file.txt
#   4. fsync → commits /src/ (with file.txt) and /dst/ (empty) to disk; resets ops
#   5. Create 63 dummy files in /dst/ (no fsync) → /dst/ dir_dirty_ops = 63
#   6. mv /src/file.txt /dst/file.txt:
#        mark_dirty(to_parent) → ops=64 → maybe_flush_dir ACTUALLY FLUSHES /dst/
#        (disk block: 63 dummy + file.txt)
#        crash hook fires → abort()
#   7. Remount with normal binary (ro) and inspect
#   8. slim64fs-check
#
# EXPECTED IF BUG EXISTS:
#   /src/ base block: file.txt (from step 4 fsync)
#   /src/ dirlog: RENAME_FROM → unmatched pending → file.txt stays in /src/
#   /dst/ base block: file.txt (from step 6 flush)
#   /dst/ dirlog: 63 CREATEs + RENAME_TO → CREATEs already in base; RENAME_TO ignored
#   → file.txt in BOTH /src/ and /dst/ → DUPLICATE
#
# Outcome A: file in BOTH /src/ and /dst/  → BUG CONFIRMED  → proceed to V13.2
# Outcome B: file in one location only (or neither)  → NOT REPRODUCED
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${SLIM64_BUILD_DIR:-/tmp/slim64fs-phase9}"
IMG="${SLIM64_CRASH_IMG:-/tmp/slim64fs-crash-test.img}"
MNT="${SLIM64_CRASH_MNT:-/tmp/slim64fs-crash-mnt}"
LOG_DIR="$ROOT/logs/v13"

FUSE_NORMAL="$BUILD_DIR/slim64fs-fuse"
FUSE_CRASH="$BUILD_DIR/slim64fs-fuse-crashinject"
MKFS="$BUILD_DIR/slim64fs-mkfs"
CHECK="$BUILD_DIR/slim64fs-check"

mkdir -p "$LOG_DIR" "$MNT"

log() { printf '[v13.1] %s\n' "$*"; }

umount_mnt() {
    fusermount3 -uz "$MNT" 2>/dev/null || true
    sleep 0.2
}
trap umount_mnt EXIT

# ── Step 1: Format fresh image ────────────────────────────────────────────────
log "step 1/8: format image ($IMG)"
"$MKFS" --size 256M --force "$IMG"

# ── Step 2: Mount daemon with crash hook ARMED ───────────────────────────────
# S64_CRASH_AFTER_DST_FLUSH=1 is exported before forking so the daemon inherits it.
# The hook fires only inside cross-directory renames; mkdir/create/fsync are safe.
log "step 2/8: mount crashinject daemon (S64_CRASH_AFTER_DST_FLUSH=1 armed)"
export S64_CRASH_AFTER_DST_FLUSH=1
"$FUSE_CRASH" "$IMG" "$MNT" -f -s >/tmp/slim64fs-crash-fuse.log 2>&1 &
FUSE_PID=$!
sleep 0.4
if ! kill -0 "$FUSE_PID" 2>/dev/null; then
    log "ERROR: crashinject FUSE failed to start"
    cat /tmp/slim64fs-crash-fuse.log || true
    exit 1
fi
log "  FUSE pid=$FUSE_PID"
unset S64_CRASH_AFTER_DST_FLUSH

# ── Step 3: Create /src/file.txt ─────────────────────────────────────────────
log "step 3/8: mkdir /src /dst; create /src/file.txt"
mkdir -p "$MNT/src" "$MNT/dst"
echo "hello from slim64fs crash test" > "$MNT/src/file.txt"
log "  /src/file.txt created"

# ── Step 4: fsync to commit /src/ (with file.txt) and /dst/ (empty) to disk ──
# After this, /src/'s directory block on disk has file.txt.
# dir_dirty_ops for both /src/ and /dst/ reset to 0.
log "step 4/8: fsync — commits /src/file.txt and empty /dst/ to disk"
python3 -c "
import os
fd = os.open('$MNT/src/file.txt', os.O_RDONLY)
os.fsync(fd)
os.close(fd)
"
log "  checkpoint complete — /src/ block has file.txt; /dst/ block is empty"

# ── Step 5: Pre-populate /dst/ with 63 dummy files (no fsync) ────────────────
# This accumulates 63 dirty ops on /dst/ without triggering a flush.
# (S64_DIR_FLUSH_BATCH = 64; 63 < 64 → maybe_flush_dir stays a no-op)
# The 63 dummy entries are in /dst/'s dirlog but NOT in its directory block yet.
log "step 5/8: create 63 dummy files in /dst/ (no fsync → dir_dirty_ops=63)"
for i in $(seq 1 63); do
    touch "$MNT/dst/dummy_$(printf '%03d' "$i")"
done
log "  63 dummy files created; /dst/ dir_dirty_ops=63"

# ── Step 6: Crash-inject rename ───────────────────────────────────────────────
# The rename's mark_dir_dirty(to_parent) pushes /dst/ ops to 64.
# maybe_flush_dir fires and writes /dst/'s block to disk:
#   block contains: 63 dummy files + file.txt (just upserted)
# The crash hook then fires via abort() in the FUSE daemon.
log "step 6/8: mv /src/file.txt /dst/file.txt  (abort expected: ops=64 triggers flush + crash)"
set +e
mv "$MNT/src/file.txt" "$MNT/dst/file.txt" 2>/dev/null
MV_RC=$?
set -e
log "  mv rc=$MV_RC"

# Wait for FUSE daemon to die from abort()
sleep 0.5
if kill -0 "$FUSE_PID" 2>/dev/null; then
    log "WARNING: FUSE daemon still alive — kill -9"
    kill -9 "$FUSE_PID" 2>/dev/null || true
    sleep 0.2
fi
umount_mnt

# ── Step 7: Remount with normal binary (read-only) ────────────────────────────
log "step 7/8: remount with normal binary (ro) for inspection"
"$FUSE_NORMAL" "$IMG" "$MNT" -f -s -o ro >/tmp/slim64fs-crash-fuse-ro.log 2>&1 &
FUSE_PID2=$!
sleep 0.4
if ! kill -0 "$FUSE_PID2" 2>/dev/null; then
    log "ERROR: normal FUSE failed to start after crash"
    cat /tmp/slim64fs-crash-fuse-ro.log || true
    exit 1
fi

SRC_CONTENTS=$(ls "$MNT/src/" 2>/dev/null || echo "")
DST_CONTENTS=$(ls "$MNT/dst/" 2>/dev/null | grep -v "^dummy_" || echo "")
SRC_HAS=0
DST_HAS=0
echo "$SRC_CONTENTS" | grep -q "file.txt" && SRC_HAS=1 || true
echo "$DST_CONTENTS" | grep -q "file.txt" && DST_HAS=1 || true

log "  /src/ contents: $(echo "$SRC_CONTENTS" | tr '\n' ' ' | sed 's/ $//')"
log "  /dst/file.txt present (ignoring dummies): $DST_HAS"
log "  /src/file.txt present: $SRC_HAS"
log "  /dst/file.txt present: $DST_HAS"

umount_mnt

# ── Step 8: slim64fs-check ────────────────────────────────────────────────────
log "step 8/8: slim64fs-check on post-crash image"
"$CHECK" "$IMG" 2>&1 | tee "$LOG_DIR/v13.1-check.log" || true
CHECK_RC=${PIPESTATUS[0]}

# ── Verdict ───────────────────────────────────────────────────────────────────
echo ""
if [ "$SRC_HAS" -eq 1 ] && [ "$DST_HAS" -eq 1 ]; then
    log "VERDICT: [V13.1] CONFIRMED: duplicate entry after cross-dir rename crash"
    log "  file.txt visible in BOTH /src/ and /dst/ — namespace inconsistency reproduced"
    VERDICT="CONFIRMED"
    ARTIFACT_EXT="ok"
elif [ "$SRC_HAS" -eq 0 ] && [ "$DST_HAS" -eq 0 ]; then
    log "VERDICT: [V13.1] NOT REPRODUCED — file in NEITHER directory"
    VERDICT="NOT_REPRODUCED_ORPHAN"
    ARTIFACT_EXT="nok"
elif [ "$SRC_HAS" -eq 1 ] && [ "$DST_HAS" -eq 0 ]; then
    log "VERDICT: [V13.1] NOT REPRODUCED — file at source only (rename rolled back)"
    VERDICT="NOT_REPRODUCED_ROLLBACK"
    ARTIFACT_EXT="nok"
else
    log "VERDICT: [V13.1] NOT REPRODUCED — file at destination only"
    VERDICT="NOT_REPRODUCED_COMPLETE"
    ARTIFACT_EXT="nok"
fi
log "slim64fs-check exit code: $CHECK_RC"

ARTIFACT="$LOG_DIR/v13.1-crash-harness.$ARTIFACT_EXT"
{
    printf 'V13.1 — Cross-Directory Rename Crash Harness\n'
    printf 'date: %s\n' "$(date -u '+%Y-%m-%d %H:%M:%S UTC')"
    printf 'verdict: %s\n' "$VERDICT"
    printf 'src_has_file: %s\n' "$SRC_HAS"
    printf 'dst_has_file: %s\n' "$DST_HAS"
    printf 'mv_rc: %s\n' "$MV_RC"
    printf 'check_rc: %s\n' "$CHECK_RC"
    printf 'mechanism: dst pre-populated with 63 dummies to trigger dir_dirty_ops=64 flush during rename\n'
} > "$ARTIFACT"

log "artifact: $ARTIFACT"
