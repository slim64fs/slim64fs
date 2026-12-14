# Filesystem Shootout: Slim64FS vs FAT32 vs exFAT vs ext2

**Purpose:** Compare Slim64FS against the three filesystems it most directly competes with or replaces on removable flash media.

**Key:** ✅ Winner (best in group) · ❌ Worst in group · — Neutral / not applicable

---

## Volume Capacity

| | Slim64FS | FAT32 | exFAT | ext2 |
|-|----------|-------|-------|------|
| Volume ceiling | <8 EiB | ~2 TiB | ~128 PiB | ~16 TiB |
| Winner / Worst | ✅ | ❌ | — | — |

These are theoretical limits under the stated assumptions. The largest Slim64FS device in the media matrix was a 4 TB SSD. Memory, host limits and metadata overhead constrain usable capacity.

- Slim64FS uses 4 KiB blocks within a signed 64-bit byte offset. The layout accepts up to 2⁵¹ − 1 blocks.
- FAT32 assumes 512-byte sectors and a 32-bit sector count.
- [exFAT](https://learn.microsoft.com/en-us/windows/win32/fileio/exfat-specification) allows up to 2³² − 11 clusters of up to 32 MiB each.
- ext2 assumes 32-bit block addresses and 4 KiB blocks.

## File Size

| | Slim64FS | FAT32 | exFAT | ext2 |
|-|----------|-------|-------|------|
| Theoretical file payload | <8 EiB | 4 GiB − 1 byte | ~128 PiB | ~2 TiB |
| Winner / Worst | ✅ | ❌ | — | — |

A contiguous Slim64FS file can use 4,088 bytes per available data block after metadata. At the theoretical volume ceiling that would exceed 7 EiB. With 258 isolated single-block runs the file holds only 1,054,704 bytes. The exFAT figure assumes the largest possible cluster heap.

## Fragmentation Tolerance

| | Slim64FS | FAT32 | exFAT | ext2 |
|-|----------|-------|-------|------|
| Extent / cluster chain model | Extent map (258 max) | FAT chain (unlimited) | FAT chain (unlimited) | Block map (unlimited) |
| Max extents / chain entries | 258 (hard limit) | Unlimited | Unlimited | Unlimited |
| Winner / Worst | ❌ | ✅ | ✅ | ✅ |

**Notes:**
- Slim64FS caps extents at 258. A highly fragmented file cannot grow beyond 258 extents. This is a deliberate trade-off: the extent map fits in the inode's reserved region + one overflow block, enabling O(1) inode reads.
- For camera workloads (sequential large-file writes to freshly formatted media), fragmentation rarely exceeds single-digit extents. A workload that needs a 259th run can fail even with free space.
- FAT32, exFAT, and ext2 follow chains of arbitrary length — correct but slower for highly fragmented volumes.

---

## Filename Length

| | Slim64FS | FAT32 | exFAT | ext2 |
|-|----------|-------|-------|------|
| Max filename | 255 bytes | 255 UTF-16 code units (LFN) | 255 UTF-16 code units | 255 bytes |
| Encoding enforced | No (raw bytes) | UTF-16 | UTF-16 | No (raw bytes) |
| Winner / Worst | — | — | — | — |

**Notes:**
- All four are equivalent at 255 characters for ASCII. FAT32/exFAT use UTF-16 (Windows default), meaning some Unicode characters count as 2 code units; certain emoji filenames can be shorter than 255 characters. Slim64FS and ext2 are byte-length based.

---

## Directory Depth

| | Slim64FS | FAT32 | exFAT | ext2 |
|-|----------|-------|-------|------|
| Max directory depth | 16 (design limit) | Unlimited¹ | Unlimited¹ | Unlimited |
| Winner / Worst | ❌ | — | — | ✅ |

¹ Windows Explorer imposes a practical ~32-level limit due to PATH_MAX; the FAT/exFAT format itself has no depth limit.

**Notes:**
- Slim64FS deliberately caps directory depth at 16. This enforces O(1) path traversal depth and prevents runaway nesting, which can be a denial-of-service vector on embedded systems.
- For camera/photography use, directory depth rarely exceeds 5 (e.g., `DCIM/100CANON/IMG_1234.CR3`).

---

## Integrity / Error Detection

| | Slim64FS | FAT32 | exFAT | ext2 |
|-|----------|-------|-------|------|
| Checksums | ✅ CRC32C (always on) | ❌ None | Partial | No general data checksums |
| Covers | Data blocks, bitmap, inode table, commits and shadow copies | — | Boot region and file directory entry sets | — |
| Hardware acceleration | ✅ (x86 SSE4.2 with software fallback) | — | — | — |
| Winner / Worst | ✅ | ❌ | — | — |

**Notes:**
The [exFAT specification](https://learn.microsoft.com/en-us/windows/win32/fileio/exfat-specification) defines boot and directory entry set checksums. Slim64FS also checks file data using CRC32C.

---

## Crash Safety / Durability

| | Slim64FS | FAT32 | exFAT | ext2 |
|-|----------|-------|-------|------|
| Journal | None (by design) | None | None | None |
| Crash recovery mechanism | Dual-slot commit + shadow structures + anticipatory sequencing | None | None (relies on host OS) | fsck only |
| Checkpoint recovery | ✅ (V14.3 process crashes, 3,100 trials, 0 corruption findings) | ❌ (FAT update is non-atomic) | ❌ (no atomic commit) | ❌ (requires fsck after crash) |
| Winner / Worst | ✅ | ❌ | ❌ | — |

**Notes:**
- FAT32: a power loss during a FAT update leaves the volume in an inconsistent state with no self-healing.
- exFAT: similar to FAT32; relies on the host OS to handle dirty-volume recovery; no guaranteed atomic commit.
- ext2: requires `fsck` after unclean shutdown; no journal (ext3/ext4 add journaling).
- Slim64FS checks commit generations and shadow metadata on recovery. Applications must call `fsync()` for durability. Process-kill tests do not simulate every hardware power failure.

---

## Hard Links

| | Slim64FS | FAT32 | exFAT | ext2 |
|-|----------|-------|-------|------|
| Hard links | ❌ Not supported (EOPNOTSUPP) | ❌ Not supported | ❌ Not supported | ✅ Supported |
| Winner / Worst | ❌ | ❌ | ❌ | ✅ |

**Notes:**
- Hard links are not supported on FAT32 or exFAT at all.
- ext2 supports hard links fully (nlink tracked per inode).
- Slim64FS returns `EOPNOTSUPP` for `link()` calls. This is a deliberate trade-off: supporting hard links would require converting the namespace from a tree to a DAG, complicating the dirlog recovery invariants. Camera workloads do not use hard links.

---

## Symbolic Links

| | Slim64FS | FAT32 | exFAT | ext2 |
|-|----------|-------|-------|------|
| Symbolic links | ✅ Supported | ❌ Not supported | ❌ Not supported | ✅ Supported |
| Winner / Worst | ✅ | ❌ | ❌ | ✅ |

---

## POSIX Permissions

| | Slim64FS | FAT32 | exFAT | ext2 |
|-|----------|-------|-------|------|
| UID / GID | ✅ Full (uint32_t) | ❌ None | ❌ None | ✅ Full |
| Permission bits (rwx) | ✅ Full (uint16_t mode) | ❌ Read-only bit only | ❌ Read-only bit only | ✅ Full |
| ACLs | ❌ Not implemented | ❌ None | ❌ None | ✅ (with e2fsprogs) |
| Winner / Worst | ✅ | ❌ | ❌ | ✅ |

**Notes:**
- FAT32 and exFAT have no concept of ownership or permissions — every file is readable and writable by everyone. This is fine for removable media passed between systems; it is unacceptable for a multi-user server.
- Slim64FS stores full POSIX uid/gid/mode, enforced at mount by the kernel (`default_permissions`, always on since V14.1); ACLs are not implemented.
- ext2 implements full POSIX permissions plus optional ACL support.

---

## Timestamp Precision

| | Slim64FS | FAT32 | exFAT | ext2 |
|-|----------|-------|-------|------|
| Modification time resolution | 1 ns (V9.3) | 2 s | 10 ms | 1 s |
| atime on read | No (noatime always) | Varies | Varies | Optional |
| Max timestamp | 64-bit unsigned seconds on disk, host limits apply | Year 2107 | Year 2107 | Year 2038 (signed 32-bit) |
| Winner / Worst (precision) | ✅ | ❌ | — | — |
| Winner / Worst (max date) | ✅ | — | — | ❌ (ext2 32-bit) |

**Notes:**
- V14.4 stores nanosecond fractions on new V9.3 images. V9.2 images retain whole seconds. The host clock determines actual accuracy. Two files can still receive the same timestamp.
- [Microsoft’s exFAT specification](https://learn.microsoft.com/en-us/windows/win32/fileio/exfat-specification) defines 10 ms increments for creation and modification time. The table compares modification time across all four formats.
- Slim64FS records inode status change time in `ctime`. It has no separate creation time field.

---

## Compression / Encryption

| | Slim64FS | FAT32 | exFAT | ext2 |
|-|----------|-------|-------|------|
| Compression | ❌ None (by design) | ❌ None | ❌ None | ❌ None |
| Encryption | ❌ None (by design) | ❌ None | ❌ None | ❌ None |
| Winner / Worst | — | — | — | — |

**Notes:**
- None of these filesystems implement compression or encryption natively. (ext4 adds encryption; not ext2.)
- Slim64FS deliberately excludes both: target media (JPEG, MP4, RAW) is already compressed; encryption is out of scope for an integrity-focused filesystem.

---

## Driver license

The project favors a permissive driver license for embedded integration. The score refers to the supplied Slim64FS implementation and the Linux drivers for the other formats. It makes no judgment about patent rights or royalties.

| | Slim64FS | FAT32 | exFAT | ext2 |
|-|----------|-------|-------|------|
| Driver license | MIT | Linux GPL | Linux GPL | Linux GPL |
| Project preference | ✅ | — | — | — |

---

## Target Use Case Fit

| | Slim64FS | FAT32 | exFAT | ext2 |
|-|----------|-------|-------|------|
| Camera / removable flash | ✅ Designed for | ✅ Industry standard | ✅ Modern standard | ❌ Not designed for |
| Large video files (>4 GiB) | ✅ | ❌ | ✅ | ✅ |
| Cross-platform (Win/Mac/Linux) | Requires driver | ✅ Native everywhere | ✅ Native (Win/Mac); in-kernel Linux driver | ❌ Requires driver on Win/Mac |
| Embedded / RTOS | ✅ (MIT, small codebase) | ✅ | ✅ | — |
| Multi-user server | ❌ (no ACLs) | ❌ | ❌ | ✅ |
| Flash endurance optimization | ✅ (race-to-idle, no journal overhead) | — | — | ❌ (not designed for flash) |
| Winner / Worst (camera) | ✅ | — | — | ❌ |
| Winner / Worst (server) | ❌ | ❌ | ❌ | ✅ |

---

## Summary Scorecard

| Category | Slim64FS | FAT32 | exFAT | ext2 |
|----------|----------|-------|-------|------|
| Max volume | ✅ | ❌ | — | — |
| Max file size | ✅ | ❌ | — | — |
| Crash safety | ✅ | ❌ | ❌ | — |
| Integrity (checksums) | ✅ | ❌ | — | — |
| Dual-slot atomic commit | ✅ | ❌ | ❌ | ❌ |
| Hard links | ❌ | ❌ | ❌ | ✅ |
| Symbolic links | ✅ | ❌ | ❌ | ✅ |
| POSIX permissions | ✅ | ❌ | ❌ | ✅ |
| Modification time resolution | ✅ | ❌ | — | — |
| Timestamp range | ✅ | — | — | ❌ |
| Permissive driver license | ✅ | — | — | — |
| Camera / flash fit | ✅ | — | — | ❌ |
| **✅ Wins** | **11** | **0** | **0** | **3** |
| **❌ Worst** | **1** | **9** | **5** | **3** |

The 12 selected rows count ties for every marked filesystem. Capacity compares theoretical ceilings. Driver licensing and camera fit reflect project preferences. The score excludes other trade-offs such as fragmentation, directory depth and native support on consumer devices. Slim64FS lacks hard links and requires a separate driver.
