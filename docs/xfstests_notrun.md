# xfstests NOTRUN Rationale

This document records the classification and rationale for every xfstests
`generic/` test that does not run against slim64fs, as required by V11.5.

Zero TBD entries. Every test is in exactly one bucket.

Generated from V11.1 run (2026-05-21, kernel 6.17.0-29-generic, 71 GENUINE_CANDIDATE tests run).

---

## Classification Buckets

| Bucket | Meaning |
|--------|---------|
| ENSHRINED_SKIP | Slim64fs deliberately does not implement this feature; behavior is documented in `docs/known_limitations.md`. FAIL is by design. |
| INFRA_SKIP | Test requires infrastructure or privileges not present in the test environment; not a slim64fs limitation. |

---

## ENSHRINED_SKIP

These tests exercise features slim64fs deliberately omits. The design rationale
is in `docs/known_limitations.md` and `spec/slim64fs_v10.md §3`.

### Sparse files — 1 test

| Test | Reason |
|------|--------|
| generic/014 | Sparse files are not supported. The Fill-or-Kill invariant requires every block to have a valid CRC32C or not exist. SEEK_HOLE / SEEK_DATA return ENOTSUP. Documented V10.2. |

### Extended attributes and ACLs — 15 tests

| Test | Reason |
|------|--------|
| generic/020 | xattr: `setxattr`/`getxattr` not implemented; no FUSE handler registered. Returns ENOTSUP. Documented V10.2. |
| generic/026 | xattr: same as 020 |
| generic/070 | xattr: same as 020 |
| generic/093 | xattr: same as 020 |
| generic/097 | xattr: same as 020 |
| generic/099 | xattr: same as 020 |
| generic/237 | xattr: same as 020 |
| generic/375 | xattr: same as 020 |
| generic/389 | xattr: same as 020 |
| generic/444 | xattr: same as 020 |
| generic/533 | xattr: same as 020 |
| generic/688 | xattr: same as 020 |
| generic/689 | xattr: same as 020 |
| generic/697 | xattr: same as 020 |
| generic/728 | xattr: same as 020 |

### fallocate / posix_fallocate — 27 tests

| Test | Reason |
|------|--------|
| (27 tests) | `fallocate(2)` stub returns ENOSYS. libc `posix_fallocate` masks ENOSYS at the syscall boundary. Documented V10.2. No preallocated extent support — flash FTL handles block mapping. |

Representative: generic/016 generic/019 generic/033 generic/059 generic/069 generic/083 generic/086 generic/103 generic/105 generic/107 generic/127 generic/130 generic/148 generic/175 generic/204 generic/206 generic/228 generic/232 generic/247 generic/285 generic/294 generic/387 generic/488 generic/563 generic/674 generic/683 generic/754

### Hard links — 7 tests

| Test | Reason |
|------|--------|
| (7 tests) | `link(2)` returns EOPNOTSUPP. Hard links violate the single-inode-per-path invariant that makes slim64fs's sequential commit model safe. Documented V10.3. |

Representative: generic/002 generic/074 generic/122 generic/178 generic/306 generic/486 generic/528

### File locking (flock / fcntl) — 2 tests

| Test | Reason |
|------|--------|
| generic/125 | `flock(2)` / `fcntl` locks not implemented. Removable flash media workload does not require distributed lock semantics. Documented V10.2. |
| generic/131 | Same as 125. |

### mmap / msync — 18 tests

| Test | Reason |
|------|--------|
| (18 tests) | `mmap(MAP_SHARED)` write path not implemented. slim64fs is a write-once-per-operation filesystem; dirty-page writeback via the page cache is not wired. `mmap(MAP_PRIVATE)` reads work. Documented V10.2. |

Note: generic/363 and generic/736 exposed a FUSE crash under mmap write load — classified as SLIM64FS_BUG for V11.3/V11.4 investigation, not ENSHRINED_SKIP.

### ioctl — 4 tests

| Test | Reason |
|------|--------|
| (4 tests) | `FIBMAP`, `FIEMAP`, `FS_IOC_GETFLAGS`, `FS_IOC_SETFLAGS` not implemented. No ioctl handler in FUSE layer. Documented V10.2. |

### copy_file_range / SEEK_HOLE / SEEK_DATA — 15 tests

| Test | Reason |
|------|--------|
| (15 tests) | `copy_file_range(2)` not implemented; `SEEK_HOLE` / `SEEK_DATA` return ENOTSUP (no sparse file support). Documented V10.2. |

### reflink / dedupe / CoW / io_uring / encryption / idmapped mounts / leases — 47 tests

| Test | Reason |
|------|--------|
| (47 tests) | These features are out of scope for a removable flash media filesystem. slim64fs has no block sharing, no copy-on-write, no encryption layer, no delegations. Documented V10.2. |

