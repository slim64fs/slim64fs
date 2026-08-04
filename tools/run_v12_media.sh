#!/usr/bin/env bash
# run_v12_media.sh — V12 per-media protocol orchestrator
#
# Runs the full V12 correctness protocol on a physical block device:
#   1. Jay gate (full profile) — on device natively
#   2. Chris gate (full profile) — on device natively
#   3. Chris drop — W3/W4/W5/W6 × 3 seeds, each trial reformats the device directly
#
# Usage:
#   ./tools/run_v12_media.sh <device> <media_label> [drop_size]
#
# Arguments:
#   device      — block device path (e.g., /dev/sdc1)
#   media_label — artifact label: ssd | sd | cfexpress
#   drop_size   — size of the drop simulation image (default: 512G)
#
# Examples:
#   ./tools/run_v12_media.sh /dev/sdc1 ssd 512G
#   ./tools/run_v12_media.sh /dev/sdd cfexpress 512G
#
# Env overrides:
#   SLIM64_BUILD_DIR — path to binaries (default: /tmp/slim64fs-phase9)
#
# Produces:
#   logs/v12/jay_gate_summary.txt
#   logs/v12/chris_gate_summary.txt
#   logs/v12/chris_drop_summary.txt
#   logs/v12/media_matrix/<media_label>.md   — evidence artifact skeleton
#   logs/v12/v12-<media_label>-<timestamp>/  — per-run logs

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

DEV="${1:-}"
LABEL="${2:-}"
DROP_SIZE="${3:-512G}"

if [[ -z "$DEV" || -z "$LABEL" ]]; then
    echo "usage: $0 <device> <media_label> [drop_size]" >&2
    exit 1
fi

if [[ ! -b "$DEV" ]]; then
    echo "error: $DEV is not a block device" >&2
    exit 1
fi

export SLIM64_LOG_DIR="$ROOT/logs/v12"
LOG_DIR="$ROOT/logs/v12"

mkdir -p "$LOG_DIR/media_matrix"

TIMESTAMP="$(date +%Y%m%d-%H%M%S)"
GIT_COMMIT="$(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo unknown)"
KERNEL="$(uname -r)"
DEVICE_MODEL="$(lsblk -dno MODEL "$DEV" 2>/dev/null | xargs || echo unknown)"
DEVICE_SIZE="$(lsblk -dno SIZE "$DEV" 2>/dev/null | xargs || echo unknown)"
DEVICE_TRAN="$(lsblk -dno TRAN "$DEV" 2>/dev/null | xargs || echo unknown)"
RUN_LOG="$LOG_DIR/v12-${LABEL}-${TIMESTAMP}.log"

log() { echo "[$(date +%H:%M:%S)] [v12/$LABEL] $*" | tee -a "$RUN_LOG"; }

log "=== V12 Media Protocol ==="
log "  device:     $DEV"
log "  model:      $DEVICE_MODEL"
log "  size:       $DEVICE_SIZE"
log "  transport:  $DEVICE_TRAN"
log "  label:      $LABEL"
log "  drop_size:  $DROP_SIZE"
log "  git commit: $GIT_COMMIT"
log "  kernel:     $KERNEL"

export SLIM64_SKIP_PERF_GATE=1

overall_verdict="PASS"
jay_verdict="NOT_RUN"
chris_verdict="NOT_RUN"
drop_verdict="NOT_RUN"

# ── Step 1: Jay Gate ───────────────────────────────────────────────────────────
log ""
log "=== Step 1: Jay Gate (full profile) ==="
jay_exit=0
SLIM64_JAY_IMG="$DEV" "$ROOT/tools/run_jay_gate.sh" full 2>&1 | tee -a "$RUN_LOG" || jay_exit=$?

if [[ "$jay_exit" -eq 0 ]]; then
    jay_verdict="PASS"
    log "Jay gate: PASS"
else
    jay_verdict="FAIL"
    overall_verdict="FAIL"
    log "Jay gate: FAIL (exit $jay_exit)"
fi

