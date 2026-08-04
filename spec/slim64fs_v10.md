# Slim64FS V10 — Race to Semantic Debt Reduction

**Status:** Complete — 2026-05-21  
**Theme:** Every EOPNOTSUPP is a promise you made. V10 decides which ones to keep.  
**North star:** Would cooldude read the xfstests delta and have no unanswered questions?

---

## 1. Thesis

V8 proved the disk never lies.  
V9 proved no surprises under real operator conditions.

V10 asks a different question:

> Does Slim64FS mean what it says — and say what it means?

V9 closed the durability and operational trust gaps. V10 closes the semantic gap: the distance between what the filesystem implements and what POSIX requires, what the code stubs and what the documentation acknowledges, what xfstests expects and what slim64fs actually delivers.

The audience is no longer Jay or Chris. The audience is cooldude reading the xfstests output and asking:

> _"Why is generic/062 NOTRUN? Did you test truncate-extend zero-fill?  
> What does your hard link stub return and is that documented anywhere?  
> What happens to txn_block PENDING state on crash?"_

V10 answers every one of those questions — in writing, in tests, and in results.

---

## 2. V9 → V10 Progression

|Version|North Star|What was proved|
|---|---|---|
|V7|The harness must never lie|Slim64FS survives adversarial semantic inspection|
|V8|The disk image must never lie|Durability contract is real, not aspirational|
|V9|No surprises|Operational credibility on real hardware|
|V10|Slim64FS means what it says|Semantic completeness and honest stubs|

---

## 3. The Debt Inventory (V10.0 — Completed 2026-05-20)

Systematic source audit completed. Every row is classified.

|Item|Current state|Source location|Classification|Milestone|
|---|---|---|---|---|
|Hard links|`return -EOPNOTSUPP`|`slim64_fuse.c:384`|**Enshrine** — removable media workloads don't use hard links; nlink simplicity preserves inode free path; already documented in `durability_contract.md §3.7`|V10.3|
|`xattr` / ACL|`.setxattr` etc. absent from `fuse_operations` → ENOSYS|none (FUSE default)|**Enshrine** — xattr adds complexity with no benefit for Jay/Chris ingest workloads|V10.2|
|`mmap` write durability|Write durability undefined; `.read` supports mmap reads via page cache|`durability_contract.md §3.2`|**Enshrine** — already documented; write durability undefined without fsync; msync not supported|V10.2|
|`O_DIRECT`|Flag silently ignored by FUSE kernel layer|none|**Enshrine** — FUSE does not support O_DIRECT natively; behavior is FUSE-layer limitation, not a slim64fs bug|V10.2|
|`flock` / `fcntl` locks|`.lock` absent from `fuse_operations` → ENOSYS|none (FUSE default)|**Enshrine** — advisory locks not needed for target workloads; ENOSYS is the correct signal|V10.2|
|`fallocate`|`.fallocate` absent from `fuse_operations` → ENOSYS|none (FUSE default)|**Enshrine** — no sparse file support; ENOSYS is correct; target workloads write sequentially|V10.2|
|`statfs` accuracy|Implementation exists; post-mutation accuracy unverified|`slim64_fuse.c:482`|**Fix (test)** — `f_bfree`, `f_bavail`, `f_ffree`, `f_files` must pass post-mutation assertions|V10.4|
|`atime` updates|Never updated on read; only via explicit `utimens`|`s64_vfs.c:3002`|**Enshrine** — noatime by design; removable media / read-heavy ingest; zero checkpoint overhead on reads|V10.6|
|`nlink` on dirs|Parent `links++` in `s64_vfs_mkdir` (line 2230), `--` in `s64_vfs_rmdir` (line 2529) — implementation exists|`s64_vfs.c:2214, 2230`|**Fix (test)** — implementation looks correct; needs test asserting `2 + subdir_count` invariant|V10.5|
|`txn_block` PENDING recovery|**FIXED V10.1** — `s64_open_txn_classify` now clears PENDING block on writable mount|`s64_fs.c:675`|~~Fix~~ → **DONE** — W7 added to durability contract; tested by `baby_xfstests 095`|V10.1 ✅|
|generic/035 xfstests|NOTRUN with written rationale in `known_limitations.md`|`docs/known_limitations.md`|**Enshrine** — already documented; deferred per V8.5 audit|V10.7|

**V10.0 status:** All rows classified. No unclassified rows.

