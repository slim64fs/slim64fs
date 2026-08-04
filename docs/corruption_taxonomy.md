---
tags: [slim64fs, v8, crash-recovery, durability, evidence]
aliases: [Corruption Taxonomy, V8 Taxonomy]
---

# Slim64FS Corruption Taxonomy (V8.5)

Last updated: 2026-05-14

This taxonomy classifies crash and durability outcomes in V8 evidence runs.

## Categories

1. `semantic_mismatch`
- Definition: observed post-crash behavior differs from written durability contract, while metadata remains structurally coherent.
- V8 examples:
  - `write/pre-fsync` survives although contract expects rollback.
  - `mkdir/no-fsync` survives although contract expects rollback.

2. `metadata_corruption`
- Definition: on-disk metadata integrity checks fail.
- Evidence signature:
  - `BAD_BITMAP_CRC`
  - `BAD_INODE_TABLE_CRC`

3. `orphan_leak`
- Definition: allocation bitmap marks blocks in-use that are not reachable from live inode graph.
- Evidence signature:
  - `UNREACHABLE_BLOCK`

4. `durability_lie`
- Definition: contract claims durability, but operation is lost after crash/remount.
- V8 status: not observed in current 10-iteration matrix post-fsync cells.

5. `replay_ambiguity`
- Definition: same image leads to non-deterministic replay outcome.
- V8 status: not established in current matrix evidence.

6. `survivable_degradation`
- Definition: reduced behavior/support without structural corruption (for example unsupported semantics, explicit NOTRUN).
- V8 example:
  - directory-handle identity gap tracked in `generic/035` limitation.

## Severity Levels

- `CRITICAL`: metadata corruption or unrecoverable mount failure.
- `HIGH`: deterministic orphan growth/leak or repeated corruption indicators.
- `MEDIUM`: semantic mismatch that requires contract rewrite or implementation change.
- `LOW`: explicitly documented unsupported semantics.

## Triage Policy

- `metadata_corruption` and `orphan_leak` block V8 closeout.
- `semantic_mismatch` blocks V8 closeout unless contract is revised to match behavior.
- `survivable_degradation` may be carried forward only if documented in `known_limitations.md` with explicit scope.

## Current V8 Mapping

- Matrix mismatches (`write`, `write-large`, `mkdir` pre/no-fsync): `semantic_mismatch` (MEDIUM/HIGH, contract blocker).
- fsstress crash-check findings (when reproducible with xfstests installed):
  - `BAD_BITMAP_CRC`, `BAD_INODE_TABLE_CRC`: `metadata_corruption` (CRITICAL).
  - `UNREACHABLE_BLOCK`: `orphan_leak` (HIGH).

---

## See Also
- [[crash_matrix_results|Crash Matrix]] — evidence this taxonomy is applied to
- [[durability_semantics_classification_v8|Semantics Classification]] — C1/C2/C3 detailed classification
- [[recovery_model|Recovery Model]] — how each class is handled on remount
- [[known_limitations|Known Limitations]] — corruption classes that are explicitly tolerated
