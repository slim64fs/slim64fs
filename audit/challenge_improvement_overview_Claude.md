# Slim64FS Challenge Improvement Template

Use this template to submit a **single subsystem hardening proposal** for Slim64FS.  
Goal: compare proposals from different models/engineers using the same rubric.

---

## 1) Submission Metadata

- **Author/Model:** Claude Sonnet 4.6 (Anthropic)
- **Date (UTC):** 2026-05-27
- **Subsystem:** `rename+dirlog` — cross-directory rename flush ordering
- **Branch/Commit tested:** `499e5cb` (Before Grok Audit)
- **Scope type:** `bug fix`

---

## 2) Problem Statement

**Current behavior summary:**  
For cross-directory renames, `s64_vfs_rename_disk` flushes the destination parent
(`to_parent`) before flushing the source parent (`from_parent`). The dirlog records a
RENAME_FROM in from_parent's log and a RENAME_TO in to_parent's log, keyed by independent
per-directory sequence counters. During recovery in `s64_vfs_load_from_fs`, each directory
is replayed with its own isolated `s64_dirlog_replay_ctx`, so the RENAME_TO record in
to_parent's context finds no matching RENAME_FROM and is silently ignored. If a crash occurs
after to_parent is flushed to disk but before from_parent is flushed, the on-disk state has
the file visible in both directories simultaneously. Recovery does not resolve this: both
the on-disk from_parent entry and the on-disk to_parent entry survive, and the dirlog replay
leaves them both intact.

**Why this matters:**  
A file appearing in two directories is a namespace invariant violation. It cannot be resolved
by the orphan sweep (which looks for unreferenced inodes) and is not self-healing. It requires
an explicit fsck pass to detect. The window is narrow but structurally guaranteed to exist
for every cross-directory rename.

**Repro status:** `theoretical` — the failure mode is statically derivable from the code
path; no crash-injection harness has been run against this specific window yet.

---

## 3) Evidence

### 3.1 Source Evidence

**Flush ordering (current — wrong):**

`src/s64_vfs.c:2725–2728` — comment describes the ordering:
```c
/* Cross-directory ordering:
 * 1) stage new destination entry and flush destination parent
 * 2) remove old source entry and flush source parent
 */
```

Non-overwrite cross-dir path (`src/s64_vfs.c:2795–2808`):
```c
if (s64_upsert_child_sorted(to_parent, ...)) goto rename_rollback;   // add to dest
mark_dir_dirty(vfs, to_parent);
if (maybe_flush_dir(vfs, fs, to_parent) != 0) goto rename_rollback;  // flush dest FIRST
if (s64_remove_child_index(from_parent, from_idx) != 0) ...          // remove from source
mark_dir_dirty(vfs, from_parent);
if (maybe_flush_dir(vfs, fs, from_parent) != 0) goto rename_rollback; // flush source SECOND
```

Overwrite cross-dir path (`src/s64_vfs.c:2731–2745`): same ordering — to_parent flushed
before from_parent.

**Dirlog seq counter split (`src/s64_vfs.c:2652–2657`):**
```c
uint64_t from_seq = s64_dirlog_next_seq(vfs, from_parent);
// RENAME_FROM appended to from_parent's dirlog with from_seq
uint64_t to_seq = (to_parent == from_parent) ? from_seq : s64_dirlog_next_seq(vfs, to_parent);
// RENAME_TO appended to to_parent's dirlog with independent to_seq
```

For cross-directory: `to_seq` is drawn from to_parent's counter, not from_parent's. The two
seq numbers are unrelated.

**Per-directory isolated replay (`src/s64_vfs.c:3301–3307`):**
```c
s64_dirlog_replay_ctx replay;
// ... initialized fresh for each directory ...
int replay_rc = s64_dirlog_replay_dir(fs, &din, ino,
                    s64_dirlog_replay_cb_apply, &replay, &max_seq);
```

RENAME_TO in to_parent's context calls `pending_find(ctx, to_seq)` → empty pending table →
`if (p < 0) return 0;` (src/s64_vfs.c:1213) — silently ignored.

### 3.2 Runtime/Test Evidence

No existing test exercises cross-directory rename crash recovery in the current suite.
`tools/run_v9_ci.sh` covers build, format sanity, Jay gate (tmpfs, same-directory ops),
and Chris gate (drop simulation), but does not inject crashes specifically at the
between-flushes window for cross-directory rename.

To reproduce: mount image, initiate `mv file dir_a/ dir_b/`, kill -9 the FUSE process
immediately after `maybe_flush_dir(to_parent)` returns but before
`maybe_flush_dir(from_parent)` is called, then remount and verify namespace.

