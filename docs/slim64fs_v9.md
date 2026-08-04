---
tags: [slim64fs, v9, spec, gate]
aliases: [V9 Spec, Jay and Chris Gates, V9 Gates]
---

# slim64fs V9 — The Jay and Chris Gates

**Status:** CLOSED — 2026-05-25 (automated gates complete; V9.4 closure captured in V12 publish pass)  
**Theme:** No surprises.  
**North star:** Would I trust Slim64FS with a real operator watching logs, pulling power, filling disks, and asking annoying questions?

---

## 1. Thesis

V8 proved the filesystem survives adversarial crash and recovery testing honestly.  
The V8 north star was: *the disk image must never lie.*

V9 asks a different question:

> Would paranoid operators trust this thing enough to use it?

V8 proved: **no lies.**  
V9 must prove: **no surprises.**

V9 is not about benchmark vanity. V9 is about operational credibility. The Jay and Chris Gates are not benchmarks — they are trust gates. Metrics are evidence. Correctness is the contract.

---

## 2. Gate Philosophy

### Jay Gate
Jay is a wildlife photographer shooting large RAW bursts on removable media. Jay's question:

> Can Slim64FS keep working under ugly, long-running, high-write pressure?

Jay's gate tests **metadata durability and directory health under sustained file churn**. It is not a throughput race. Jay's unique coverage is create latency, directory size entropy, and fsck cleanliness across 7500 file-create/delete cycles. Large-file write throughput is the Chris gate's domain — Jay uses 1MB files so the per-file latency threshold is meaningful.

### Chris Gate
Chris is an 8K videographer requiring sustained high-bitrate writes and drop-safe footage. Chris's question:

> Does Slim64FS stay correct when every operation demands honesty?

Chris's gate tests durability correctness under sync and checkpoint pressure, including camera-drop simulation: the filesystem must recover cleanly from a power-cut mid-write, every time, provably.

### Shared Standard
Every V9 claim must be backed by four things:

1. The exact command that was run
2. The log path where output is preserved
3. A pass/fail summary
4. A checker result (fsck exit code and finding class)

If a known limitation applies, it must be documented as a known limitation — not hidden as a pass.

---

## 3. Milestone Sequence

| Milestone | Deliverable | Gate type | Status |
|-----------|-------------|-----------|--------|
| **V9.0** | `docs/FORMAT.md` locked; `_Static_assert` guards in-tree | Hard prerequisite | ✅ Done |
| **V9.1** | `slim64fs_bench` thresholds hardened; exit 4 on gate fail | Automated | ✅ Done |
| **V9.1.1** | Jay benchmarks proven (loopback) | Automated | ✅ PASS 2026-05-18 |
| **V9.1.2** | Chris benchmarks proven (loopback) | Automated | ✅ PASS 2026-05-16 |
| **V9.1.3** | Chris camera drop simulation: W3/W4/W5/W6 crash windows during active fsync, recovery verified (loopback) | Automated | ✅ PASS 2026-05-16 |
| **V9.2** | Media matrix — Jay+Chris gates on SD / CFexpress / USB / portable SSD | Manual, physical hardware | 🟨 USB ✅ 2026-05-19; SD/SSD completed in V12; CFexpress documented skip |
| **V9.3** | Regression harness — bench gates added to CI alongside xfstests | Automated | ✅ Done — `tools/run_v9_ci.sh` |
| **V9.4** | Publish | — | ✅ Done — closure links reflected in README + V12 closure docs |

**V9.0 is a hard gate for all subsequent milestones.** The disk format is irreversible post-release. Nothing ships without FORMAT.md locked and the `_Static_assert` guards in-tree.

**V9.2 is a manual gate.** It cannot be automated or emulated. It requires physical removable media and produces one evidence artifact per media type. CI cannot substitute for it.

---

## 4. Jay Gate — Detail

### Workload Shape

- File churn: 7500 × 1MB files (full profile)
- File create/delete cycles
- Directory pressure
- Remount cycles between phases
- Checker runs between phases

**Workload rationale:** Jay uses 1MB files, not large files. The Chris gate already proves large-file write throughput (192 MB/s sustained). Jay's unique value is metadata and directory regression detection. A 25MB-per-file Jay gate measures FUSE write throughput — redundant coverage with a threshold that cannot be meaningful. At 1MB, Jay becomes the only gate that catches metadata/directory regression. Two distinct gates > one redundant gate.

### Thresholds (full profile, `--profile full`)

