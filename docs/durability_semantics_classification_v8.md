---
tags: [slim64fs, v8, crash-recovery, durability, evidence]
aliases: [Durability Semantics Classification, V8 Archaeology Pass, C1 C2 Classification]
---

# V8 Durability Semantics Classification (Archaeology Pass)

Last updated: 2026-05-15
Source matrix: `docs/crash_matrix_results.md` (140 pass / 170 fail)

## Core distinction confirmed

- **User-visible truth after remount:** rollback for all currently failing cells.
- **On-disk archaeology pre-remount:** dirty primary metadata and replayable dirlog/inode artifacts exist.

So current failures are mostly not "corruption truth" failures; they are **classification/oracle failures** where recoverable archaeology is treated as hard fail.

## Semantic classes

- `C1_RECOVERABLE_DIRTY_PRIMARY`
  - Signature: `DIRTY_BITMAP` + `DIRTY_INODE_TABLE` with valid shadow CRCs.
  - Meaning: crash hit between mutation and next clean promotion; state is recoverable at mount.
  - User-visible post-remount: rollback (baseline namespace truth preserved).
  - Current matrix classification: `FAIL:corrupt` (too strict for this class).

- `C2_MIDWRITE_RECOVERABLE`
  - Scope: `write-large/mid-write`.
  - Signature currently matches C1 in this run (recoverable dirty-primary warnings), not hard corruption.
  - User-visible post-remount: rollback in this probe set.
  - Contract implication: mid-write expectation should be framed as recovery-visible semantics, not raw-byte persistence.

- `C3_TRUE_CORRUPTION`
  - Signature: checker `CORRUPT` or `UNREACHABLE` after corrected harness/checker.
  - Status in this focused failing-cell pass: **not observed** in pre-remount forensic checks.

## Failing-cell table (all 17 failing cells)

| Operation | Barrier | Matrix expected | Pre-remount dirty structures observed | Remount visibility observed | `slim64fs-check` pre-remount | Namespace truth survived? | Failure class |
|---|---|---|---|---|---|---|---|
| write | pre-fsync | rollback | inode3 regular `size=64`, dirlog CREATE `workfile`, bitmap dirty-primary/shadow-valid | `workfile` absent | WARNINGS (`DIRTY_BITMAP`, `DIRTY_INODE_TABLE`) | Yes | semantic mismatch / oracle mismatch (`C1`) |
| write | no-fsync | rollback | same as above | `workfile` absent | WARNINGS | Yes | semantic mismatch / oracle mismatch (`C1`) |
| write-large | pre-fsync | rollback | inode3 regular `size=32768`, dirlog CREATE `workfile`, dirty-primary/shadow-valid | `workfile` absent | WARNINGS | Yes | semantic mismatch / oracle mismatch (`C1`) |
| write-large | mid-write | data-gap-only acceptable | inode3 regular `size=16384`, dirlog CREATE `workfile`, dirty-primary/shadow-valid | `workfile` absent | WARNINGS | Yes | replay/contract classification mismatch (`C2`) |
| write-large | no-fsync | rollback | inode3 regular `size=32768`, dirlog CREATE `workfile`, dirty-primary/shadow-valid | `workfile` absent | WARNINGS | Yes | semantic mismatch / oracle mismatch (`C1`) |
| mkdir | pre-fsync | rollback | inode3 dir `workdir`, root links incremented, dirlog CREATE `workdir`, dirty-primary/shadow-valid | `workdir` absent | WARNINGS | Yes | semantic mismatch / oracle mismatch (`C1`) |
| mkdir | no-fsync | rollback | same as above | `workdir` absent | WARNINGS | Yes | semantic mismatch / oracle mismatch (`C1`) |
| rename | pre-fsync | rollback | inode3 file present, dirlog CREATE `rename_src` + RENAME_FROM/TO, dirty-primary/shadow-valid | `rename_src`/`rename_dst` absent | WARNINGS | Yes | semantic mismatch / oracle mismatch (`C1`) |
| rename | no-fsync | rollback | same as above | `rename_src`/`rename_dst` absent | WARNINGS | Yes | semantic mismatch / oracle mismatch (`C1`) |
| rename-cross | pre-fsync | rollback | inode3 `crossdir`, inode4 file, dirlog CREATE+RENAME_FROM, dirty-primary/shadow-valid | `crossdir` absent | WARNINGS | Yes | semantic mismatch / oracle mismatch (`C1`) |
| rename-cross | no-fsync | rollback | same as above | `crossdir` absent | WARNINGS | Yes | semantic mismatch / oracle mismatch (`C1`) |
| truncate-shrink | pre-fsync | rollback | inode3 file `size=4096`, dirlog CREATE `workfile`, dirty-primary/shadow-valid | `workfile` absent | WARNINGS | Yes | semantic mismatch / oracle mismatch (`C1`) |
| truncate-shrink | no-fsync | rollback | same as above | `workfile` absent | WARNINGS | Yes | semantic mismatch / oracle mismatch (`C1`) |
| truncate-grow | pre-fsync | rollback | inode3 file `size=32768`, dirlog CREATE `workfile`, dirty-primary/shadow-valid | `workfile` absent | WARNINGS | Yes | semantic mismatch / oracle mismatch (`C1`) |
| truncate-grow | no-fsync | rollback | same as above | `workfile` absent | WARNINGS | Yes | semantic mismatch / oracle mismatch (`C1`) |
| mixed | pre-fsync | rollback | inode3 file + inode4 dir, dirlog CREATE/RENAME records, dirty-primary/shadow-valid | `workfile/workdir/rename_dst` absent | WARNINGS | Yes | semantic mismatch / oracle mismatch (`C1`) |
| mixed | no-fsync | rollback | same as above | `workfile/workdir/rename_dst` absent | WARNINGS | Yes | semantic mismatch / oracle mismatch (`C1`) |

## Reduction result

The 170 matrix fails collapse to a small set:

- `C1_RECOVERABLE_DIRTY_PRIMARY`: **160 fails** (all pre-fsync/no-fsync failing cells)
- `C2_MIDWRITE_RECOVERABLE`: **10 fails** (`write-large/mid-write`)
- `C3_TRUE_CORRUPTION`: **0 in this focused pass**

## Immediate interpretation

- Checkpoint/recovery visibility semantics are currently preserving namespace truth after remount for these failing cells.
- Remaining failures are dominated by how the matrix currently interprets pre-remount checker status (`WARNINGS`) and mid-write expectations, not by observed post-remount user-visible corruption.

---

## See Also
- [[crash_matrix_results|Crash Matrix]] — the raw evidence this document classifies
- [[v8_archaeology_retrospective|V8 Retrospective]] — retrospective built on this analysis
- [[corruption_taxonomy|Corruption Taxonomy]] — formal taxonomy of C1/C2/C3 classes
- [[durability_contract|Durability Contract]] — the contract being evaluated
