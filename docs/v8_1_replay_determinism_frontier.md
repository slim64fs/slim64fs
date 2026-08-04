---
tags: [slim64fs, v8, crash-recovery, evidence]
aliases: [V8.1 Replay Determinism, fsx Determinism, Replay Frontier]
---

# V8.1 Replay Determinism Frontier (fsx-first)

## Purpose

Controlled expansion after V8 oracle correction, prioritizing replay truth over chaos volume.

Primary questions:

- Is interrupted fsx mutation history replayed coherently?
- Are repeated remount outcomes deterministic?
- Is file-size state stable across remounts?
- Do post-fsync expectations remain strict?

## Driver

- Script: `tools/run_fsx_v8_1_replay.sh`
- Modes:
  - `mid-crash`: crash during fsx run (recovery archaeology + replay determinism)
  - `post-fsync`: complete fsx run, force sync boundary, then crash (strict persistence checks)

## Invariants

- Recoverable dirty primary archaeology is visible and explicitly classified as warning.
- Warning classes are not corruption classes.
- Hard fail conditions remain strict:
  - remount failure
  - `slim64fs-check` hard failure indicators (`[CORRUPT]`, `[UNREACHABLE]`, check fail)
  - nondeterministic repeated-remount manifests
  - file-size divergence across repeated remounts
  - post-fsync workload failure

## Determinism Method

For each seed:

1. Run fsx and crash at selected mode boundary.
2. Capture pre-remount forensic dump/check snapshots.
3. Perform repeated remounts (default 3).
4. Capture per-remount namespace+content manifests.
5. Compare manifests for deterministic replay.
6. Compare file sizes across remounts.

## Output

Per-run artifacts are written under:

- `logs/fsx_v8_1_<timestamp>/`

Summary file:

- `logs/fsx_v8_1_<timestamp>/summary.txt`

## Example

```bash
tools/run_fsx_v8_1_replay.sh --mode mid-crash --ops 4000 --seeds "7 42 99" --remounts 3 --crash-delay-ms 250
```

Then stricter persistence boundary check:

```bash
tools/run_fsx_v8_1_replay.sh --mode post-fsync --ops 4000 --seeds "7 42 99" --remounts 3
```

## Logged Milestones

### 2026-05-15 — Post-fsync hardening (strict)

- Commit: `bd05302`
- Run: `post-fsync`, `ops=12000`, `seeds="7 42 99 123 777"`, `remounts=5`
- Result: `5 PASS / 0 FAIL`
- Evidence: `logs/fsx_v8_1_20260515-034710/`
- Key checks:
  - no checker hard failures (`[CORRUPT]`, `[UNREACHABLE]`, `[FAIL]`)
  - no post-fsync warning-class escalation
  - no manifest-hash drift
  - no file-size drift

### 2026-05-15 — Moderate deterministic widening (strict)

- Commit: `2ef716c`
- Run: `post-fsync`, `ops=12000`, `seeds=1..25`, `remounts=5`
- Result: `25 PASS / 0 FAIL`
- Evidence: `logs/fsx_v8_1_20260515-034941/`
- Metrics:
  - unique manifest hash count: `1` per seed (`25/25`)
  - repeated-remount determinism: pass (`25/25`)
  - namespace stability: no manifest divergence
  - file-size stability: no remount drift
  - checker cleanliness: no corruption/unreachable signals
  - post-fsync strictness: no warning-class presence

### 2026-05-15 — Mid-crash remount-open EIO triage (seeds 9/13 then 6/18/19)

- Initial run:
  - mode=`mid-crash`, ops=`12000`, seeds=`1..25`, remounts=`5`, crash-delay-ms=`250`
  - result: `23 PASS / 2 FAIL` (seeds `9`, `13`)
  - failure signature: `s64_fs_open: Input/output error` at first remount
  - evidence: `logs/fsx_v8_1_20260515-035340/`
- Triage instrumentation:
  - `S64_OPEN_DEBUG` tracing added in `s64_fs_open`/recovery path
  - failure image preservation on harness fail (`image_after_failure.img`)
- Root cause class:
  - **real recovery-open bug**: commit-slot choice could point to CRC-valid commit metadata whose expected CRC tuple matched neither primary nor shadow; previous code then hard-failed open.
  - additional captured failures (seeds `6`, `18`, `19` in a subsequent full run) showed both commit slots mismatching while active and shadow were mutually coherent.
- Recovery fixes:
  - commit-slot fallback: if preferred slot fails recovery, try alternate valid slot
  - coherent active/shadow fallback: if both slots fail but active and shadow CRCs match each other, accept as mountable coherent state
- Validation:
  - captured failure images from seeds `6/18/19` became mountable with debug trace showing coherent active==shadow fallback
  - rerun gate with same parameters:
    - `logs/fsx_v8_1_20260515-040111/`
    - result: `25 PASS / 0 FAIL`
    - `C2` count: `16`
    - checker hard-fail markers after remount: none
    - no manifest hash drift (`unique_hashes=1` per seed)

---

## See Also
- [[v8_archaeology_retrospective|V8 Retrospective]] — retrospective that followed this work
- [[recovery_model|Recovery Model]] — the recovery model this work validated
- [[crash_matrix_results|Crash Matrix]] — crash matrix evidence that preceded this work