| Metric | Threshold | Basis |
|--------|-----------|-------|
| p99 per-file write latency | < 50ms | 1MB at ~190 MB/s ≈ 5ms; 50ms = 10× headroom |
| Directory size delta | < 3MB | Detects runaway namespace entropy |
| Cleanup | All files removed, exit 0 | No leaked space |

### Pass Criteria

- No corruption (fsck exit < 2 at all checker runs)
- No unreachable namespace entries
- No assertion aborts
- No mount failure
- No runaway space leak
- Thresholds above met

### V9.1.1 Result — PASS (2026-05-18)

| Metric | Result | Threshold |
|--------|--------|-----------|
| p50 per-file latency | 9.199ms | — |
| p95 per-file latency | 10.863ms | — |
| p99 per-file latency | **12.019ms** | < 50ms ✓ |
| directory_size_delta | 187229 bytes (~183KB) | < 3MB ✓ |
| fsck post-bench | 0 (clean) | exit < 2 ✓ |
| fsck post-cleanup | 0 (clean) | exit < 2 ✓ |
| mount drift | 161ms → 162ms (+0.6%) | < 3× before ✓ |
| wall clock | 179s | — |

Command: `./tools/run_jay_gate.sh full`  
Log: `logs/v9/jay_full_20260518-144134/`  
Full record: `docs/v9_jay_gate.md`

### Evidence Artifact

`logs/v9/jay_gate_summary.txt` — one row per phase: command, log path, fsck exit code, verdict.

---

## 5. Chris Gate — Detail

### Two distinct tests, two distinct claims

**V9.1.2 (bench)** is a **FUSE-overhead gate**, not a storage gate.
The Slim64FS image is placed on a tmpfs ramdisk so that storage I/O does not
dominate. The gate proves that the FUSE layer + checkpoint logic can sustain
the required throughput and fsync latency when storage is not the bottleneck.

**V9.2 (physical media)** is the **storage gate**. It runs the same workload on
real removable media to validate that Slim64FS performs correctly when the storage
medium itself imposes latency.

These two gates test different things and must not be conflated.

### Workload Shape (V9.1.2 bench — ramdisk)

- Image hosted on tmpfs (ramdisk) — isolates FUSE + checkpoint overhead from disk I/O
- Sustained write: 30s (or until ENOSPC), 1MB chunks, fsync every 8 chunks (= every 8MB)
- ENOSPC after ≥ 512MB written is treated as completion, not failure
- p99 fsync latency measured over all completed fsync calls
- Cleanup: file removed, exit 0

### Workload Shape (V9.1.3 drop simulation)

`tools/run_chris_drop.sh` — distinct from the bench tool:

1. Mount loopback image (also on tmpfs for coarse harness validation)
2. Run Chris write pattern (small writes, fsync every N)
3. SIGKILL at each targeted crash window: W3, W4, W5, W6
4. Remount
5. Run fsck — exit ≥ 2 is a hard FAIL; exit 1 (ORPHAN_INODE) is tolerated per documented archaeology policy
6. Verify namespace coherence: no dangling dirents, no freed reachable inodes
7. Repeat per window, per seed

### Thresholds (full profile, V9.1.2 — ramdisk)

| Metric | Threshold | Context |
|--------|-----------|---------|
| Sustained write throughput | > 60 MB/s | FUSE-overhead gate (ramdisk image) |
| p99 fsync latency | < 20ms | FUSE-overhead gate (ramdisk image) |
| Cleanup | File removed, exit 0 | |

These thresholds apply to ramdisk-backed loopback. Physical media thresholds (V9.2) are
measured separately and may be lower depending on media class.

### V9.1.2 Result — PASS (2026-05-16)

| Metric | Result | Threshold |
|--------|--------|-----------|
| Sustained write throughput | **192.709 MB/s** | > 60 MB/s ✓ |
| p99 fsync latency | **14.392ms** | < 20ms ✓ |
| fsck post-bench | 0 (clean) | exit < 2 ✓ |

Image: 3G tmpfs. ENOSPC after 3053MB written — treated as completion.  
Log: `logs/v9/chris_gate_summary.txt` / `logs/v9/chris_full_20260516-073737/`  
Full record: `docs/v9_chris_gate.md`

### V9.1.3 Result — PASS (2026-05-16)

12 trials across W3/W4/W5/W6 (3 seeds each). All recover to fsck exit ≤ 1. No namespace corruption.

