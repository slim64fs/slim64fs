# Slim64FS V13 — Race to Multi-Model Audit Hardening

**Status:** In progress  
**Theme:** Close the real issues surfaced by Grok, Claude, and Codex audits.  
**North star:** After any crash at the worst possible moment, the filesystem must recover to a consistent namespace with no duplicate directory entries.  
**Format version:** V9 (0x00090002) — no on-disk format changes in V13.  
**Prerequisite:** V12 closed (2026-05-25).

---

## 1. Thesis

V12 proved Slim64FS works reliably under normal operation on real hardware.

V13 asks a sharper question:

> _If the system crashes at the worst possible moment during a complex operation, can recovery (`s64_vfs_load_from_fs`) produce a consistent namespace — with no silent duplicates and no data loss?_

Three independent audits (Grok, ChatGPT/Codex, Claude) converged on two clear actionable
issues and one high-value hygiene improvement. V13 closes all three with evidence.

The methodology is test-first. No fix ships without a harness that proves the failure mode
exists and is deterministically reproducible. If the harness does not reproduce the bug,
the fix is recorded as "theoretical — not reproduced" and the harness is the deliverable.

---

## 2. V12 → V13 Progression

| Version | North Star | What was proved |
|---|---|---|
| V8 | The disk never lies | Durability contract is real |
| V9 | No surprises | Operational credibility on real hardware |
| V10 | Slim64FS means what it says | Semantic completeness, honest stubs |
| V11 | Race to XFSTests | POSIX correctness under xfstests |
| V12 | Race to Real Workload Legitimacy | Correctness on SD, USB, SSD |
| **V13** | **Crash safety hardening** | **Worst-case crash leaves recoverable state** |

---

## 3. Findings Inventory (Multi-Model Audit — 2026-05-27)

Three models reviewed the full codebase independently. The table below records their
consensus verdicts after cross-review and correction.

| # | Claim | Source | Verdict | V13 Action |
|---|---|---|---|---|
| A | Global mutex + FUSE reentrancy → deadlock | Grok | **Not current risk** — current harnesses pass `-s` (single-thread, `tools/mount_phase9.sh:12`); hard deadlock not proven even multi-threaded. Not an architectural guarantee — finer-grained locking required before removing `-s`. | Document only |
| B | `s64_fs_reconcile_bitmap` never called on mount | Grok | **Wrong** — called at `s64_vfs.c:3380` when repairs found | No action |
| C | Symlink target has no length validation | Grok | **Wrong** — validated at `s64_vfs.c:2861` | No action |
| D | Namespace / orphan / TOCTOU races | Grok | **Mitigated, not eliminated** — current `-s` single-thread harness suppresses within-callback races; does not make TOCTOU concerns categorically impossible across operation boundaries. Risk is low under current architecture but is a launcher-level mitigation, not an architectural guarantee. | No action V13 |
| E | Cross-dir rename flush ordering creates duplicate entries on crash | Claude + Grok | **Real narrow window** — statically derivable, not yet reproduced; deterministic harness required before fix | V13.1, V13.2 |
| F | Unconditional `fprintf` in unlink / rmdir / rename | All three | **Confirmed** — `slim64_fuse.c:339, 357, 376` | V13.0 |
| G | `s64_get_caller_info` in `s64_readdir` opens `/proc/<pid>/comm` per listing | Claude + Codex | **Confirmed** — `slim64_fuse.c:204` | V13.0 |
| H | Multiple path-splitting helpers with slight divergence | ChatGPT | **Stylistic** — helpers serve distinct roles; no correctness impact demonstrated | Defer |
| I | Partner-field dirlog format extension | Grok | **Good long-term idea** — format change; requires crash harness to justify; V14 candidate | No action V13 |

---

## 4. The Cross-Directory Rename Gap (Finding E)

Full analysis: `audit/20260527_Claude_Challenge_CrossDirRename.md`

**The problem:**

For cross-directory renames, `s64_vfs_rename_disk` flushes the destination parent
(`to_parent`) before flushing the source parent (`from_parent`). The dirlog uses independent
per-directory sequence counters, so RENAME_FROM in `from_parent`'s log and RENAME_TO in
`to_parent`'s log cannot be paired across directories during per-directory isolated replay
(`s64_vfs.c:3301`). If a crash occurs after `to_parent` is flushed but before `from_parent`
is flushed, the on-disk state has the file visible in both directories and recovery leaves
both entries intact.

**The fix (if reproduced):**

Reverse the flush ordering from "add-to-destination first" to "remove-from-source first."
Converts the crash failure mode from a namespace duplicate (undetectable at runtime) to an
orphan (detected by the existing orphan sweep in `load_from_fs`, recoverable).
Zero format change. Two block swaps in `s64_vfs.c`, one comment update.

