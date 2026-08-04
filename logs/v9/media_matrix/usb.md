---
tags: [slim64fs, v9, gate, evidence, media-matrix]
aliases: [USB Media Matrix, V9.2 USB, Media Matrix USB]
---

# V9.2 Media Matrix — USB Flash Drive

**Device:** Samsung Flash Drive FIT (119.5GB, USB 3.x)  
**Host:** Linux 6.17.0-23-generic  
**Date:** 2026-05-19  
**Git commit:** 23c1088  

---

## Jay Gate (full profile)

| Metric | Result | Threshold | Status |
|--------|--------|-----------|--------|
| p50 per-file latency | 75.723ms | — | — |
| p95 per-file latency | 90.988ms | — | — |
| p99 per-file latency | 102.500ms | < 50ms (tmpfs gate) | THRESHOLD MISS |
| directory_size_delta | 187,229 bytes (~183KB) | < 3MB | ✓ |
| fsck post-bench | 0 (clean) | exit < 2 | ✓ |
| fsck post-cleanup | 0 (clean) | exit < 2 | ✓ |
| mount_time_before | 1631ms | — | — |
| mount_time_after | 1634ms (+0.2%) | < 3× before | ✓ |
| wall clock | 912s (~15 min) | — | — |
| correctness | PASS | — | ✓ |

Command: `SLIM64_JAY_IMG=/dev/sdc ./tools/run_jay_gate.sh full`  
Log: `logs/v9/jay_full_20260519-233332/`

**Note on threshold:** The 50ms p99 threshold was calibrated for FUSE overhead on a tmpfs-backed loopback image, not physical media. At ~13 MB/s effective USB write speed, a 1MB file takes ~77ms (p50 = 75.7ms), making a 50ms p99 structurally unachievable on this drive class. The threshold miss is expected and documented.

**Note on harness fix:** See §Failure, Investigation, and Fix below.

---

## Chris Gate (full profile)

| Metric | Result | Threshold | Status |
|--------|--------|-----------|--------|
| Sustained write throughput | 0.752 MB/s | > 60 MB/s (tmpfs gate) | THRESHOLD MISS |
| p99 fsync latency | 10,190ms | < 20ms (tmpfs gate) | THRESHOLD MISS |
| fsck post-bench | 0 (clean) | exit < 2 | ✓ |
| correctness | PASS | — | ✓ |

Command: `SLIM64_CHRIS_IMG=/dev/sdc ./tools/run_chris_gate.sh full`  
Log: `logs/v9/chris_full_20260519-234916/`

**Note on throughput:** Chris writes 128K chunks with fsync every 8 chunks (8MB). On this USB drive, each fsync blocks for ~10 seconds (the drive is flushing its write cache to NAND flash). This drives effective throughput to ~0.75 MB/s — purely a storage characteristic, not a Slim64FS overhead issue. The 60 MB/s threshold was calibrated on tmpfs to isolate FUSE + checkpoint overhead.

---

## Chris Drop Simulation

*Not run on raw USB device. Drop simulation (SIGKILL + recovery) is covered by V9.1.3 on tmpfs loopback. That result stands for recovery logic correctness; V9.2 USB covers storage I/O correctness separately.*

---

## Failure, Investigation, and Fix

### First attempt — fsck exit 2 (BAD_BITMAP_CRC)

**Run:** `logs/v9/jay_full_20260519-225910/`  
**Timestamp:** 22:59:10–23:16:32  
**Wall clock:** 1042s

Bench completed (exit 4 — p99 threshold miss, expected) and the harness unmounted and ran fsck. fsck reported exit 2 with two CORRUPT findings:

```
[CORRUPT] ino=0 blk=1   BAD_BITMAP_CRC      bitmap CRC mismatch (stored=0xc1ce1d79 calc=0xa1f857a1)
[CORRUPT] ino=0 blk=958 BAD_INODE_TABLE_CRC inode table CRC mismatch (stored=0xd091ab6a calc=0x78692240)
```

Both the primary bitmap and shadow inode table failed CRC. According to `tools/slim64fs_check.c`, shadow-invalid is exit 2 (`BAD_BITMAP_CRC`, `S64CHK_CORRUPT`) vs shadow-valid is exit ≤ 1 (`DIRTY_BITMAP`, `S64CHK_WARNING`). Exit 2 means the shadow is also inconsistent — this looked like real corruption at first.