| Window | fsck exit | Finding |
|--------|-----------|---------|
| W3 | 1 | ORPHAN_INODE (tolerated) |
| W4 | 0 | Clean |
| W5 | 1 | ORPHAN_INODE (tolerated) |
| W6 | 1 | ORPHAN_INODE (tolerated) |

Log: `logs/v9/chris_drop_summary.txt`  
Full record: `docs/v9_chris_gate.md`

### Pass Criteria (V9.1.2 + V9.1.3 combined)

- No post-fsync durability lie
- No replay drift
- No checkpoint inconsistency
- No dirlog corruption
- No freed reachable inode
- No checker escalation beyond documented archaeology
- Crash windows W3/W4/W5/W6: all recover to fsck exit ≤ 1
- Throughput and latency thresholds met (ramdisk baseline)

### Evidence Artifacts

- `logs/v9/chris_gate_summary.txt` — bench result
- `logs/v9/chris_drop_summary.txt` — per crash-window pass/fail table

---

## 6. Shared V9 Invariants

These invariants apply to both gates. A finding that violates any of them is a hard gate failure regardless of other results.

### 6.1 Namespace Safety

A reachable dirent must never point to:
- a freed inode
- a reclaimed inode
- an inode scheduled for reclamation

### 6.2 Recovery Monotonicity

Recovery may:
- preserve ambiguity
- defer reclamation
- leak temporarily (ORPHAN_INODE, exit 1)

Recovery must never:
- reduce namespace consistency
- free reachable data
- create new dangling references

### 6.3 Field Ownership

Every on-disk field has exactly one owner. No shared fields.

- Directory inode `reserved[0..7]`: owned by dirlog (stores `dirlog_head_block`)
- Regular file inode `reserved[52..127]`: owned by extent map
- No other code may read or write these regions

### 6.4 Crash Window Ordering (W5 is load-bearing)

The W5 ordering constraint is non-negotiable and must hold at every code path that frees a dirlog chain:

> Zero and flush the inode's `dirlog_head_block` to disk **before** calling `s64_fs_free_block`.

A crash between these two writes leaks a block (tolerable; fsck-visible archaeology).  
A reversed ordering produces a live dirent head pointing to a freed block — silent corruption, not archaeology.

W5 is confirmed fixed in V8 (`src/s64_dirlog.c:309–314`). V9 must not regress it.

---

## 7. Crash Windows Reference

| Window | Scenario | Failure mode if ordering violated |
|--------|----------|-----------------------------------|
| W3 | Bitmap before inode on alloc/free | Double-alloc or lost block |
| W4 | Shadow structures before commit block | Stale commit accepted on recovery |
| W5 | Dirlog head zeroed before block free | Live dirent → freed block (silent corruption) |
| W6 | Dirlog block written before `used` count updated | Truncated replay, lost directory entry |

---

## 8. Media Matrix (V9.2)

V9.2 runs the full Jay+Chris gate suite on physical removable media. Each media type produces an independent evidence artifact.

| Media type | Target |
|------------|--------|
| SD card | Class 10 / UHS-I minimum |
| CFexpress | Type B |
| USB drive | USB 3.x |
| Portable SSD | USB or Thunderbolt attached |

For each media type:
- Format fresh image on device
- Run Jay gate (full profile)
- Run Chris gate including drop simulation (loopback image on device)
- Run fsck
- Record: throughput, latency, fsck exit code, any anomalies

V9.2 is a manual gate. A CI run cannot substitute. One failed media type does not block publish if the failure is documented in known_limitations with root cause.

---

## 9. Non-Goals

V9 is not:
- Kernel module work
- Feature expansion
- Smart recovery magic
- Performance marketing
- Format churn
- Speculative refactoring

If it does not improve operational trust, it waits for V10.

---

## 10. Acceptance Criteria

V9 closes when all of the following are true:

1. ✅ Jay Gate passes (V9.1.1): bench thresholds met, no corruption across all phases
2. ✅ Chris Gate passes (V9.1.2): throughput and latency thresholds met
3. ✅ Chris drop simulation passes (V9.1.3): W3/W4/W5/W6 all recover to fsck exit ≤ 1, namespace coherent
4. ✅ `FORMAT.md` locked (V9.0): `docs/FORMAT.md` complete with all structure definitions, crash window ordering, fsck severity table, and txn block documentation
5. ✅ `_Static_assert` guards in-tree for all core disk structure sizes
6. ✅ Media matrix complete (V9.2 baseline + V12 closure): USB evidence in V9.2, SD/SSD completed in V12, CFexpress documented skip
7. ✅ Regression harness updated (V9.3): `tools/run_v9_ci.sh` — build + format sanity + Jay smoke + Chris smoke, exits non-zero on any failure, <2 min on tmpfs
8. ✅ README links and closure provenance captured in V12 publish pass (`docs/version_timeline.md`, `docs/truth_ledger_v3_v12.md`)
9. ✅ No undocumented corruption class remains open
10. ✅ Known archaeology is documented as archaeology — not hidden as success

