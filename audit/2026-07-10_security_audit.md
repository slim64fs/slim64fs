# Slim64FS Security and Integrity Audit - 2026-07-10

Scope: manual review of all 21 files under `src/`, strict GCC/Clang builds,
clang-tidy/scan-build, unit and phase-7 tests, and sanitizer/Valgrind runs. The
2026-07-08 audit was treated as historical input; resolved findings were
verified against the current tree rather than repeated as new work.

## Resolution summary

| ID | Severity | Finding | Status |
|----|----------|---------|--------|
| S1 | High | unlink/rmdir/rename-overwrite freed blocks before retiring inode pointers | Fixed |
| S2 | High | FUSE advertised `HANDLE_KILLPRIV` without clearing setuid/setgid | Fixed |
| S3 | Medium | rename-overwrite retained replaced inodes indefinitely when no handle was open | Fixed |
| S4 | Medium | checkpoint generation selection failed across 32-bit rollover | Fixed |
| S5 | Low | `chown(..., -1, ...)` overwrote the supposedly unchanged owner/group | Fixed |
| S6 | Low | failed `O_TRUNC` leaked an inode handle pin | Fixed |
| S7 | Low | failed staged creates consumed inode numbers for the rest of the mount | Fixed |
| S8 | Low | `UTIME_NOW`/`UTIME_OMIT` were stored as unsigned timestamp values | Fixed |
| O4 | Medium | non-force format could truncate a random pre-existing file/symlink target | Fixed |
| O1 | High | mount loader could allocate attacker-sized directory payloads and silently expose non-empty directories as empty | Quick mitigation fixed (fail-closed strict mount path); full streaming rewrite still open |
| O5 | Medium | superblock rewritten in place at every checkpoint with no redundant copy | Fixed V14.2 (2026-09-24): superblock no longer rewritten after format |

## Estimated implementation size

Estimates are production-source LOC in `+added/-removed` form. Tests, audit
text, formatting-only changes, and generated files are excluded. Fixed-item
estimates describe each change in isolation and are not additive because S1 and
S3 share the overwrite-retirement helper. The combined source diff for this
pass is `+123/-73`.

| ID | Estimated LOC | Confidence | Notes |
|----|---------------|------------|-------|
| S1 | ~`+45/-35` | High | Tombstone ordering across unlink, rmdir, rename, and dirlog cleanup |
| S2 | ~`+2/-0` | High | Disable one negotiated FUSE capability plus comment |
| S3 | ~`+25/-5` | Medium | Isolated reclamation logic; shares most of S1's helper |
| S4 | ~`+11/-3` | High | Serial comparator and two commit-selection call sites |
| S5 | ~`+3/-2` | High | Preserve uid/gid sentinel fields |
| S6 | ~`+5/-5` | High | Move handle pin after successful truncate |
| S7 | ~`+8/-0` | High | Recycle staged inode numbers on every failure path |
| S8 | ~`+25/-5` | High | Resolve NOW/OMIT, validate timestamps, and set ctime correctly |
| O1 | ~`+90/-25` | Low | Robust streaming parser; fail-closed quick mitigation is ~`+18/-8` |
| O2 | ~`+85/-10` | Medium | Parent/reference accounting, cycle/type/duplicate validation |
| O3 | ~`+110/-25` | Medium | By-inode read/write/truncate/setattr APIs and FUSE routing |
| O4 | ~`+24/-8` | High | `lstat`/`O_NOFOLLOW`, existing-file refusal, post-open `fstat` |
| O5 | ~`+180/-35` | Low | Redundant superblock protocol, recovery selection, format migration (actual V14.2 fix: ~`+6/-20`, removed the rewrite instead) |

### S1. Referenced blocks could be returned to the allocator

`s64_vfs_unlink_disk`, `s64_vfs_rmdir_disk`, and both rename-overwrite paths
returned file/directory data blocks to the bitmap before the inode pointer was
durably retired. A crash in that interval could leave an inode referencing a
block subsequently allocated to another object. The fix publishes a tombstone
or pointer-detached directory inode first; cleanup failure after that point is
treated as an fsck-recoverable leak. `s64_dirlog_free_chain` now detaches its
head once before freeing the chain instead of rewriting the same inode per
block.

### S2. setuid/setgid killpriv delegation mismatch

libfuse enables `FUSE_CAP_HANDLE_KILLPRIV` by default when supported, making the
filesystem responsible for clearing privilege bits after write, truncate, and
chown. Slim64FS did not do so. The frontend now disables that delegation, so the
kernel performs the clearing. This matters most for root-initiated mounts that
are not forced `nosuid`.

