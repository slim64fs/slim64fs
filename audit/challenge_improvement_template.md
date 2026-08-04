# Slim64FS Challenge Improvement Template

Use this template to submit a **single subsystem hardening proposal** for Slim64FS.  
Goal: compare proposals from different models/engineers using the same rubric.

## Rules

- Pick **one** subsystem only (examples: `rename+dirlog`, `truncate/extent write path`, `fsync/checkpoint boundary`, `orphan lifecycle`)
- No vague claims. Every claim must map to code evidence and/or test evidence.
- Prefer minimal, surgical changes over broad rewrites.
- If no bug is proven, proposal can be “no change” with added tests/invariants.
- Proposal is incomplete without acceptance criteria and failure modes.

---

## 1) Submission Metadata

- Author/Model:
- Date (UTC):
- Subsystem:
- Branch/Commit tested:
- Scope type: `bug fix` | `hardening` | `test-only` | `refactor`

## 2) Problem Statement

- Current behavior summary (2-5 lines):
- Why this matters (correctness/perf/maintainability):
- Repro status: `reproduced` | `not reproduced` | `theoretical`

## 3) Evidence (Required)

### 3.1 Source Evidence
- File/line references (absolute or repo-relative):
- Key functions touched (names only):

### 3.2 Runtime/Test Evidence
- Existing failing/weak tests (if any):
- Logs proving issue (path + excerpt):
- If theoretical, state exactly what is missing to reproduce.

## 4) Invariants and Contract

Define the subsystem contract in explicit invariants.

- Invariant A:
- Invariant B:
- Invariant C:

For each invariant:
- Precondition:
- Operation boundary:
- Postcondition:
- Crash/recovery expectation:

## 5) Proposed Change (Decision-Complete)

- Design summary (short):
- Why this design over alternatives:
- Data flow before vs after:
- Exact behavior changes:

### 5.1 API/Interface Impact
- Public/API changes:
- On-disk format changes:
- Backward compatibility impact:

### 5.2 Implementation Plan
List concrete edit steps in order.

1. 
2. 
3. 

## 6) Risk Analysis

- New failure modes introduced:
- Tradeoffs accepted:
- Rollback plan if regression appears:

## 7) Test Plan (Required)

### 7.1 Unit/Integration
- New tests to add:
- Existing tests expected to change:

### 7.2 Crash/Recovery Cases
At least 3 crash-window cases (if subsystem is durability related):
1. 
2. 
3. 

### 7.3 Validation Commands
Provide exact commands and expected outcomes.

```bash
make clang WERROR=1
make valgrind
make verify
make xfstests
```

Add subsystem-specific commands:

```bash
# your extra commands here
```

## 8) Acceptance Criteria (Pass/Fail)

- [ ] Criterion 1 (binary, objective)
- [ ] Criterion 2 (binary, objective)
- [ ] Criterion 3 (binary, objective)

Must include:
- correctness criterion,
- recovery criterion,
- non-regression criterion.

## 9) Output Artifacts

List all artifacts this challenge submission must produce:

- Patch/diff:
- Test logs:
- Repro logs:
- Notes/doc updates:

## 10) Confidence and Open Questions

- Confidence (0-100%):
- What would most likely break this proposal:
- Open questions requiring maintainer decision:

---

# Reviewer Scorecard (Maintainer Use)

Score each section 0-5.

- Problem clarity:
- Evidence quality:
- Invariant quality:
- Design quality:
- Test rigor:
- Regression safety:
- Maintainability impact:

Total: `/35`

## Reviewer Verdict

- `ACCEPT`
- `REVISE`
- `REJECT`

Reason (short):

## Optional tie-breaker (multi-model submissions)

If two submissions both pass:
1. Fewer lines changed wins.
2. Stronger crash-window coverage wins.
3. Lower long-term complexity wins.