---

## 4. CoreCut4 on V10

**LR (Limiting Reagent):** The debt inventory above is from source inspection, not a systematic audit. V10.0 is the gate for everything else. The complete list does not exist until Claude Code greps every `EOPNOTSUPP`, `ENOSYS`, unregistered FUSE op, and silent no-op in the codebase. You cannot pay down debt you have not counted.

**KF (Keystone Function):** The hard link decision (V10.3). Hard links touch inode reference counting, unlink semantics, `nlink` accuracy, and potentially the on-disk format. Every other semantic question is downstream of this one. If hard links stay `EOPNOTSUPP`, `nlink` stays simple and the format is clean. If they are implemented, `nlink` requires a correctness audit and the format may need a version bump to `0x000A0000`. Decide this first — everything else falls into place after.

**ED (Echo Drag):** `mmap`, `O_DIRECT`, `xattr`. None of these are needed by Jay or Chris. Their absence generates spurious xfstests NOTRUNs and may trip applications that probe for support before using a feature. The drag is proportional to how many NOTRUN entries they produce. Audit before implementing. Enshrine if the cost of implementing outweighs the NOTRUN reduction.

**DL (Dust Layer):** `atime`. Implement `relatime` semantics or explicitly disable with `MS_NOATIME` documented as policy. Either is acceptable. Left unaddressed it is noise in every `stat` comparison and a silent POSIX violation. This is a one-decision, low-cost item that has been deferred since V7.

---

## 5. Philosophy

This phase is not about new features. It is about honesty at two levels:

**Honest stubs.** Every `EOPNOTSUPP` that is intentional must have:

- A `baby_xfstests` test asserting that exact error code
- A `known_limitations.md` entry explaining the design decision
- No NOTRUN in xfstests without a written rationale

An unacknowledged stub is a lie by omission. A documented stub is a contract.

**Honest coverage.** Every implemented semantic must have a test. Coverage gaps are bugs waiting to be found by cooldude, not by the developer.

The xfstests NOTRUN count goes down. The PASS count goes up. No new SKIPs without documented reasoning in `known_limitations.md`.

---

## 6. txn_block Recovery (V10.1)

This is not a POSIX semantic item. It is a correctness gap discovered during V9 and explicitly flagged in `docs/slim64fs_v9.md §12`:

> _"Recovery on PENDING state is scaffolded but not yet active — V10 item."_

The `txn_block` records PENDING/COMMITTED state for file-append extent operations. On crash with a PENDING transaction, the current recovery path does not activate the rollback — the scaffolding exists in `s64_txn.c` but the branch is not reachable in production.

### V10.1 deliverables

- Activate PENDING→rollback path in `s64_txn.c`
- Add crash window **W7** to `docs/durability_contract.md`:

|Window|Scenario|Correct behavior|
|---|---|---|
|W7|Crash with txn_block in PENDING state|Extent rolled back; inode reverts to pre-append size; fsck exit 0|

- Add `baby_xfstests` test: write, crash at txn PENDING, remount, verify inode size is pre-append value, no leaked extent block, fsck exit 0
- Add burnin matrix row: `--workload append --barrier mid-write`

### Sequencing

V10.1 must complete before V10.9 (publish). It is independent of V10.0 — the txn gap is already classified (Fix). It may run in parallel with the POSIX audit.

---

## 7. Milestone Sequence

|Milestone|Deliverable|Status|
|---|---|---|
|**V10.0**|POSIX audit — complete debt inventory, classify every gap: Fix / Enshrine / Defer|Complete — 2026-05-21|
|**V10.1**|`txn_block` recovery — activate PENDING→rollback; add W7 to durability contract; add test + burnin row|Complete — 2026-05-21|
|**V10.2**|Enshrined stubs — every intentional `EOPNOTSUPP` has a test asserting it + `known_limitations.md` entry|Complete — 2026-05-21|
|**V10.3**|Hard link decision — implement or formally enshrine; format version bump to `0x000A0000` if implement|Complete — 2026-05-21|
|**V10.4**|`statfs` accuracy — free block count and inode count match reality post-mutation|Complete — 2026-05-21|
|**V10.5**|`nlink` accuracy — directory link counts correct after mkdir/rmdir; depends on V10.3 outcome|Complete — 2026-05-21|
|**V10.6**|`atime` — implement `relatime` or document `noatime` as explicit policy; add test either way|Complete — 2026-05-21|
|**V10.7**|xfstests NOTRUN reduction — every remaining NOTRUN has written rationale in `known_limitations.md`|Complete — 2026-05-21|
|**V10.8**|`baby_xfstests` coverage audit — every implemented semantic has a test; no untested surface|Complete — 2026-05-21|
|**V10.9**|Publish — `known_limitations.md` complete, xfstests delta V9→V10, README updated|Complete — 2026-05-21|

