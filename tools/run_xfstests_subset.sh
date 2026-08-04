#!/usr/bin/env bash
set -euo pipefail

if ! command -v check >/dev/null 2>&1; then
    echo "xfstests 'check' command not found; run tools/real_phase9_smoke.sh for local harness verification." >&2
    exit 2
fi

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
source "$ROOT/tools/xfstests_slim64fs.env"

"$ROOT/tools/build_phase9.sh" >/dev/null
"$ROOT/tools/reset_phase9_image.sh" "$TEST_DEV" >/dev/null
"$ROOT/tools/reset_phase9_image.sh" "$SCRATCH_DEV" >/dev/null

check generic/001 generic/002 generic/005 generic/011 generic/013 generic/035 generic/062 generic/075 generic/091 generic/100