**Crash window analysis:**

| Crash point | Current outcome | Post-fix outcome |
|---|---|---|
| Before any flush | File at source (correct) | File at source (correct) |
| After `to_parent` flushed, before `from_parent` flushed | **File in BOTH dirs** | Window eliminated — `from_parent` flushes first |
| After `from_parent` flushed, before `to_parent` flushed | N/A (not current order) | File in NEITHER dir (orphan) — recoverable |
| After both flushed | File at destination (correct) | File at destination (correct) |

---

## 5. Milestone Sequence

| Milestone | Description | Dependency | Priority |
|---|---|---|---|
| **V13.0** | Debug logging & caller-info cleanup | None | Highest — do first |
| **V13.1** | Cross-dir rename crash harness (deterministic) | None | High |
| **V13.2** | Flush ordering reversal | V13.1 must reproduce the bug | High (conditional) |
| **V13.3** | Regression suite + documentation + publish | All above resolved | Final |

**Sequencing rule:** V13.0 and V13.1 are independent and may run in parallel. V13.2
requires V13.1 to confirm the bug. V13.3 requires all prior milestones resolved — fix
applied or explicitly recorded as not reproduced. Either outcome is a valid close.

---

## 6. Milestone Detail

### V13.0 — Debug Logging Cleanup

**Goal:** Remove V9-era debug instrumentation from hot paths. Clean signal before crash testing.

**Change A — Gate per-op tracing in unlink / rmdir / rename:**

`slim64_fuse.c:339–341, 357–359, 376–379` — wrap existing `fprintf` calls:

```c
if (getenv("S64_DEBUG_OPS")) {
    fprintf(stderr, "[s64] caller op=unlink ...\n");
}
```

Use a runtime env var (`S64_DEBUG_OPS`), not a compile flag. This matches the existing
`S64_OPEN_DEBUG` pattern in the codebase and does not require a recompile to enable tracing.
`S64_DEBUG_OPS` controls caller-provenance op tracing only. `S64_CHECKPOINT_LOG` continues
to control checkpoint boundary logging only. The two flags are independent.

**Change B — Remove caller-info block from `s64_readdir`:**

`slim64_fuse.c:202–210` — remove entirely:

```c
char comm[32];
s64_get_caller_info(fc ? fc->pid : 0, comm, sizeof(comm));
// ...
s64_vfs_debug_set_caller(..., comm);
// (void)comm; (void)fc; suppressors go with it
```

Readdir is the hottest FUSE path. Opening `/proc/<pid>/comm` on every directory listing is
measurable overhead. The caller-info was meaningful for xfstests investigation (V9);
V12 is closed. `s64_get_caller_info` stays in the file — still used in unlink/rmdir/rename
(now gated by `S64_DEBUG_OPS`).

**Acceptance:**

- Default run: zero per-op trace lines in stderr
- `S64_DEBUG_OPS=1 ./slim64fs-fuse ...`: full caller tracing restored for unlink/rmdir/rename
- `grep -n "s64_get_caller_info" src/slim64_fuse.c` — only unlink, rmdir, rename call sites
- `./tools/build_phase9.sh` compiles clean
- `./tools/run_v9_ci.sh` passes without regression

**Artifact:** `logs/v13/v13.0-debug-cleanup.ok`

---

### V13.1 — Cross-Directory Rename Crash Harness

**Goal:** Empirically determine whether Finding E is reproducible. Produce a deterministic,
scriptable repro — not a timing-dependent `kill -9` race.

**Deterministic crash hook (required):**

Add a `S64_CRASH_AFTER_DST_FLUSH` cooperative hook, active only when the env var is set,
that calls `abort()` immediately after `maybe_flush_dir(to_parent)` returns successfully in
the cross-directory rename path (`s64_vfs.c` around line 2734 / 2798):

```c
#ifdef S64_CRASH_INJECT
    if (getenv("S64_CRASH_AFTER_DST_FLUSH")) {
        fprintf(stderr, "[crash-inject] aborting after to_parent flush\n");
        abort();
    }
#endif
```

Build a separate `slim64fs-fuse-crashinject` binary with `-DS64_CRASH_INJECT`. The normal
production binary is unaffected.

**Harness script (`tools/v13_crash_harness.sh`):**

```bash
# 1. Format fresh image
# 2. Mount with crash-inject binary
# 3. mkdir /src /dst; create /src/file.txt
# 4. S64_CRASH_AFTER_DST_FLUSH=1 mv /src/file.txt /dst/file.txt → abort() fires
# 5. Remount with normal binary (read-only)
# 6. ls /src/ and ls /dst/ — check for file in both
# 7. Run slim64fs-check — record exit code
```

