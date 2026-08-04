---
tags: [slim64fs, v8, crash-recovery, durability]
aliases: [V8 Retrospective, Archaeology Retrospective]
---

# V8 Durability Archaeology Retrospective

## Milestone

V8 reached a truthful crash-matrix state:

- 310 PASS
- 0 FAIL
- warning classes preserved explicitly
- no observed `C3_TRUE_CORRUPTION`
- selected 100-iteration evidence archived

This is not a cosmetic green dashboard. It is a semantics-correct oracle aligned with observed recovery behavior.

## What Changed the Outcome

### 1) Harness lie discovery

The earlier mismatch signal was partly harness-induced:

- mount detection was too weak
- lazy unmount ordering could allow cleaner-than-intended persistence behavior
- kill/unmount ordering contaminated crash semantics

Corrections:

- true mount verification (`mountpoint -q`)
- strict crash ordering (`SIGKILL` first, lazy cleanup second)
- removal of post-fsync extra-mutation contamination
- pre-remount forensic snapshots

### 2) Checker lie discovery

The earlier `UNREACHABLE_BLOCK` signal was partly checker-induced:

- dirlog metadata blocks were not fully classified as reachable metadata in all relevant paths

Correction:

- checker reachability classification updated so valid dirlog metadata is treated correctly

Result:

- focused post-fsync write/mkdir paths now validate cleanly

## Durability Boundary Clarification

The key architectural correction is semantic, not cosmetic:

- **Option A durability is checkpoint/recovery visibility semantics**
- **Option A is not “no dirty primary bytes before fsync”**

So pre/no-fsync dirty primary bytes may exist and still be valid under Option A if:

- remount-visible namespace rolls back correctly
- shadow/checkpoint state is valid
- recovery is coherent and deterministic
- no user-visible half-state leaks

## Warning Taxonomy Rationale

Remaining non-clean observations were reduced to named recoverable classes:

- `C1_RECOVERABLE_DIRTY_PRIMARY`
- `C2_MIDWRITE_RECOVERABLE`

Both are archaeology classes, not corruption classes, when recovery invariants hold.

`C3_TRUE_CORRUPTION` remained unobserved in this milestone.

Warnings remain visible in reports by design. They are not hidden and not silently reclassified as clean PASS.

## Oracle Philosophy Going Forward

PASS is now tied to durability truth:

- post-fsync durability/visibility guarantees must hold strictly
- remount/replay must be coherent and deterministic
- checker must pass after recovery
- no user-visible half-state

FAIL remains reserved for genuine durability or consistency violations, including:

- post-fsync loss
- remount failure
- checker failure after recovery
- true corruption
- nondeterministic replay outcomes

## Why This Matters

V8 transformed the matrix from a binary crash harness into a **durability semantics microscope**.

It now distinguishes:

- recoverable dirty-byte archaeology
- from true corruption

That distinction is foundational for all controlled expansion work in subsequent phases.

---

## See Also
- [[durability_semantics_classification_v8|Semantics Classification]] — the analysis this retrospective summarizes
- [[crash_matrix_results|Crash Matrix]] — the matrix results that prompted this retrospective
- [[v8_1_replay_determinism_frontier|Replay Determinism]] — the fsx work that followed
- [[recovery_model|Recovery Model]] — the recovery model this work informed
