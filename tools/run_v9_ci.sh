#!/usr/bin/env bash
# run_v9_ci.sh — V9.3 regression harness
#
# build → format sanity → Jay smoke → Chris smoke
# Exits non-zero on any failure. Runs in <2 min on tmpfs.
# Run before every commit.
#
# Env overrides:
#   SLIM64_BUILD_DIR  — binary output dir (default: /tmp/slim64fs-phase9)
#   SLIM64_JAY_IMG    — Jay image path    (default: /tmp/slim64fs-jay.img)
#   SLIM64_CHRIS_IMG  — Chris image path  (default: /tmp/slim64fs-chris.img)

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
export SLIM64_BUILD_DIR="${SLIM64_BUILD_DIR:-/tmp/slim64fs-phase9}"
CI_VERIFY_IMG="/tmp/slim64fs-ci-verify.img"

log() { printf '[ci %s] %s\n' "$(date +%H:%M:%S)" "$*"; }

ci_start="$(date +%s)"
log "=== V9.3 CI ==="

# ── Step 1: build ──────────────────────────────────────────────────────────────
log "step 1/4: build"
"$ROOT/tools/build_phase9.sh" > /dev/null
log "build OK ($SLIM64_BUILD_DIR)"

# ── Step 2: format sanity ──────────────────────────────────────────────────────
# mkfs a fresh image and run --verify (superblock + commit slot + metadata CRC
# coherence only — no mount, no bench traffic). Catches on-disk format regressions
# before any gate workload runs.
log "step 2/4: format sanity"
"$SLIM64_BUILD_DIR/mkfs.slim64fs" --size 512M --force "$CI_VERIFY_IMG" > /dev/null
"$SLIM64_BUILD_DIR/slim64fs-check" --verify "$CI_VERIFY_IMG"
rm -f "$CI_VERIFY_IMG"
log "format sanity OK"

# ── Step 3: Jay gate smoke ────────────────────────────────────────────────────
# 100 × 1MB files, no thresholds. Exercises: mkfs → mount → metadata write path
# → dirlog → fsck → remount → cleanup fsck. ~30s on tmpfs.
log "step 3/4: Jay gate (smoke)"
"$ROOT/tools/run_jay_gate.sh" smoke
log "Jay gate OK"

# ── Step 4: Chris gate smoke ──────────────────────────────────────────────────
# 30s sustained write, 128K chunks, fsync/8MB, no thresholds. 2G image cap
# (ENOSPC is treated as completion — caps tmpfs usage, bench still runs full 30s
# at lower throughput or until full). ~35s on tmpfs.
log "step 4/4: Chris gate (smoke)"
SLIM64_CHRIS_SIZE=2G "$ROOT/tools/run_chris_gate.sh" dev
log "Chris gate OK"

log "=== PASS ($(( $(date +%s) - ci_start ))s) ==="
