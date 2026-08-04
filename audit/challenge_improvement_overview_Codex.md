# Challenge Improvement Overview — Codex

## 1) Submission Metadata

- **Author/Model**: Codex (GPT-5)
- **Date (UTC)**: 2026-05-28
- **Subsystem**: `hot-path observability overhead` (FUSE callback logging + caller identity lookup)
- **Branch/Commit tested**: working tree on 2026-05-28 (local)
- **Scope type**: `hardening`

## 2) Problem Statement

Current behavior: high-frequency operations (`readdir`, `unlink`, `rmdir`, `rename`) collect caller metadata via `/proc/<pid>/comm` and emit verbose `fprintf` traces in callback paths by default. This adds avoidable syscall/file I/O overhead and creates log-volume risk during stress tests.

Why this matters: this degrades throughput and obscures signal in forensic logs, while not contributing to correctness in normal runs.

Repro status: `reproduced` (direct source behavior + observed very large logs during xfstests and gate runs).

## 3) Evidence (Required)

### 3.1 Source Evidence
- `src/slim64_fuse.c:51-69` — `s64_get_caller_info()` opens `/proc/<pid>/comm` each call.
- `src/slim64_fuse.c:195-209` — `readdir` always calls caller-info helper.
- `src/slim64_fuse.c` unlink/rmdir/rename callbacks emit unconditional `fprintf` per op.
- `src/s64_vfs.c` contains many debug emits in mutation paths (detach/upsert diagnostics).

### 3.2 Runtime/Test Evidence
- Recent `make test-full` forensic runs produced massive output growth during xfstests/gates, including repeated per-op traces.
- No evidence this verbosity is needed for pass/fail in standard CI paths.

## 4) Invariants and Contract

- **Invariant A**: Default runtime behavior should prioritize correctness + predictable performance, not verbose tracing.
- **Invariant B**: Debug observability must remain available with explicit opt-in.
- **Invariant C**: Turning debug output off must not change filesystem semantics or return codes.

For each:
- **Precondition**: Filesystem mounted in normal mode.
- **Operation boundary**: Any FUSE callback invocation.
- **Postcondition**: Same functional outcome; reduced logging/metadata overhead when debug disabled.
- **Crash/recovery expectation**: No change to recovery semantics; only observability path changes.

## 5) Proposed Change (Decision-Complete)

Design summary: introduce a runtime-controlled debug level and guard hot-path logging/caller-info collection behind it, defaulting to off.

Why this design:
- Zero on-disk impact.
- Minimal blast radius (front-end logging paths only).
- Immediate throughput/log-hygiene win.
- Keeps full traces available when debugging edge cases.

Data flow before vs after:
- Before: callbacks always gather caller identity and print traces.
- After: callbacks do so only when `S64_DEBUG_OPS=1` (or equivalent) is enabled.

### 5.1 API/Interface Impact
- Public/API changes: None.
- On-disk format changes: None.
- Backward compatibility impact: None.

### 5.2 Implementation Plan

1. Add a process-level debug flag initialized at mount (`s64_init`) from env var (default `0`).
2. Wrap per-op `fprintf` in `if (debug_ops)` guards.
3. Wrap `s64_get_caller_info()` calls in same guard, with fixed placeholder `"-"` when disabled.
4. Keep existing checkpoint/durability logs unchanged unless explicitly classified as hot-path noise.
5. Add short docs note: how to enable verbose op tracing for forensic sessions.

## 6) Risk Analysis

- New failure modes: reduced default forensic detail if users forget to enable debug flag.
- Tradeoffs accepted: lower default observability in exchange for better performance/log hygiene.
- Rollback plan: revert guards (small, isolated changes).

## 7) Test Plan (Required)

### 7.1 Unit/Integration
- Existing unit tests unchanged.
- Add a lightweight smoke check that mount+basic ops function with debug off/on.

### 7.2 Crash/Recovery Cases
Not durability-path changes; crash semantics should remain identical. Validate by existing suites with debug off/on parity.

### 7.3 Validation Commands
```bash
make clang WERROR=1
make valgrind
make verify
make xfstests
```

Additional:
```bash
# default (quiet ops)
make test-xfstests

# verbose forensic mode
S64_DEBUG_OPS=1 make test-xfstests
```

Expected: same pass/fail outcomes; verbose mode produces op traces, default mode does not.

## 8) Acceptance Criteria (Pass/Fail)

- [ ] With debug flag unset, per-op caller traces are absent from normal runs.
- [ ] With debug flag enabled, current caller/op traces reappear.
- [ ] `make clang WERROR=1`, `make valgrind`, `make verify` retain prior pass status.
- [ ] No behavior delta in xfstests result classification (PASS/FAIL/NOTRUN), only log verbosity delta.

## 9) Output Artifacts

- Patch/diff in `src/slim64_fuse.c` (and optional small doc note).
- Before/after log snippets from xfstests run showing verbosity reduction.
- Validation command outputs (or summarized pass/fail records).

## 10) Confidence and Open Questions

- **Confidence**: 95%
- Most likely break risk: accidentally gating a log used by an external parser script (if any).
- Open questions:
  - Should `src/s64_vfs.c` debug prints be gated in same pass, or phase this in after FUSE-level gating?
  - Preferred env var name: `S64_DEBUG_OPS` vs `S64_TRACE_CALLERS`.

---

## Why This Challenge Choice

This proposal intentionally targets a high-confidence, low-risk hardening win first:
- no format change,
- no recovery-logic rewrite,
- immediate signal/noise and performance improvement,
- clears runway for deeper durability work with cleaner logs.
