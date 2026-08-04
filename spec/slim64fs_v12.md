# slim64fs_v12.md — Race to Real Workload Legitimacy

**Theme:** Does it work on the hardware Jay and Chris actually use?
**North star:** A cooldude-readable media matrix with correctness evidence on every deferred media type.
**Format version:** V9 (0x00090002) — no format changes in V12.
**Prerequisite:** V11 closed (xfstests 17/17 MUST_PASS). V9.4 closure captured in V12 docs.

---

## Thesis

V9 proved correctness on loopback images. V11 proved POSIX correctness via
xfstests. V9.2 proved the harness works on physical media — on one device.

V12 completes what V9.2 deferred: SD card, CFexpress Type B, and portable SSD.

The claim on the tin is "reliable storage for camera/photography workloads on
removable flash media." That claim is not proven until it runs on removable
flash media. USB-only coverage is not the claim.

---

## Threshold Philosophy Change (from V9)

V9 used tmpfs-calibrated performance thresholds for physical media runs. This
was wrong — not dishonest, but wrong. The tmpfs thresholds gate FUSE+checkpoint
overhead in isolation. They have no meaning on physical media where storage
latency dominates.

**V12 physical media gates on correctness only:**

| Gate | Threshold |
|------|-----------|
| fsck post-bench | exit < 2 (hard) |
| fsck post-cleanup | exit < 2 (hard) |
| namespace coherence | no dangling dirents, no freed reachable inodes |
| mount stability | mtime after < 3× mtime before |
| directory size delta | < 3MB |

Performance (throughput, latency) is **measured and recorded** but carries no
pass/fail threshold. The measured numbers are evidence, not gates. The FUSE
overhead gate (V9.1.2, tmpfs, 192 MB/s, 14ms p99 fsync) already proves the
performance ceiling. Physical media proves correctness under real storage
characteristics.

ORPHAN_INODE (fsck exit 1) remains tolerated per V8.5 archaeology policy.
fsck exit 2+ is a hard gate failure.

---

## Media Matrix

| Media type | Target spec | Status |
|------------|-------------|--------|
| USB flash drive | USB 3.x | ✅ V9.2 done (Samsung 119.5GB, 2026-05-19) |
| SD card | Class 10 / UHS-I minimum | ✅ V12.0 done (`logs/v12/media_matrix/sd.md`, 2026-05-22) |
| CFexpress | Type B | ⚠️ V12.1 skipped (no hardware; documented in `logs/v12/media_matrix/cfexpress.md`) |
| Portable SSD | USB or Thunderbolt attached | ✅ V12.2 done (`logs/v12/media_matrix/ssd.md`, 2026-05-22) |

Each deferred media type is one milestone. Evidence format follows `usb.md`
exactly — that document is the template.

---

## Per-Media Run Protocol

For each media type, in order:

1. **Format** — fresh `mkfs.slim64fs` on device (native size, no `--size`)
2. **Jay gate (full profile)** — `SLIM64_JAY_IMG=/dev/<dev> ./tools/run_jay_gate.sh full`
3. **Chris gate (full profile)** — `SLIM64_CHRIS_IMG=/dev/<dev> ./tools/run_chris_gate.sh full`
4. **Chris drop simulation** — loopback image **on the device** (not tmpfs),
   W3/W4/W5/W6, 3 seeds each
5. **fsck** — run after every unmount; exit code recorded
6. **Evidence artifact** — `logs/v12/media_matrix/<media>.md` per template

**Harness requirement:** `wait "$fuse_pid"` not `sleep N` after every unmount.
This is already fixed in the harnesses from V9.2. Do not regress it.

**Chris drop on physical media:** V9.2 ran drop simulation on tmpfs only. V12
runs it on a loopback image placed on the physical device. This is the correct
test — the image file lives on the device, so the drop simulation exercises
actual device write ordering under SIGKILL.

---

## Milestone Sequence and Closure Status

