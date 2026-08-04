#!/usr/bin/env bash
# run_crash_matrix_v8.sh — V8.2 systematic crash matrix
#
# Drives slim64fs_burnin across every operation × barrier combination.
# Each cell runs N iterations (default 100). Results written to
# docs/crash_matrix_results.md.
#
# Usage:
#   tools/run_crash_matrix_v8.sh [--iterations N] [--image IMG] [--mount MNT]
#
# Does NOT replace run_crash_matrix.sh (kept as historical artifact).

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$("$ROOT/tools/build_phase9.sh" --path)"

ITERATIONS=100
IMG=/tmp/slim64fs-burnin.img
MNT=/tmp/slim64fs-burnin-mnt

while [[ $# -gt 0 ]]; do
    case "$1" in
        --iterations) ITERATIONS="$2"; shift 2 ;;
        --image)      IMG="$2";        shift 2 ;;
        --mount)      MNT="$2";        shift 2 ;;
        *)            printf 'unknown arg: %s\n' "$1" >&2; exit 2 ;;
    esac
done

BURNIN="$BUILD_DIR/slim64fs-burnin"
MKFS="$BUILD_DIR/mkfs.slim64fs"
FUSE="$BUILD_DIR/slim64fs-fuse"
CHECK="$BUILD_DIR/slim64fs-check"
RESULTS="$ROOT/docs/crash_matrix_results.md"

for bin in "$BURNIN" "$MKFS" "$FUSE" "$CHECK"; do
    [[ -x "$bin" ]] || { printf 'missing binary: %s\n' "$bin" >&2; exit 1; }
done

mkdir -p "$MNT" "$(dirname "$RESULTS")"

WORKLOADS=(write write-large mkdir rename rename-cross unlink rmdir
           truncate-shrink truncate-grow mixed)
BARRIERS=(pre-fsync post-fsync mid-write no-fsync)

PASS_TOTAL=0
FAIL_TOTAL=0
STARTED_AT="$(date -u '+%Y-%m-%d %H:%M UTC')"

# associate arrays for table and raw output
declare -A CELL_PASS CELL_FAIL CELL_WARN_C1 CELL_WARN_C2 CELL_RAW

printf 'V8.2 crash matrix — %d iterations per cell\n' "$ITERATIONS"
printf '%-20s %-12s %-12s %-12s %-12s\n' "operation" "pre-fsync" "post-fsync" "mid-write" "no-fsync"
printf '%s\n' "------------------------------------------------------------------------"

for wl in "${WORKLOADS[@]}"; do
    for bar in "${BARRIERS[@]}"; do
        key="${wl}/${bar}"
        if [[ "$bar" == "mid-write" && "$wl" != "write-large" ]]; then
            CELL_PASS["$key"]=0
            CELL_FAIL["$key"]=-1  # -1 = N/A
            CELL_RAW["$key"]="[N/A] ${wl}/mid-write"
            continue
        fi

        cell_out="$("$BURNIN" \
            --image "$IMG" --mount "$MNT" \
            --mkfs "$MKFS" --fuse "$FUSE" --check "$CHECK" \
            --workload "$wl" --barrier "$bar" \
            --iterations "$ITERATIONS" 2>/dev/null)" || true

        p="$(printf '%s\n' "$cell_out" | grep -Ec '^\[PASS\]|^\[PASS:' || true)"
        f="$(printf '%s\n' "$cell_out" | grep -c '^\[FAIL'   || true)"
        w1="$(printf '%s\n' "$cell_out" | grep -c '^\[PASS:WARN_C1_RECOVERABLE_DIRTY_PRIMARY\]' || true)"
        w2="$(printf '%s\n' "$cell_out" | grep -c '^\[PASS:WARN_C2_MIDWRITE_RECOVERABLE\]' || true)"
        CELL_PASS["$key"]=$p
        CELL_FAIL["$key"]=$f
        CELL_WARN_C1["$key"]=$w1
        CELL_WARN_C2["$key"]=$w2
        CELL_RAW["$key"]="$cell_out"
        PASS_TOTAL=$(( PASS_TOTAL + p ))
        FAIL_TOTAL=$(( FAIL_TOTAL + f ))
    done

    # print summary row
    row_cols=()
    for bar in "${BARRIERS[@]}"; do
        key="${wl}/${bar}"
        f="${CELL_FAIL[$key]}"
        p="${CELL_PASS[$key]}"
        w1="${CELL_WARN_C1[$key]:-0}"
        w2="${CELL_WARN_C2[$key]:-0}"
        if (( f < 0 )); then
            row_cols+=("N/A")
        elif (( f == 0 )); then
            if (( w1 > 0 || w2 > 0 )); then
                row_cols+=("PASS+WARN ${p}/${ITERATIONS}")
            else
                row_cols+=("PASS ${p}/${ITERATIONS}")
            fi
        else
            row_cols+=("FAIL ${f}f")
        fi
    done
    printf '%-20s %-12s %-12s %-12s %-12s\n' \
        "$wl" "${row_cols[0]}" "${row_cols[1]}" "${row_cols[2]}" "${row_cols[3]}"