# ── Step 2: Chris Gate ─────────────────────────────────────────────────────────
log ""
log "=== Step 2: Chris Gate (full profile) ==="
chris_exit=0
SLIM64_CHRIS_IMG="$DEV" "$ROOT/tools/run_chris_gate.sh" full 2>&1 | tee -a "$RUN_LOG" || chris_exit=$?

if [[ "$chris_exit" -eq 0 ]]; then
    chris_verdict="PASS"
    log "Chris gate: PASS"
else
    chris_verdict="FAIL"
    overall_verdict="FAIL"
    log "Chris gate: FAIL (exit $chris_exit)"
fi

# ── Step 3: Chris Drop (direct on device — each trial reformats the device) ────
log ""
log "=== Step 3: Chris Drop ($DROP_SIZE directly on $DEV) ==="
log "  (each of 12 trials: mkfs on device → mount → crash → fsck)"

drop_exit=0
SLIM64_DROP_IMG="$DEV" \
    "$ROOT/tools/run_chris_drop.sh" --size "$DROP_SIZE" 2>&1 | tee -a "$RUN_LOG" \
    || drop_exit=$?

log "  chris drop exit=$drop_exit"

if [[ "$drop_exit" -eq 0 ]]; then
    drop_verdict="PASS"
    log "Chris drop: PASS"
else
    drop_verdict="FAIL"
    overall_verdict="FAIL"
    log "Chris drop: FAIL (exit $drop_exit)"
fi

# ── Summary ────────────────────────────────────────────────────────────────────
log ""
log "=== V12 Summary: $LABEL ==="
log "  Jay gate:    $jay_verdict"
log "  Chris gate:  $chris_verdict"
log "  Chris drop:  $drop_verdict"
log "  Overall:     $overall_verdict"
log "  Logs:        $LOG_DIR/"

# ── Evidence artifact skeleton ─────────────────────────────────────────────────
LABEL_UPPER="$(echo "$LABEL" | tr '[:lower:]' '[:upper:]')"
MEDIA_LOG="$LOG_DIR/media_matrix/${LABEL}.md"

cat > "$MEDIA_LOG" <<EOF
# V12 Media Matrix — ${LABEL_UPPER}

Device: $DEVICE_MODEL  $DEVICE_SIZE  $DEVICE_TRAN
Host: Linux $KERNEL
Date: $(date +%Y-%m-%d)
Git commit: $GIT_COMMIT

## Jay Gate (full profile)

<!-- Pull metrics from $LOG_DIR/jay_gate_summary.txt -->

correctness: $jay_verdict
command: SLIM64_JAY_IMG=$DEV ./tools/run_jay_gate.sh full
log: $LOG_DIR/

## Chris Gate (full profile)

<!-- Pull metrics from $LOG_DIR/chris_gate_summary.txt -->

correctness: $chris_verdict
command: SLIM64_CHRIS_IMG=$DEV ./tools/run_chris_gate.sh full
log: $LOG_DIR/

## Chris Drop Simulation (${DROP_SIZE} loopback on device)

<!-- Pull per-window results from $LOG_DIR/chris_drop_summary.txt -->

| WINDOW | SEED | FSCK_EXIT | NAMESPACE | VERDICT | NOTES |
|--------|------|-----------|-----------|---------|-------|
| W3 | 1 | | | | |
| W3 | 2 | | | | |
| W3 | 3 | | | | |
| W4 | 1 | | | | |
| W4 | 2 | | | | |
| W4 | 3 | | | | |
| W5 | 1 | | | | |
| W5 | 2 | | | | |
| W5 | 3 | | | | |
| W6 | 1 | | | | |
| W6 | 2 | | | | |
| W6 | 3 | | | | |

overall_verdict: $drop_verdict

## Failures, Investigation, and Fixes

<!-- Root cause required for any gate failure — not just symptom -->

## Known Limitations (${LABEL_UPPER} class)

<!-- Any device-specific expected behavior, performance notes, etc. -->
EOF

log "evidence skeleton written: $MEDIA_LOG"
log "=== done: overall_verdict=$overall_verdict ==="

if [[ "$overall_verdict" != "PASS" ]]; then
    exit 2
fi
exit 0