**Sequencing constraints:**

- V10.0 before V10.2, V10.4, V10.5, V10.6, V10.7, V10.8
- V10.1 independent of V10.0; both before V10.9
- V10.3 before V10.5 (hard link decision determines `nlink` scope)
- V10.3 before V10.9 (format version implications)
- V10.9 written last — documents what was proven, not what was hoped

---

## 8. Milestone Detail

### V10.0 — POSIX Audit

**What:** Systematic grep of the entire codebase for:

- Every `EOPNOTSUPP` and `ENOSYS` return
- Every FUSE op handler that is absent or returns a stub
- Every inode field that is written but never validated post-mutation
- Every `known_limitations.md` entry marked TBD

**Output:** Updated debt inventory table (§3 above) with every row classified. One markdown table. No unclassified rows.

**Pass criteria:** Every semantic gap has a classification and a milestone or a `known_limitations.md` entry. Cooldude can read this table and predict exactly what xfstests will PASS, FAIL, and NOTRUN.

---

### V10.2 — Enshrined Stubs

For every item classified **Enshrine** in V10.0:

1. Add a `baby_xfstests` test asserting the stub error code
2. Add a `known_limitations.md` entry with:
    - The POSIX requirement
    - The design decision (why not implemented)
    - The exact error code returned
    - The xfstests impact (which tests NOTRUN or FAIL as a result)

**Example — hard links (if Enshrine):**

```
### Hard Links (EOPNOTSUPP by design)

POSIX requires hard links (link(2)). Slim64FS returns EOPNOTSUPP.

Design rationale: Hard link reference counting requires nlink > 1 semantics
in unlink, which complicates the inode free path and the dirlog model.
The Jay and Chris workloads do not use hard links. Removable media
workflows (card offload, video ingest) do not require hard links.

Error returned: EOPNOTSUPP
xfstests impact: generic/005 NOTRUN, generic/013 NOTRUN
Test: baby_xfstests 085 (existing — asserts EOPNOTSUPP)
```

---

### V10.3 — Hard Link Decision

The hard link decision is binary. Make it explicitly, with evidence.

**Option A — Enshrine EOPNOTSUPP:**

- `nlink` stays simple (always 1 for files, ≥2 for dirs)
- No format change
- `known_limitations.md` entry written
- `baby_xfstests 085` already asserts this — confirm and close

**Option B — Implement:**

- `nlink` field in `s64_disk_inode` becomes load-bearing
- `unlink` must decrement `nlink` and free only when `nlink == 0`
- Dirlog model is unaffected (hard links share inode, not dirlog)
- Format version bump: `S64_SUPER_VERSION = 0x000A0000`
- Migration path required: `s64_migrate_v9_to_v10.c`
- New crash windows: W8 (crash between nlink decrement and block free)
- xfstests generic/005, generic/013 move from NOTRUN to PASS

**Decision gate:** Option B is only correct if the xfstests PASS gain justifies the format complexity. Evaluate at V10.0 completion when the full NOTRUN inventory is known.

---

### V10.4 — statfs Accuracy

`slim64_fuse.c` implements `s64_statfs`. Verify post-mutation accuracy:

|Metric|Test|
|---|---|
|`f_bfree`|Write N blocks, verify `f_bfree` decreases by N|
|`f_bavail`|Same as `f_bfree` (no reserved blocks in slim64fs)|
|`f_ffree`|Create N inodes, verify `f_ffree` decreases by N|
|`f_files`|Matches `total_inodes` from mkfs|

Add `baby_xfstests` tests for each. Verify with `df -i` and `df` post-write.

---

### V10.5 — nlink Accuracy

Directory `nlink` must equal `2 + (number of subdirectories)`.

Current suspicion: `s64_vfs_mkdir` sets `nlink = 2` at creation and the parent's `nlink` may not be incremented correctly for each child directory added. Verify and fix.

