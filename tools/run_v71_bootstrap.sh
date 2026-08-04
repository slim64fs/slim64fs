#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MARKER_DEFAULT="$ROOT/logs/v7/v7.0-baseline.ok"
MARKER="$MARKER_DEFAULT"
REVALIDATE=0
VALIDATE_ONLY=0
FORCE=0

REQUIRED_PASS=61
REQUIRED_FAIL=0
STRICT_SKIP_THRESHOLD=0
TRANSITION_SKIP_THRESHOLD=1
EFFECTIVE_SKIP_THRESHOLD="$STRICT_SKIP_THRESHOLD"

usage() {
    cat <<USAGE
Usage: $0 [--revalidate] [--marker PATH] [--validate-only] [--force]
USAGE
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --revalidate)
            REVALIDATE=1
            shift
            ;;
        --marker)
            [[ $# -ge 2 ]] || { echo "--marker requires a path" >&2; exit 2; }
            MARKER="$2"
            shift 2
            ;;
        --validate-only)
            VALIDATE_ONLY=1
            shift
            ;;
        --force)
            FORCE=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

if [[ "$FORCE" -eq 1 ]]; then
    echo "WARNING: Bypassing V7.0 semantic baseline gate (--force)." >&2
    echo "         Results may not be historically comparable." >&2
    echo "         Marker will NOT be written or updated." >&2
fi

parse_marker() {
    local marker="$1"
    local mpass mfail mskip mthresh

    [[ -f "$marker" ]] || return 1

    mpass="$(awk -F= '/^PASS=/{print $2; exit}' "$marker" | tr -d '[:space:]')"
    mfail="$(awk -F= '/^FAIL=/{print $2; exit}' "$marker" | tr -d '[:space:]')"
    mskip="$(awk -F= '/^SKIP=/{print $2; exit}' "$marker" | tr -d '[:space:]')"
    mthresh="$(awk -F= '/^THRESHOLD_SKIP=/{print $2; exit}' "$marker" | sed -E 's/[[:space:]]*#.*$//' | tr -d '[:space:]')"

    [[ "$mpass" =~ ^[0-9]+$ ]] || return 1
    [[ "$mfail" =~ ^[0-9]+$ ]] || return 1
    [[ "$mskip" =~ ^[0-9]+$ ]] || return 1
    [[ "$mthresh" =~ ^[0-9]+$ ]] || return 1

    MARKER_PASS="$mpass"
    MARKER_FAIL="$mfail"
    MARKER_SKIP="$mskip"
    MARKER_THRESHOLD_SKIP="$mthresh"
    return 0
}

parse_baby_summary() {
    local logf="$1"
    local summary pass fail skip

    summary="$(grep -E 'PASS:[[:space:]]*[0-9]+[[:space:]]+FAIL:[[:space:]]*[0-9]+[[:space:]]+SKIP:[[:space:]]*[0-9]+' "$logf" | tail -n1 || true)"
    [[ -n "$summary" ]] || return 1

    pass="$(echo "$summary" | sed -E 's/.*PASS:[[:space:]]*([0-9]+).*/\1/')"
    fail="$(echo "$summary" | sed -E 's/.*FAIL:[[:space:]]*([0-9]+).*/\1/')"
    skip="$(echo "$summary" | sed -E 's/.*SKIP:[[:space:]]*([0-9]+).*/\1/')"

    [[ "$pass" =~ ^[0-9]+$ ]] || return 1
    [[ "$fail" =~ ^[0-9]+$ ]] || return 1
    [[ "$skip" =~ ^[0-9]+$ ]] || return 1

    BABY_PASS="$pass"
    BABY_FAIL="$fail"
    BABY_SKIP="$skip"
    return 0
}

write_marker() {
    local marker="$1"
    local pass="$2"
    local fail="$3"
    local skip="$4"
    local ts sha

    ts="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
    sha="$(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo unknown)"

    mkdir -p "$(dirname "$marker")"
    cat > "$marker" <<MARKER
PASS=$pass
FAIL=$fail
SKIP=$skip
TIMESTAMP=$ts
GIT_SHA=$sha
THRESHOLD_SKIP=$EFFECTIVE_SKIP_THRESHOLD
MARKER
}

gate_satisfied() {
    local pass="$1" fail="$2" skip="$3"
    [[ "$pass" -ge "$REQUIRED_PASS" ]] && [[ "$fail" -eq "$REQUIRED_FAIL" ]] && [[ "$skip" -le "$EFFECTIVE_SKIP_THRESHOLD" ]]
}

run_baby_gate() {
    local logf
    logf="$(mktemp /tmp/v71_baby_gate.XXXXXX.log)"

    echo "[v71] Running baby baseline gate..."
    if ! bash "$ROOT/tools/baby_xfstests.sh" /tmp/slim64_baby_mnt_v71 /tmp/slim64_baby_v71.img | tee "$logf"; then
        echo "[v71] baby_xfstests failed" >&2
        rm -f "$logf"
        return 1
    fi

    if ! parse_baby_summary "$logf"; then
        echo "[v71] Unable to parse baby_xfstests summary" >&2
        rm -f "$logf"
        return 1
    fi

    rm -f "$logf"

    if ! gate_satisfied "$BABY_PASS" "$BABY_FAIL" "$BABY_SKIP"; then
        echo "[v71] Gate not satisfied: PASS=$BABY_PASS FAIL=$BABY_FAIL SKIP=$BABY_SKIP (requires PASS>=$REQUIRED_PASS FAIL=$REQUIRED_FAIL SKIP<=$EFFECTIVE_SKIP_THRESHOLD)" >&2
        return 1
    fi

    if [[ "$FORCE" -eq 0 ]]; then
        write_marker "$MARKER" "$BABY_PASS" "$BABY_FAIL" "$BABY_SKIP"
        echo "[v71] Baseline marker written: $MARKER"
    fi

    return 0
}

validate_gate() {
    if [[ "$FORCE" -eq 1 ]]; then
        echo "[v71] Gate bypassed by --force"
        return 0
    fi

    if [[ "$REVALIDATE" -eq 1 ]]; then
        run_baby_gate
        return $?
    fi

    if parse_marker "$MARKER"; then
        if gate_satisfied "$MARKER_PASS" "$MARKER_FAIL" "$MARKER_SKIP"; then
            echo "[v71] Using baseline marker: $MARKER (PASS=$MARKER_PASS FAIL=$MARKER_FAIL SKIP=$MARKER_SKIP)"
            return 0
        fi
        echo "[v71] Marker present but threshold not satisfied, revalidating..."
        run_baby_gate
        return $?
    fi

    echo "[v71] Marker missing or malformed: $MARKER"
    run_baby_gate
}

validate_gate

if [[ "$VALIDATE_ONLY" -eq 1 ]]; then
    echo "[v71] Gate validation complete (--validate-only)."
    exit 0
fi

if ! command -v check >/dev/null 2>&1; then
    echo "xfstests 'check' command not found; run tools/real_phase9_smoke.sh for local harness verification." >&2
    exit 2
fi

echo "[v71] Running V7.1 bootstrap subset..."
bash "$ROOT/tools/run_xfstests_subset.sh"