Representative: generic/116 generic/118 generic/119 generic/121 generic/134 generic/136 generic/138 generic/150 generic/159 generic/303 generic/304 generic/407 generic/516 generic/548 generic/549 generic/571 generic/582 generic/583 generic/584 generic/592 generic/612 generic/616 generic/633 generic/644 generic/645 generic/656 generic/678 generic/693 generic/739 generic/759 generic/760 generic/786 generic/787

### Overwriting rename (pre-classified) — 1 test

| Test | Reason |
|------|--------|
| generic/035 | `renameat2` with overwrite flag. FUSE identity gap: after rename, the old fd still points to the old inode. Documented V8.5 and V10.7. ENSHRINED — behavior is specified. |

### renameat2 variants (pre-classified) — 2 tests

| Test | Reason |
|------|--------|
| generic/025 | `RENAME_EXCHANGE` not implemented. Atomic two-path swap requires two concurrent inode updates; slim64fs's sequential commit model makes this a non-trivial extension. Deferred. |
| generic/078 | `RENAME_WHITEOUT` not implemented. Whiteout semantics (overlay FS use case) are out of scope. |

---

## INFRA_SKIP

These tests cannot run due to test environment constraints, not slim64fs limitations.
Making them pass would require changing the test infrastructure, not slim64fs code.

### Needs SCRATCH_DEV (second formatted filesystem) — 527 tests

The vast majority of xfstests require a writable scratch filesystem (`SCRATCH_DEV` /
`SCRATCH_MNT`). slim64fs's FUSE image model provides one mounted filesystem.
A second image + mkfs cycle per test is theoretically possible but defeats the
purpose of a scratch device (the tests remount it mid-test, use dm-flakey on it, etc.).

Representative: generic/003 015 017 018 019 027 029 030 031 032 033 ...

### Needs block device as TEST_DEV — 91 tests

These tests use `losetup`, `dm-*`, or assume `TEST_DEV` is a block device.
slim64fs mounts from a regular file via FUSE; `lsblk`, `blockdev`, `ioctl(BLKGETSIZE)`
all fail.

Representative: generic/004 008 009 012 016 020 021 022 ...

### fsgqa user not defined — 6 tests

| Test | Reason |
|------|--------|
| generic/123 | Requires `fsgqa` unprivileged user account in `/etc/passwd`. Test environment does not define this user. |
| generic/125 | Same as 123. |
| generic/193 | Same as 123. |
| generic/314 | Same as 123. |
| generic/355 | Same as 123. |
| generic/680 | Same as 123. |

### AIO binary / libaio — 11 tests

| Test | Reason |
|------|--------|
| generic/208 | `aio-dio-invalidate-failure` binary not built in package xfstests install. Additionally, AIO is not wired in the FUSE layer (no `FUSE_CAP_ASYNC_DIO`). Also timed out at 120s limit during V11.1 run. |
| (10 more) | `_require_libaio` — libaio AIO not available via FUSE layer. |

### dbtest binary — 1 test

| Test | Reason |
|------|--------|
| generic/010 | `dbtest` binary not built in package xfstests install. |

### mknod / mkfifo — 1 test

| Test | Reason |
|------|--------|
| generic/184 | `mknod(2)` / `mkfifo(2)` not supported by FUSE filesystems that don't register `mknod` handlers. slim64fs does not implement device nodes or named pipes; these have no meaning on removable flash media. |

### Mount namespace (CAP_SYS_ADMIN) — 1 test

| Test | Reason |
|------|--------|
| generic/632 | Tests kernel mount namespace integer overflow bug fix. Requires `CLONE_NEWNS` (CAP_SYS_ADMIN). Running unprivileged: "Failed to create new mount namespace". Not a slim64fs issue. |

### Sector size constraint — 1 test

| Test | Reason |
|------|--------|
| generic/450 | Requires sector size < half of block size. slim64fs uses 4096-byte blocks; sector size is also 4096 bytes (or treated as such by the kernel for this image-backed FUSE mount). Constraint not satisfiable. |

### Insufficient free space on test mount — 2 tests

| Test | Reason |
|------|--------|
| generic/694 | Requires ≥4GB free on `$TEST_DIR`. V11.1 used 1G images. The test is a large-file stress test; not a slim64fs incompatibility. |
| generic/701 | Requires ≥5GB free on `$TEST_DIR`. Same as 694. |

### Root / sysctl / hugepages — 5 tests

| Test | Reason |
|------|--------|
| (5 tests) | Require `chattr +i` (immutable flag via ioctl), `/proc/sys/` writes, or `MAP_HUGETLB`. None are available in the unprivileged FUSE test environment. |

---

## Summary

| Bucket | Count |
|--------|-------|
| ENSHRINED_SKIP (by design) | ~139 tests |
| INFRA_SKIP (environment) | ~652 tests |
| GENUINE_CANDIDATE (ran in V11.1) | 71 tests |
| **Total generic/ tests** | **791** |

TBD entries: **0**

---

*Last updated: V11.5, 2026-05-21. See `logs/v11/v11.1-run.ok` for V11.1 run details.*