### Closing Question

V9 is done when the answer to this question is boring:

> Would I trust Slim64FS with a real operator watching logs, pulling power, filling disks, and asking annoying questions?

If the answer is yes, V9 passes.

---

## 11. Deliverables Checklist

### Required

- ✅ `docs/slim64fs_v9.md` (this document, mirrored to docs/)
- ✅ `docs/FORMAT.md` — locked at V9; moved from spec/; corrected block layout, added §5 Transaction Block
- ✅ `docs/v9_jay_gate.md` — Jay gate run record (Stages 1–3, PASS)
- ✅ `docs/v9_chris_gate.md` — Chris gate run record (bench + drop, PASS)
- ✅ `tools/run_jay_gate.sh`
- ✅ `tools/run_chris_gate.sh`
- ✅ `tools/run_chris_drop.sh`
- ✅ `logs/v9/jay_gate_summary.txt`
- ✅ `logs/v9/chris_gate_summary.txt`
- ✅ `logs/v9/chris_drop_summary.txt`
- ✅ `logs/v9/media_matrix/usb.md` — V9 USB evidence; SD/SSD/CFexpress closure tracked in `logs/v12/media_matrix/` and `docs/media_matrix.md`

### Required in source

- ✅ `_Static_assert` guards for `S64_DISK_SUPER_SIZE`, `S64_DISK_COMMIT_SIZE`, `S64_INODE_SIZE`, `S64_DIRENT_HDR_SIZE`, `S64_DIRLOG_BLOCK_HDR_SIZE`, `S64_DIRLOG_REC_HDR_SIZE`, `sizeof(s64_disk_inode)`
- ✅ `_Static_assert(sizeof(s64_txn_header) == 64u)` — added to `src/s64_txn.h`
- ✅ `slim64fs_bench` exit 4 (`EXIT_GATE_FAIL`) on gate threshold failure; exit 2 (`EXIT_WORKLOAD_ERROR`) on runtime error
- ✅ README/docs closure linkage completed in V12 publish pass

### Strongly Recommended

- ✅ Known limitations refreshed (closure tracked in V12 pass)
- ✅ Release checklist resolved through V12 closure ledger and legitimacy reports

---

## 12. V9 Discoveries

Items learned during V9 execution that were not anticipated in the original spec:

### txn_block (new on-disk structure)
`s64_fs_compute_layout()` allocates a transaction block at `commit_block_b + 1`. It records PENDING/COMMITTED state for file-append extent operations. Not mentioned in the original FORMAT.md. Documented in `docs/FORMAT.md §5`. PENDING-on-open handling was activated in V10 (`s64_open_txn_classify`, W7 durability clause).

### Jay workload recalibration (2026-05-18)
Original Jay gate used 25MB files. The bench clocks `open + write_all + close` — so a 25MB file gate measured FUSE write throughput, not create/metadata latency. This is redundant with the Chris gate. Recalibrated to 1MB files with a 50ms p99 threshold. The change makes Jay and Chris orthogonal: Jay = metadata health, Chris = write throughput. Rationale: `docs/v9_jay_gate.md §Stage 3`.

### FORMAT.md block layout error (corrected 2026-05-18)
The original pre-docs format spec had the wrong block ordering (put commit_b after shadow structures) and wrong inode count (16 blocks = 512 inodes, impossible with current minimum of 4096). Corrected to match `s64_fs_compute_layout()` exactly. See `docs/FORMAT.md §2`.

---

## See Also
- [[v9_jay_gate|Jay Gate]] — Jay gate run record (V9.1.1)
- [[v9_chris_gate|Chris Gate]] — Chris gate + drop run record (V9.1.2 / V9.1.3)
- [[usb|V9.2 USB Media Matrix]] — physical media validation (V9.2)
- [[FORMAT|On-Disk Format]] — format locked in V9
- [[durability_contract|Durability Contract]] — the V8 durability baseline V9 builds on