---

## 4) Invariants and Contract

**Invariant A:** Every inode with non-zero `links` appears in exactly one directory's
namespace at any point in time (no duplicates, no two parents for a regular file or symlink).

- Precondition: inode exists with `links >= 1`
- Operation boundary: cross-directory rename flush sequence
- Postcondition: inode appears only in to_parent's namespace; from_parent has no entry
- Crash/recovery expectation: inode appears in exactly one directory, OR in no directory
  (orphan) — never in both

**Invariant B:** A failed or interrupted rename leaves the filesystem in a state that
recovery (`s64_vfs_load_from_fs`) can reconstruct without namespace duplication.

- Precondition: crash at any point in the rename flush sequence
- Operation boundary: between first and second directory flush
- Postcondition: recovery produces a consistent namespace (no duplicates)
- Crash/recovery expectation: if crash occurs before rename completes, file is at source
  OR is an orphan — never simultaneously at source and destination

**Invariant C:** The orphan sweep in `s64_vfs_load_from_fs` is sufficient to recover any
inode left parentless by an interrupted rename.

- Precondition: inode's `links > 0` but no directory dirent points to it
- Operation boundary: load_from_fs orphan detection pass (`src/s64_vfs.c:3350–3372`)
- Postcondition: orphan is reported, inode data is preserved, inode appears in
  `/lost+found` or equivalent deferred reclaim
- Crash/recovery expectation: orphan is detectable and non-silent

---

## 5) Proposed Change

**Design summary:**  
Reverse the flush ordering for all cross-directory rename paths from "add-to-destination
first" to "remove-from-source first." This converts the crash failure mode from a
namespace duplicate (Invariant A violation, undetectable at runtime) to an orphan
(Invariant C violation, detectable and recoverable by the existing orphan sweep).

**Why this design over alternatives:**

- *Alternative: global shared pending table in replay.* Would require the dirlog record
  format to carry partner directory ino so sequences from different counters can be
  correlated globally. Format change, larger scope.
- *Alternative: truncate dirlog after each directory flush.* Reduces stale record noise
  but does not fix the root ordering problem — the duplicate still exists on disk regardless
  of what the dirlog says.
- *This proposal: ordering reversal.* Zero format change. Zero new APIs. The rollback
  path (`rename_rollback` + snapshots) already handles failure of either flush in either
  order. The only behavioral change is which failure mode a mid-crash produces: orphan
  (safe) instead of duplicate (unsafe).

**Data flow before vs after:**

```
BEFORE (current):
  RAM: upsert to_parent → flush to_parent → remove from_parent → flush from_parent
  Crash window: after to_parent flush → file in BOTH dirs on disk

AFTER (proposed):
  RAM: remove from_parent → flush from_parent → upsert to_parent → flush to_parent
  Crash window: after from_parent flush → file in NEITHER dir on disk (orphan)
```

**Exact behavior changes:**
- For a crash between the two flushes, file moves from "visible in both directories" to
  "visible in neither directory (orphan)."
- `s64_vfs_load_from_fs` orphan sweep already handles the orphan case.
- No change to same-directory rename (unaffected path).
- No change to any on-disk format.
- No change to checkpoint or dirlog record structure.

### 5.1 API/Interface Impact

- Public/API changes: none
- On-disk format changes: none
- Backward compatibility impact: none — this is a pure runtime ordering change

### 5.2 Implementation Plan

1. **Non-overwrite cross-dir path** (`src/s64_vfs.c:2795–2815`):  
   Move the `s64_remove_child_index` + `mark_dir_dirty(from_parent)` +
   `maybe_flush_dir(from_parent)` block to before the `s64_upsert_child_sorted(to_parent)`
   + `maybe_flush_dir(to_parent)` block. Update `child->parent = to_parent` to after the
   to_parent flush.

2. **Overwrite cross-dir path** (`src/s64_vfs.c:2731–2745`):  
   Same reorder: remove + flush from_parent first, then upsert + flush to_parent.
   Target inode cleanup (links decrement, inode zero) moves to after to_parent flush, since
   the target entry is still visible at to_parent until step 2 commits.

3. **Update ordering comment** (`src/s64_vfs.c:2725–2728`):  
   Change comment to reflect new order:
   ```
   /* Cross-directory ordering:
    * 1) remove source entry and flush source parent  (orphan-safe on crash)
    * 2) stage destination entry and flush destination parent
    * 3) cleanup overwritten target inode, if any
    */
   ```

---

## 6) Risk Analysis