|Operation|Expected nlink change|
|---|---|
|`mkdir /a`|`/` nlink: 3 (was 2), `/a` nlink: 2|
|`mkdir /a/b`|`/a` nlink: 3, `/` nlink: unchanged|
|`rmdir /a/b`|`/a` nlink: 2|

Add `baby_xfstests` test asserting these invariants.

---

### V10.6 — atime Policy

Decision required — one of:

**Option A — Implement relatime:**

- Update `atime` on read if `atime < mtime` or `atime < 24h ago`
- Matches Linux default mount behavior
- Requires inode write on read path (checkpoint overhead)

**Option B — noatime by design:**

- Never update `atime`
- Document in `known_limitations.md` as explicit policy
- Add FUSE mount flag `-o noatime` or equivalent
- Jay and Chris workloads do not depend on atime
- Zero checkpoint overhead on reads

Option B is the correct choice for the Jay/Chris use case. Removable media workflows are read-heavy at ingest time; spurious atime writes are undesirable overhead and wear. Document the decision and close.

---

### V10.7 — xfstests NOTRUN Reduction

For every test currently NOTRUN:

1. Identify the blocking reason (missing op, missing feature, environment)
2. If the feature is now implemented (V10.1–V10.6): move to expected PASS
3. If the feature is enshrined stub: document in `known_limitations.md`, add `NOTRUN` annotation with rationale
4. If environmental (requires specific kernel feature): document separately

**Target:** Zero unexplained NOTRUNs. Every NOTRUN has a one-line rationale readable by cooldude without grepping source.

---

### V10.8 — baby_xfstests Coverage Audit

Walk every implemented FUSE op handler and verify `baby_xfstests` covers it:

|Handler|Tests covering it|
|---|---|
|`s64_open`|010, 015, 080, 084|
|`s64_write`|010, 011, 012, 061, 062|
|`s64_rename`|033, 034, 035, 036, 073|
|`s64_symlink`|040–044|
|`s64_link`|085 (stub)|
|`s64_statfs`|V10.4 (new)|
|`s64_chmod`|050+|
|...|...|

Any implemented handler with no covering test gets a new test. Any test covering a behavior that is no longer implemented gets updated.

---

### V10.9 — Publish

V10 closes when all of the following are true:

1. `txn_block` PENDING rollback active and tested (V10.1)
2. Every stub is either fixed or has a test asserting the stub behavior (V10.2)
3. Hard link decision documented and closed (V10.3)
4. `statfs` and `nlink` pass correctness tests (V10.4, V10.5)
5. `atime` policy documented (V10.6)
6. Every xfstests NOTRUN has written rationale (V10.7)
7. `baby_xfstests` covers every implemented handler (V10.8)
8. `known_limitations.md` has no TBD entries
9. README updated with V10 xfstests delta
10. Cooldude can read the NOTRUN list and have no unanswered questions

**Deliverables:**

- `docs/slim64fs_v10.md` (this document)
- Updated `docs/known_limitations.md` — no TBD entries
- Updated `docs/durability_contract.md` — W7 added (V10.1)
- xfstests results delta: V9 baseline → V10 results
- `logs/v10/v10.9-publish.ok` marker

---

## 9. Non-Goals

V10 is not:

- Kernel module work
- New on-disk features beyond hard links (if chosen)
- Performance work (that is V11's domain)
- Format churn for its own sake
- Smart recovery beyond W7

If it does not reduce semantic debt or increase POSIX honesty, it waits for V11.

---

## 10. Relationship to V11

V11 ("Race to Real Workload Legitimacy") is the downstream consumer of V10.

V10 produces a filesystem that means what it says.  
V11 proves it holds up under workloads that real users actually run — not just Jay and Chris, but the tools they use: `rsync`, `cp -a`, `exiftool`, `ffprobe`, `darktable`, `resolve`. Applications that probe for `xattr`, `mmap`, and `flock` before using them will get clear answers from V10. V11 is where those answers are stress-tested.

V10 must close completely before V11 opens. The semantic contract must be stable before real workload validation is meaningful.

---

## 11. Version History

|Date|Event|
|---|---|
|2026-05-20|V10 planned; V9.3 CI closed (33s, all green); V8 fully closed|
|—|V10.0 audit start|
|2026-05-21|V10 complete — V10.2–V10.8 closed; 74 PASS baby_xfstests; all NOTRUNs documented|