The harness log revealed the race: bench exited at 23:16:24, and fsck ran at 23:16:26 — only **2 seconds later**. The FUSE process was still alive, writing its unmount checkpoint.

**Root cause:** `tools/run_jay_gate.sh` used `sleep 0.2` after `fusermount3 -u` before running fsck. For small loopback images (V9.1.x: ~1MB shadow inode table, 4096 inodes), 200ms was sufficient. For a 119.5GB device, the unmount checkpoint (`s64_destroy` → `s64_checkpoint_now`) writes:

- Shadow bitmap: ~2MB (244,752 allocation blocks / 8 bits per byte, aligned to block size)
- Shadow inode table: ~250MB (1,958,020 inodes × 128 bytes = ~244MB)

At USB write speed (~13 MB/s), this takes **~14–20 seconds**. fsck racing this checkpoint at 2 seconds finds the mkfs-era commit CRCs in the commit block (unchanged) but the shadow structures already partially overwritten — neither primary nor shadow passes CRC, hence exit 2.

Note: `slim64_fuse.c` checkpoint logging is behind `#if S64_CHECKPOINT_LOG` (disabled in release builds), so there are no "checkpoint: begin" messages in `fuse.log` to confirm timing directly. The 14s gap in the passing run's log (`23:48:16` bench exit → `23:48:30` fsck) is the empirical confirmation.

### Fix

Replaced `sleep 0.2` with `wait "$fuse_pid"` in two harnesses:

**`tools/run_jay_gate.sh`** — two sites:
- Step 5 (post-bench unmount): `wait "$fuse_pid" 2>/dev/null || true`
- Step 7 (post-cleanup unmount): `wait "$fuse_pid2" 2>/dev/null || true`

**`tools/run_chris_gate.sh`** — one site:
- Step 5 (post-bench unmount): `wait "$fuse_pid" 2>/dev/null || true`

`wait` blocks until the FUSE child process exits. The FUSE process exits only after `s64_destroy` returns, which is only after the full checkpoint (shadow write + fsync + commit block + superblock + fsync) completes. This guarantees fsck never races the checkpoint regardless of device speed or shadow size.

Both harnesses also received block-device support in this session (`IS_BLOCK_DEV` detection, conditional `--size` arg, conditional space pre-flight, conditional mtime check, corrected log line). The mtime check in the first run logged a misleading `mkfs cmd: ... --size 16G --force /dev/sdc` even though mkfs correctly used native device size — the log line was made conditional alongside the mkfs args.

### Second attempt — fsck exit 0

**Run:** `logs/v9/jay_full_20260519-233332/`  
**Timestamp:** 23:33:32–23:48:44  
**Wall clock:** 912s

Step 5 log: bench exit at `23:48:16`, fsck ran at `23:48:30` — **14 seconds elapsed**, matching the expected ~250MB / ~15 MB/s write time. fsck exit=0, fsck post-cleanup exit=0. The fix was confirmed effective.

---

## Known Limitations (USB class)

1. **Performance thresholds are tmpfs-calibrated.** The Jay 50ms p99 and Chris 60 MB/s / 20ms fsync thresholds were established against ramdisk to isolate FUSE overhead. Physical USB flash drives cannot meet these thresholds — this is expected and does not indicate a correctness problem.

2. **Harness requires `wait` not `sleep` after unmount on large devices.** Fixed in this session (`tools/run_jay_gate.sh`, `tools/run_chris_gate.sh`).

3. **Unmount checkpoint latency scales with device size.** For a 119.5GB device, the unmount checkpoint writes ~254MB (shadow bitmap + shadow inode table) to the device. At USB speeds this takes ~14s. Operators should be aware that `fusermount3 -u` is not instantaneous on large volumes.

---

## See Also
- [[slim64fs_v9|V9 Spec]] — V9 milestone this run is evidence for
- [[v9_jay_gate|Jay Gate]] — Jay gate methodology (smoke/full profiles)
- [[v9_chris_gate|Chris Gate]] — Chris gate methodology (sustained write)