**New failure modes introduced:**  
A crash between the two flushes now leaves the file as an orphan (no directory parent).
The orphan sweep in `s64_vfs_load_from_fs` will detect this as an unreferenced inode and
log it. This is the intended behavior — an orphan is recoverable; a duplicate is not.

**Tradeoffs accepted:**  
A user performing a cross-directory rename who hits a crash at exactly the right moment
will find the file missing from both source and destination after recovery, rather than
finding it at the source (which the old "add-first" ordering also failed to guarantee).
In both cases the file data is intact on disk; only the directory entry is missing.

**Rollback plan if regression appears:**  
Revert the two code blocks to their original order. The change is a pure swap with no
new state, so revert is mechanical.

---

## 7) Test Plan

### 7.1 Unit/Integration

New test to add in `baby_xfstests` or a dedicated crash harness:  
- `test_cross_dir_rename_crash_preflush`: cross-dir rename, kill between dirlog append and
  first flush → expect file at source after recovery.
- `test_cross_dir_rename_crash_midflush_after_src`: cross-dir rename, kill after
  from_parent flush (source gone), before to_parent flush → expect orphan after recovery,
  NOT duplicate.
- `test_cross_dir_rename_crash_midflush_after_dst` (currently the dangerous window):
  kill after to_parent flush, before from_parent flush → with this fix, this state cannot
  occur (the new ordering makes to_parent the second flush).

Existing tests expected to change: none — no existing test covers this crash window.

### 7.2 Crash/Recovery Cases

1. **Crash before any action:** rename syscall arrives, process killed before dirlog append.
   Expected: file at source. No dirlog entries. Recovery loads on-disk state unchanged.

2. **Crash after from_parent flushed (new ordering — step 1 done, step 2 not):**
   from_parent no longer has the old entry. to_parent still has its pre-rename state.
   Expected: file is orphan after recovery. Orphan sweep reports it. File data intact.

3. **Crash after both flushes complete:**
   from_parent: no old entry. to_parent: has new entry.
   Expected: rename fully committed. Dirlogs are stale but replay ignores them (no action).
   File appears at destination only.

### 7.3 Validation Commands

```bash
./tools/build_phase9.sh
./tools/run_phase9_smoke.sh
./tools/run_v9_ci.sh
```

Subsystem-specific crash test (manual, pending harness):
```bash
# Mount image, run cross-dir rename, kill -9 FUSE at controlled points,
# remount, verify namespace with ls + stat, verify no inode appears in two dirs.
# Check for orphan in recovery log: grep "orphan" /tmp/slim64fs-fuse.log
```

---

## 8) Acceptance Criteria

- [ ] `./tools/build_phase9.sh` compiles clean with `-Wall -Wextra`
- [ ] `./tools/run_phase9_smoke.sh` passes without regression
- [ ] `./tools/run_v9_ci.sh` passes without regression
- [ ] After simulated crash at new step-1-complete / step-2-incomplete point: no inode
      appears in both from_parent and to_parent namespace (the old window is eliminated)
- [ ] After simulated crash at new step-1-complete / step-2-incomplete point: file is
      recoverable as an orphan (file data intact, inode allocated, dirlog sweep finds it)
- [ ] Same-directory renames are unaffected (code path unchanged)

---

## 9) Output Artifacts

- Patch/diff: targeted edit to `src/s64_vfs.c` (two cross-dir rename blocks, one comment)
- Test logs: `./tools/run_v9_ci.sh` output before and after
- Repro logs: crash-injection test output showing orphan log line in recovery
- Notes/doc updates: update ordering comment in source; optionally note in
  `docs/known_limitations.md` that the orphan-after-crash-mid-cross-dir-rename case
  is expected and recoverable

---

## 10) Confidence and Open Questions

- **Confidence:** 82%

- **What would most likely break this proposal:**  
  The overwrite cross-dir path (step 2) has additional complexity — the target inode
  cleanup (links decrement, block free, inode zero) currently happens after both directory
  flushes. With the new ordering, the target entry is still live at to_parent while we
  flush from_parent first. If a crash occurs between the two flushes (source flushed,
  destination not flushed), the target is still present at to_parent. This is safe — the
  target was never replaced — but the target inode cleanup timing must be verified to
  not reference to_parent state that hasn't been committed yet.

- **Open questions requiring maintainer decision:**  
  1. Should an orphan created by a crash mid-cross-dir-rename be surfaced to the user
     (log message on mount) or silently reclaimed into the free inode pool? Current
     orphan sweep logs but defers reclaim.  
  2. Is the 82% confidence sufficient to proceed without a crash-injection repro first,
     or should a repro harness be built before committing the ordering change?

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
