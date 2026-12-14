# Slim64FS

**An open-source Linux filesystem for removable flash media, USB drives, SD cards, and camera storage.**

Slim64FS is an MIT-licensed FUSE filesystem with CRC32C data and metadata checksums, checkpoint recovery, and nanosecond timestamps on V9.3 images. Call `fsync()` for durability. Keep independent backups and review the [known limitations](docs/known_limitations.md).
Built for photographers and videographers who cannot afford to lose a shot.

[![License: MIT](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)
[![Format Version](https://img.shields.io/badge/format-V9.3%20%280x00090003%29-blue.svg)](docs/FORMAT.md)
[![xfstests](https://img.shields.io/badge/xfstests-17%2F17%20MUST__PASS-brightgreen.svg)](docs/xfstests_legitimacy_report.md)
[![Core LOC](https://img.shields.io/badge/core%20LOC-7%2C382-lightgrey.svg)](https://slim64fs.org)

---

## The Problem

Your camera card runs FAT32 or exFAT. Both have no checksums, no atomic commit, and no crash recovery beyond a dirty-volume flag. The **do not remove card while light is blinking** sticker on your camera body is the entire durability model.

When the battery dies mid-burst, or the cable gets stepped on during an 8K shoot, the filesystem has no guarantee to offer. What survives is a matter of luck.

Slim64FS was built to replace hope and prayer with evidence.

---

## What It Provides

| Property | Slim64FS | FAT32 | exFAT | ext2 |
|---|---|---|---|---|
| Checkpoint recovery (tested process crashes) | ✅ | ❌ | ❌ | ❌ |
| CRC32C on all metadata | ✅ | ❌ | ❌ | optional |
| Dual-slot atomic commit | ✅ | ❌ | ❌ | ❌ |
| Named, tested crash windows | ✅ | ❌ | ❌ | ❌ |
| Symbolic links | ✅ | ❌ | ❌ | ✅ |
| Files > 4 GiB | ✅ | ❌ | ✅ | ✅ |
| Theoretical volume ceiling | <8 EiB | ~2 TiB | ~128 PiB | ~16 TiB |
| Linux implementation license | MIT | GPL | GPL | GPL |

**What it does not provide:** hard links, ACLs, xattrs, fallocate, compression, encryption. These are deliberate omissions — not missing features. Camera workloads do not use them.

---

## How It Works

Slim64FS uses **anticipatory sequencing** instead of a journal. Every write ordering constraint is named, documented, and tested:

| Window | Constraint |
|--------|-----------|
| W3 | Bitmap written before inode on alloc; inode before bitmap on free |
| W4 | Shadow structures fsynced before commit block is updated |
| W5 | `dirlog_head_block` zeroed on disk **before** freeing the block — non-negotiable |
| W6 | New dirlog block written before preceding block's `used` count is updated |

The crash matrix tests process interruptions at defined points. Physical power loss and storage hardware behavior require separate testing.

The durability model is documented in [`docs/durability_contract.md`](docs/durability_contract.md).

---

## Test Results

### xfstests (V11)

```
791 tests inventoried across generic/
 17 MUST_PASS tests — all PASS
  0 slim64fs bugs in the MUST_PASS set
  1 regression found and fixed (generic/309: directory mtime/ctime on rename)
```

Full results: [`docs/xfstests_legitimacy_report.md`](docs/xfstests_legitimacy_report.md)

### Crash Matrix (V9)

```
310 crash trials across W3/W4/W5/W6
  0 corruption-class findings (fsck exit 2+)
  0 silent failures
```

### Physical Media (V12)

| Device | Class | Capacity | Jay Gate | Chris Gate | Drop Sim |
|--------|-------|----------|----------|------------|----------|
| Samsung FIT | USB | 119.5 GB | ✅ PASS | ✅ PASS | loopback |
| UHS-I SD card | SD | 119.1 GB | ✅ PASS | ✅ PASS | ✅ PASS |
| WD Black SN850X | NVMe/USB | 3.6 TB | ✅ PASS | ✅ PASS | ✅ PASS |
| CFexpress Type B | CFexpress | — | ⚠️ not tested | ⚠️ not tested | ⚠️ not tested |

Drop simulation: SIGKILL delivered mid-write, W3/W4/W5/W6 × 3 seeds = 12 trials per device. Zero corruption-class findings across all tested devices.

Full evidence:
- [`logs/v12/media_matrix/sd.md`](logs/v12/media_matrix/sd.md)
- [`logs/v12/media_matrix/ssd.md`](logs/v12/media_matrix/ssd.md)
- [`logs/v12/media_matrix/cfexpress.md`](logs/v12/media_matrix/cfexpress.md)
- [`logs/v9/media_matrix/usb.md`](logs/v9/media_matrix/usb.md)
- [`docs/media_matrix.md`](docs/media_matrix.md) (consolidated matrix)
- [`docs/v12_legitimacy_report.md`](docs/v12_legitimacy_report.md) (closure report)

### Multi-Model Audit Hardening (V13 — 2026-05-27)

Three independent model audits (Grok, ChatGPT/Codex, Claude) reviewed the full
codebase. V13 closes all actionable findings with evidence:

- **V13.0**: Debug logging cleanup — `S64_DEBUG_OPS` env var gates caller-provenance
  tracing in unlink/rmdir/rename; hot-path `s64_get_caller_info` removed from readdir.
  (`logs/v13/v13.0-debug-cleanup.ok`)

- **V13.1**: Cross-directory rename crash harness — deterministic crash injection
  (`slim64fs-fuse-crashinject` with `S64_CRASH_AFTER_DST_FLUSH`) tested the
  theoretical window where a crash between `to_parent` and `from_parent` flushes
  could produce a namespace duplicate. **NOT REPRODUCED**: the dual-slot shadow inode
  table prevents the duplicate from being visible on recovery; recovery always uses the
  shadow (last checkpoint), which rolls back to the pre-rename state.
  (`logs/v13/v13.1-crash-harness.nok`)

- **V13.2**: Flush ordering reversal — NO-OP; bug not reproduced.

All findings documented in [`docs/known_limitations.md`](docs/known_limitations.md).

---

## Quick Start

### Dependencies

```bash
# Debian/Ubuntu
sudo apt install gcc libfuse3-dev

# Fedora/RHEL
sudo dnf install gcc fuse3-devel
```

### Build

```bash
git clone https://github.com/slim64fs/slim64fs
cd slim64fs
./tools/build_phase9.sh
# Binaries land in /tmp/slim64fs-phase9/
```

### Format and Mount

```bash
BUILD=/tmp/slim64fs-phase9

# Format a device or image file
$BUILD/mkfs.slim64fs /dev/sdX          # block device (native size)
$BUILD/mkfs.slim64fs --size 4G img.s64 # image file

# Mount
mkdir -p /mnt/slim64fs
$BUILD/slim64fs-fuse img.s64 /mnt/slim64fs

# Unmount
fusermount3 -u /mnt/slim64fs

# Check
$BUILD/slim64fs-check img.s64
# exit 0 = clean
# exit 1 = orphan inodes (deferred reclaim, not corruption)
# exit 2 = corruption — do not mount
```

### Run the Jay and Chris Gates

```bash
# Jay gate: 7,500 × 1M file burst simulation + fsck
SLIM64_JAY_IMG=/dev/sdX ./tools/run_jay_gate.sh full

# Chris gate: sustained 128K write + fsync + fsck
SLIM64_CHRIS_IMG=/dev/sdX ./tools/run_chris_gate.sh full

# Chris drop simulation: SIGKILL mid-write, W3–W6, 3 seeds each
SLIM64_DROP_IMG=/dev/sdX ./tools/run_chris_drop.sh
```

---

## Disk Identity

### GPT (recommended)

Slim64FS uses a registered GPT partition type GUID as its primary identity:

```
GPT type GUID: 64646464-6464-4464-8464-82F63B786464
```

```bash
# Create a GPT partition with the Slim64FS type GUID
sgdisk --new=1:0:0 --typecode=1:<GUID> --change-name=1:"slim64fs" /dev/sdX
```

### MBR (legacy)

```bash
# MBR type byte: 0x64
fdisk /dev/sdX  # use type 64 (hex) when creating the partition
```

### Runtime identity

The superblock is the authoritative source of truth. Partition type bytes are hints for tooling — not trust anchors.

```bash
# Verify superblock identity
$BUILD/slim64fs-info /dev/sdX
# Reports: magic, format version, geometry, inode count
```

```bash
# blkid probe (superblock-based)
blkid -p /dev/sdX
```

---

## V14.4 timestamps

New V9.3 images store access, modification and status change times at
1 ns resolution in the existing 128-byte inode. Host clock accuracy varies.
V9.2 images stay writable at whole-second resolution. Older drivers reject
V9.3, so update the driver and utilities together before formatting new media.
Run `make test-timestamps` with FUSE 3 headers and pkg-config to check the
disk encoding and driver callbacks without mounting an image.

## Format Specification

The on-disk format is documented in [`docs/FORMAT.md`](docs/FORMAT.md). Key constants:

| Constant | Value |
|---|---|
| `S64_SUPER_MAGIC` | `0x534C363446533100` (`"SL64FS1\0"`) |
| `S64_SUPER_VERSION` | `0x00090003` (V9.3) |
| Block size | 4,096 bytes (fixed) |
| Inode size | 128 bytes (fixed) |
| Max extents per file | 258 |
| Max directory depth | 16 |
| Max filename | 255 bytes |

All wire sizes are protected by `_Static_assert` guards. The format is locked — no field may change without a version bump and a `FORMAT.md` revision.

---

## Tools

| Binary | Purpose |
|--------|---------|
| `mkfs.slim64fs` | Format a device or image file |
| `slim64fs-fuse` | Mount via FUSE |
| `slim64fs-check` | Verify filesystem integrity (fsck) |
| `slim64fs-info` | Display volume geometry and superblock |
| `slim64fs-dump` | Dump raw metadata for debugging |
| `slim64fs-salvage` | Recover data from a corrupt image |
| `slim64fs-bench` | Jay and Chris workload benchmarks |
| `s64-migrate-v8-to-v9` | Migrate V8 images to V9 format |

---

## Known Limitations

Full list: [`docs/known_limitations.md`](docs/known_limitations.md)

The short version — deliberate design decisions, not missing features:

- **Hard links:** `link()` returns `EOPNOTSUPP`. Camera workloads do not use hard links.
- **No fallocate, xattrs, ACLs, flock:** not needed for the target workload; `ENOSYS` returned.
- **noatime always:** reads never update `atime`. Equivalent to `-o noatime`. Preserves flash endurance.
- **No mmap write durability:** `msync` is not wired to checkpoint. `fsync` is required for durability.
- **No volume resize:** geometry is fixed at format time.
- **CFexpress:** not tested — no hardware available. See `logs/v12/media_matrix/cfexpress.md`.
- **FUSE overhead:** this is a FUSE implementation. A kernel module port is planned for a future release.

---

## Provenance

Slim64FS is one of the first production-grade filesystems built under AI-assisted engineering with human governance.

- **Code:** generated by AI (Claude, Anthropic) from human-authored specifications
- **Governance:** cooldude@kernel.org standard throughout — evidence over assertion, NOTRUN ≠ PASS
- **Human role:** specification authorship, delivery auditing, judgment calls, final authority
- **Validation:** xfstests, crash matrix, physical media gates — all results committed and unredacted

The development process is documented in [`docs/cooldude_AI_interview.md`](docs/cooldude_AI_interview.md).

---

## Documentation

| Document | Contents |
|---|---|
| [`docs/FORMAT.md`](docs/FORMAT.md) | On-disk format specification (authoritative) |
| [`docs/durability_contract.md`](docs/durability_contract.md) | What is and is not guaranteed after power loss |
| [`docs/known_limitations.md`](docs/known_limitations.md) | Every limitation with rationale |
| [`docs/xfstests_legitimacy_report.md`](docs/xfstests_legitimacy_report.md) | xfstests V11 results |
| [`docs/truth_ledger_v3_v12.md`](docs/truth_ledger_v3_v12.md) | Canonical version status/proof ledger (V3–V12) |
| [`logs/v12/media_matrix/sd.md`](logs/v12/media_matrix/sd.md) | Physical media test evidence (SD) |
| [`logs/v12/media_matrix/ssd.md`](logs/v12/media_matrix/ssd.md) | Physical media test evidence (SSD) |
| [`logs/v12/media_matrix/cfexpress.md`](logs/v12/media_matrix/cfexpress.md) | Physical media test evidence (CFexpress status) |
| [`logs/v9/media_matrix/usb.md`](logs/v9/media_matrix/usb.md) | Physical media test evidence (USB) |
| [`docs/xfstests_notrun.md`](docs/xfstests_notrun.md) | Every NOTRUN with written rationale |

---

## License

MIT. See [LICENSE](LICENSE).

---

## Project

- **Home:** https://slim64fs.org
- **Source:** https://github.com/slim64fs/slim64fs
- **Contact:** admin@slim64fs.org

---

*The disk must not lie.*