done

printf '\nTotal: %d passed, %d failed\n' "$PASS_TOTAL" "$FAIL_TOTAL"

# Write results markdown
{
    printf '# Slim64FS Crash Matrix Results\n\n'
    printf '> Generated: %s  \n' "$STARTED_AT"
    printf '> Iterations per cell: %d  \n' "$ITERATIONS"
    printf '> Total: %d passed, %d failed  \n\n' "$PASS_TOTAL" "$FAIL_TOTAL"

    printf '## Summary Table\n\n'
    printf '| Operation | pre-fsync | post-fsync | mid-write | no-fsync |\n'
    printf '|---|---|---|---|---|\n'
    for wl in "${WORKLOADS[@]}"; do
        cols=()
        for bar in "${BARRIERS[@]}"; do
            key="${wl}/${bar}"
            f="${CELL_FAIL[$key]}"
            p="${CELL_PASS[$key]}"
            w1="${CELL_WARN_C1[$key]:-0}"
            w2="${CELL_WARN_C2[$key]:-0}"
            if (( f < 0 )); then
                cols+=("N/A")
            elif (( f == 0 )); then
                if (( w1 > 0 || w2 > 0 )); then
                    cols+=("🟨 PASS+WARN ${p}/${ITERATIONS}")
                else
                    cols+=("✅ PASS ${p}/${ITERATIONS}")
                fi
            else
                cols+=("❌ FAIL ${f} fail")
            fi
        done
        printf '| %s | %s | %s | %s | %s |\n' \
            "$wl" "${cols[0]}" "${cols[1]}" "${cols[2]}" "${cols[3]}"
    done

    printf '\n## Warning Classes\n\n'
    printf '| Operation | Barrier | WARN_C1 | WARN_C2 |\n'
    printf '|---|---|---:|---:|\n'
    for wl in "${WORKLOADS[@]}"; do
        for bar in "${BARRIERS[@]}"; do
            key="${wl}/${bar}"
            f="${CELL_FAIL[$key]}"
            if (( f < 0 )); then
                continue
            fi
            printf '| %s | %s | %d | %d |\n' \
                "$wl" "$bar" "${CELL_WARN_C1[$key]:-0}" "${CELL_WARN_C2[$key]:-0}"
        done
    done

    printf '\n## Raw Output\n\n'
    for wl in "${WORKLOADS[@]}"; do
        for bar in "${BARRIERS[@]}"; do
            key="${wl}/${bar}"
            printf '\n### %s / %s\n\n```\n' "$wl" "$bar"
            printf '%s\n' "${CELL_RAW[$key]}"
            printf '```\n'
        done
    done
} > "$RESULTS"

printf 'Results written to: %s\n' "$RESULTS"
(( FAIL_TOTAL == 0 )) && exit 0 || exit 1