**Outcome:**

- **Bug reproduced:** `file.txt` appears in both `/src/` and `/dst/` after recovery.
  Log: `[V13.1] CONFIRMED: duplicate entry after cross-dir rename crash`. Proceed to V13.2.
- **Bug not reproduced:** File appears in one location only (or orphan).
  Log: `[V13.1] NOT REPRODUCED`. Record as theoretical, keep harness as regression artifact.
  V13.2 is a no-op; document and close.

**Artifact:** `logs/v13/v13.1-crash-harness.ok` (or `.nok` with findings noted)

---

### V13.2 — Flush Ordering Reversal (Conditional on V13.1)

**Precondition:** V13.1 confirmed the duplicate-entry bug.

**Change:** In `src/s64_vfs.c`, `s64_vfs_rename_disk`, reverse cross-directory flush
ordering for both paths:

Non-overwrite path (around line 2795):
```
Before: upsert to_parent → flush to_parent → remove from_parent → flush from_parent
After:  remove from_parent → flush from_parent → upsert to_parent → flush to_parent
```

Overwrite path (around line 2731): same reorder. Target inode cleanup (links decrement,
block free, inode zero) stays after the `to_parent` flush — it must not reference
uncommitted `to_parent` state.

Update ordering comment at `s64_vfs.c:2725–2728`:
```c
/* Cross-directory ordering (crash-safe):
 * 1) Remove source entry + flush source parent  → orphan on crash (recoverable)
 * 2) Stage destination entry + flush destination parent
 * 3) Cleanup overwritten target inode, if any
 */
```

**Rollback:** Revert the two block swaps. No format change, no migration path needed.

**Acceptance:**

- V13.1 harness rerun with fix applied: no duplicate; file is orphan or at destination
- `./tools/run_v9_ci.sh` passes without regression
- `./tools/run_phase9_smoke.sh` passes

**Artifact:** `logs/v13/v13.2-flush-order.ok`

---

### V13.3 — Regression Suite + Publish

**Deliverables:**

1. `baby_xfstests` test for cross-dir rename crash recovery:
   - If V13.2 applied: confirm orphan outcome (not duplicate) after crash at new window
   - If V13.2 not applied: document harness and expected outcome as regression reference

2. `docs/known_limitations.md` update:
   - If V13.2 applied: note flush ordering reversal; link to crash harness logs
   - If V13.2 not applied: note that the theoretical window was investigated, not reproduced,
     and describe conditions under which it could be triggered

3. `docs/durability_contract.md` update (if V13.2 applied):
   - Add **W8**: cross-directory rename crash between source and destination flush produces
     an orphan inode, not a namespace duplicate. Orphan is detectable and recoverable by
     `load_from_fs` orphan sweep.

4. Full regression run: `./tools/run_v9_ci.sh` + `./tools/run_phase9_smoke.sh`

5. README updated with V13 closure note

**V13 closes when:**

- [ ] V13.0 applied and CI passing
- [ ] V13.1 artifact present (reproduced or not — either is a valid close)
- [ ] V13.2 applied (if reproduced) or recorded as theoretical (if not)
- [ ] V13.3 regression clean, docs updated, no new TBD entries in `known_limitations.md`
- [ ] `logs/v13/v13.3-publish.ok` marker committed

---

## 7. Non-Goals

V13 is not:

- Grok's partner-field dirlog format extension — format change without a crash harness to
  justify it; V14 candidate after more crash testing
- Path-splitting helper consolidation — stylistic, no demonstrated correctness impact
- Locking architecture changes — single-threaded FUSE is correct for target use case;
  multi-thread unlock requires finer-grained locking and is a separate project
- New on-disk format features of any kind
- xfstests re-run — V11 is the xfstests baseline; V13 adds no new PASS entries
- Performance benchmarking

If it does not close a confirmed finding from the multi-model audit, it waits for V14.

---

## 8. Relationship to V14

V14 is undefined. Candidates after V13 closes:

- Grok's partner-field dirlog extension (if crash testing surfaces additional cross-dir
  recovery edge cases that the ordering fix alone does not cover)
- Multi-threaded FUSE unlock (remove `-s`, implement finer-grained locking, eliminate
  the launcher-level dependency noted in Finding A/D)
- Kernel module

V13 does not gate on V14 being defined.

---

## 9. Version History

| Date | Event |
|---|---|
| 2026-05-25 | V12 closed — media matrix complete |
| 2026-05-27 | Multi-model audit (Grok, ChatGPT/Codex, Claude) — findings in `audit/` |
| 2026-05-27 | V13 planned — findings classified; test-first approach adopted |
| 2026-05-27 | V13 spec reviewed by ChatGPT (REVISE → corrections applied); reconciled with Grok proposal |