| Milestone | Deliverable | Status | Evidence |
|-----------|-------------|--------|----------|
| V12.0 | SD card: Jay + Chris gates + drop sim; `logs/v12/media_matrix/sd.md` | ✅ PASS | `logs/v12/v12.0-sd.ok`, `logs/v12/media_matrix/sd.md` |
| V12.1 | CFexpress Type B: Jay + Chris gates + drop sim; `logs/v12/media_matrix/cfexpress.md` | ⚠️ SKIP (known hardware gap) | `logs/v12/media_matrix/cfexpress.md` |
| V12.2 | Portable SSD: Jay + Chris gates + drop sim; `logs/v12/media_matrix/ssd.md` | ✅ PASS | `logs/v12/v12.2-ssd.ok`, `logs/v12/media_matrix/ssd.md` |
| V12.3 | Media matrix summary: `docs/media_matrix.md` — all four devices, correctness table | ✅ DONE | `docs/media_matrix.md` |
| V12.4 | `known_limitations.md` updated with any per-media findings | ✅ DONE | `docs/known_limitations.md` |
| V12.5 | `docs/v12_legitimacy_report.md` — cooldude audit artifact | ✅ DONE | `docs/v12_legitimacy_report.md` |
| V12.6 | Run V9 CI regression suite to confirm no V12 harness changes broke loopback gates | ✅ PASS | `logs/v12/v12.6-ci-regression.ok`, `logs/v9/v9.3-ci.ok` |
| V12.7 | `docs/xfstests_legitimacy_report.md` cross-reference added (V11 results stand) | ✅ DONE | `docs/xfstests_legitimacy_report.md` |
| V12.8 | README updated: media matrix section, V12 gate report links | ✅ DONE | `README.md` Physical Media section |
| V12.9 | Freeze: V9.4 closes; V12 evidence frozen | ✅ DONE | `logs/v12/*.ok`, docs + media matrix artifacts |
| V12.10 | Full specification sheet: `docs/slim64fs_specs_and_limits.md` — all format limits, wire constants, and on-disk geometry | ✅ DONE | `docs/slim64fs_specs_and_limits.md` |
| V12.11 | Filesystem comparison: `docs/slim64fs_fs_comparison.md` — Slim64FS vs FAT32 vs exFAT vs ext2 shootout | ✅ DONE | `docs/slim64fs_fs_comparison.md` |

V12.0–V12.2 are **manual gates**. They require physical hardware. They cannot
be parallelized with each other (one device at a time, one `/dev/sdX` at a
time). They can be run in any order depending on hardware availability.

V12.3–V12.9 are now closed documentation/CI milestones. CFexpress remains an
explicitly documented skip, not an implicit omission.

---

## Evidence Artifact Format (`<media>.md`)

Each evidence file follows `usb.md` structure exactly:

```
# V12 Media Matrix — <Media Type>

Device: <make, model, capacity, interface>
Host: Linux <uname -r>
Date: <YYYY-MM-DD>
Git commit: <sha>

## Jay Gate (full profile)
<metrics table — measured values, no performance thresholds>
correctness: PASS / FAIL
command + log path

## Chris Gate (full profile)
<metrics table — measured values, no performance thresholds>
correctness: PASS / FAIL
command + log path

## Chris Drop Simulation (loopback on device)
<per-window table: WINDOW | SEED | FSCK_EXIT | NAMESPACE | VERDICT | NOTES>
overall_verdict: PASS / FAIL

## Failures, Investigation, and Fixes
<if any — root cause required, not just symptom>

## Known Limitations (<media> class)
<anything device-specific that is expected and documented>
```

A correctness FAIL blocks V12. A performance number below the USB baseline is
not a FAIL — it is a data point.

---

## Shared Invariants (carried from V9)

These hold for every media type. A finding that violates any of them is a hard
gate failure.

- **Namespace safety:** No reachable dirent points to a freed or reclaimed inode
- **Recovery monotonicity:** Recovery never reduces namespace consistency
- **W5 ordering:** dirlog_head_block zeroed on disk before block free — confirmed
  in V8, must not regress
- **Field ownership:** `reserved[0..7]` owned by dirlog, `reserved[52..127]`
  owned by extent map — no other writer

---

## What V12 Is Not

- Not a new format version
- Not a performance benchmark (V9.1.2 is the performance gate; it stands)
- Not kernel module work
- Not fsstress (V8.4 closed that arc)
- Not feature expansion

V12 is the evidence collection that closes the gap between "claims camera
workload legitimacy" and "has run on camera workload hardware."

---

## Acceptance Criteria (Final Disposition)

V12 closes when all of the following are true:

1. SD card, CFexpress, and portable SSD all produce evidence artifacts in
   `logs/v12/media_matrix/`
2. Correctness gate passes on all three (fsck exit < 2, namespace coherent,
   W3/W4/W5/W6 all recover to fsck exit ≤ 1)
3. `docs/media_matrix.md` exists with a four-device summary table (USB +
   three V12 devices)
4. Any per-media finding is documented in `known_limitations.md` with root
   cause — not hidden as a pass
5. V9 CI regression suite passes on loopback (no harness regressions)
6. `docs/v12_legitimacy_report.md` is readable by cooldude with no
   unanswered questions
7. README honestly reflects the complete media matrix
8. V9.4 closes: README links to durability contract, known limitations,
   recovery model, V9 gate reports, V11 xfstests results, V12 media matrix

### The cooldude test:

> A senior kernel.org maintainer reads `docs/media_matrix.md` and
> `docs/v12_legitimacy_report.md` and has no questions about what was
> tested, on what hardware, with what results, and why any threshold was
> not applied.

---

## Final Closure Note

The V12.0 execution question on drop-image placement is resolved: V12 drop runs
were executed on physical media and documented in `logs/v12/media_matrix/*.md`,
with PASS metadata in `logs/v12/v12.0-sd.ok` and `logs/v12/v12.2-ssd.ok`.