## Open findings

### O1. Mount loader can allocate attacker-sized directory payloads (High) — Quick mitigation fixed, full fix still open

`s64_vfs_load_from_fs` accepts any directory size up to the entire allocatable
region, allocates it as one buffer, and treated allocation/read failure as an
empty directory. A crafted but CRC-consistent image can cause severe memory
pressure; under allocation or read failure the mount could expose a non-empty
directory as empty, after which namespace mutations risk data loss.

The full fix (streaming/validating directory blocks instead of materializing
the full payload in one buffer) remains open. The cheap fail-closed mitigation
is done: the loader (`src/s64_vfs.c`) is now `s64_vfs_load_from_fs_impl(vfs, fs,
strict)`, gated behind two public entry points —

- `s64_vfs_load_from_fs()` — unchanged tolerant behavior (`strict=0`): an
  oversized/unreadable directory is skipped and loading continues. `fsck`,
  `slim64fs-check`-adjacent tooling, and the rollback/txn test harnesses all
  call this form, since diagnosing and repairing corruption requires being
  able to open a corrupted image in the first place (see `slim64fs_fsck.c`,
  `tests/slim64fs_fsck_v6_2_1_test.c` test6, which flips CRC on the root
  directory's data block and expects `fsck --repair --force` to still
  succeed).
- `s64_vfs_load_from_fs_strict()` — new (`strict=1`): the same oversized-size
  clamp against `alloc_len`, but on clamp violation, allocation failure, or
  read failure it aborts the whole mount (`goto fail`) instead of silently
  treating the directory as empty. The FUSE mount path
  (`src/slim64_fuse.c`) now calls this strict form exclusively, since it is
  the only caller that must not tolerate a silently-emptied directory.

Net effect: a corrupted/hostile image can no longer cause the *trusted* FUSE
mount to present a non-empty directory as empty and risk data loss on a
subsequent write into it — the mount now refuses outright — while `fsck`'s
ability to open and repair a damaged image is unchanged.

### O2. Loaded namespace shape is not fully validated (Medium)

Directory records are validated individually, but load does not reject a
directory inode referenced by multiple parents, duplicate inode references, or
parent cycles. The 4,096-step ancestry cap prevents an infinite rename walk but
does not restore tree semantics.

Recommended fix: maintain parent/reference counts during load; require exactly
one parent for every reachable non-root directory, reject cycles, validate
dirent type against inode type, and reject duplicate names rather than silently
upserting them.

### O3. Open file data I/O remains path-based (Medium)

FUSE stores the inode in `fi->fh`, but read, write, truncate, chmod, and chown
resolve the supplied path instead. Rename/unlink while open can therefore fail
or act on a later object occupying the old path. `getattr` and directory reads
already have inode-handle paths; file data operations need equivalent by-inode
entry points.

### O4. Non-force format can destroy an existing non-Slim64FS file (Medium) — Fixed

`s64_fs_format` refused an existing valid Slim64FS image but truncated any other
regular file. A wrong path or symlink race could therefore destroy unrelated
data without the explicit force API.

Fixed in `s64_fs_format_impl` (`src/s64_fs.c`): the pre-open `stat()` result is
now retained, the non-block-device path is opened with `O_NOFOLLOW` (refusing a
symlinked target outright), and — unless the caller passed `force` — any
pre-existing regular file is refused with `EEXIST`, not just ones with a valid
Slim64FS superblock. `mkfs.slim64fs` without `--force` against a non-image file
now exits 3 ("overwrite refused") and leaves the file's content untouched;
`--force` still formats normally.

### O5. Superblock publication has no redundant recovery copy (Medium, design) — Fixed (V14.2, 2026-09-24)

Fixed by removing the write instead of adding a copy: the checkpoint no longer
rewrites the superblock. Its only mutable fields (generation, slot hint) are
advisory, and open derives both from the commit records, so the superblock is
immutable after format and a crash cannot tear it. The four tools that flagged
superblock/commit generation mismatch as corruption no longer do.

Original finding:

Checkpoint commit records are dual-slot, but the superblock generation/hint is
updated in place in the first 128 bytes. A torn superblock fails CRC before
commit recovery can run. Either add dual superblock slots or make mount able to
recover geometry from a separately CRC-protected immutable format header.

## Residual risk

CRC32C detects corruption but does not authenticate hostile images. Mounting an
untrusted image should therefore remain an explicitly privileged operation even
after the parser hardening above.
