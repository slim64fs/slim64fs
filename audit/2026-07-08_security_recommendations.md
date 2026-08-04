# Slim64FS Security Recommendations — 2026-07-08

Full manual source scan of `src/` (all 21 files, 8,600 physical lines) by Claude Fable 5.
Threat model used: **a hostile or corrupted removable-media image is the primary attack
surface** (that is the product: flash cards move between untrusted devices). Secondary
surfaces: the FUSE boundary (multi-user hosts), and operational misuse (double mount,
mkfs on live media).

Bottom line: **no memory-corruption bugs found.** Dirent, dirlog, extent-map, superblock
and commit parsing are consistently bounds-checked and CRC-gated. The real exposure is
**availability** (crafted images that hang or wedge a mount) and **operational integrity**
(nothing prevents two writers on one image). Findings ranked by severity.

Line references updated 2026-07-08 (evening) to match the tree after the O4/O5/O6/O8
optimization fixes landed.

**RESOLUTION 2026-07-09: all 13 findings fixed** (M1 via the quick `is_ancestor`
cap). Verified: `make test` 7/7 suites, `make verify` 77 PASS / 0 FAIL / 3 SKIP,
`tools/run_v9_ci.sh` PASS, plus targeted checks per finding (double-mount EBUSY,
mkfs EEXIST/--force, deep-path ops, mode/owner enforcement under
`default_permissions`, no ino recycling under a live handle, old-image
mount compatibility for the commit-CRC change).

## Estimated diff size per fix

Estimates assume the 2026-07-08 tree, count only `src/` changes (tests extra),
and none of them touch the on-disk format.

| ID | Finding                                          | Est. diff  | Status |
|----|--------------------------------------------------|------------|--------|
| H1 | dirlog `free_chain` cycle cap                    | +4 / −0    | FIXED  |
| H2 | flock mount exclusivity                          | +12 / −0   | FIXED  |
| M1 | tree-shape validation — quick (`is_ancestor` cap)| +4 / −1    | FIXED (quick variant) |
| M1 | tree-shape validation — full mount-time walk     | +40 / −0   | deferred (quick cap covers the hang) |
| M2 | hostile-name validation (dirent + dirlog replay) | +16 / −2   | FIXED  |
| M3 | ino-recycling fh aliasing (handle-refs pinning)  | +20 / −4   | FIXED  |
| M4 | force `default_permissions`                      | +6 / −1    | FIXED (plus caller-ownership at create/mkdir/symlink and mkfs root ownership, which it requires) |
| M5 | block-device size check at mount                 | +10 / −0   | FIXED  |
| M6 | 512-byte parent buffers → alloc splitter         | +30 / −40  | FIXED  |
| L1 | commit CRC over wire form                        | +3 / −1    | FIXED (legacy-compatible: wire + 4 pad bytes) |
| L2 | clamp mount-time allocations                     | +12 / −2   | FIXED  |
| L3 | `RWF_DSYNC` fallback                             | +10 / −0   | FIXED  |
| L4 | cache `S64_DEBUG_OPS` getenv                     | +7 / −3    | FIXED  |
| L5 | library-level format guard                       | +20 / −5   | FIXED (`s64_fs_format` refuses EEXIST; `s64_fs_format_force` for CLI --force) |

Behavioral notes from the fixes:
- `s64_fs_format` now refuses a valid existing filesystem with `EEXIST`;
  fixture tests that reformat in place were moved to `s64_fs_format_force`.
- New FUSE files/dirs/symlinks are owned by the caller (was uid 0) and the
  kernel enforces modes (`default_permissions` always on). Images formatted
  by older mkfs have a root dir owned by uid 0 — reformat or chown after
  mounting as root if the mounting user needs write access.
- `slim64fs-check` on a *mounted* image now fails with EBUSY (shared lock)
  instead of reading in-flight state — unmount first, as the gates already do.
- Unlink-while-open now keeps a mode-only orphan (same protocol as
  rename-overwrite) reclaimed at last close, instead of recycling the ino
  under a live handle.

---

## HIGH

### H1. `s64_dirlog_free_chain()` has no cycle guard — infinite loop on crafted/corrupt image

`src/s64_dirlog.c:330-356` — **est. +4/−0**

Every other dirlog chain walker caps depth at 4096 (`append_record` line 192,
`replay_dir` line 248, `chain_ok` line 314). `free_chain` walks `next` pointers
uncapped. `s64_fs_free_block()` is idempotent on already-free blocks (it just
clears the bit and returns 0, `src/s64_fs.c:1772-1801`), so a chain of CRC-valid
dirlog blocks forming a cycle (A→B→A) loops **forever**, and each iteration
flushes the entire allocation bitmap (see optimization report O3), grinding the
disk while holding the global FUSE mutex.

Reachable from: `rmdir` (`s64_vfs.c:2548`), rename-overwrite cleanup
(`s64_vfs.c:2731,2802`), and **every checkpoint** via
`s64_vfs_truncate_all_dirlogs` (`s64_vfs.c:464`) — i.e. any `fsync` after
mounting a crafted image wedges the mount.

Note: `s64_dirlog_chain_ok()` exists but is *not* called before `free_chain`.

**Fix (minimal):** mirror the siblings — `int depth = 0; ... if (++depth > 4096) { errno = EIO; return -1; }`
inside the while loop.

### H2. No mount exclusivity — two writable mounts silently corrupt an image

`src/s64_fs.c:1291-1376` (`s64_fs_open`) — **est. +12/−0**

No `flock`/`O_EXCL`/lockfile anywhere in `src/` (verified by grep). Two
`slim64fs-fuse` processes on the same image each hold a
private bitmap cache, inode-block cache, and allocation cursor; both run recovery
writes *at open* (`s64_recover_from_commit(fd, sb, 1)`). Cross-allocation and
lost updates are guaranteed, and CRC will not catch it (both writers produce
valid CRCs). Same hazard: running `mkfs.slim64fs`/`slim64fs-fsck` against a
mounted image.

**Fix:** in `s64_fs_open`: `flock(fd, LOCK_EX | LOCK_NB)` (fail with `EBUSY`);
`LOCK_SH` in `s64_fs_open_readonly`. Works for regular files and block devices,
zero format impact. `s64_fs_format` should take `LOCK_EX` too.

---

## MEDIUM

### M1. Crafted image can build directory parent cycles → `rename` hangs the mount

`src/s64_vfs.c:3311-3444` (load pass 2), `src/s64_vfs.c:821-826` (`s64_is_ancestor`)
— **est. +4/−1 (quick) or +40/−0 (full walk)**

Load assigns `child->parent` first-parent-wins from raw dirents and never
validates tree shape: no reachability-from-root check, no cycle detection, no
enforcement of the spec's depth ≤ 16, and a directory listed in two parents is
accepted. An image where dir A lists B and dir B lists A mounts cleanly (both
have non-NULL parents, so the orphan scan at `s64_vfs.c:3450` passes). A later
`rename` into that subtree calls `s64_is_ancestor`, which walks `parent`
pointers with no bound → infinite loop **while holding the global mutex** —
the whole mount is dead.

**Fix options (either suffices):**
- Bound `s64_is_ancestor` at 16 iterations (the spec's own depth limit) and
  return "is ancestor" (fail-safe EINVAL) on overflow. Cheapest (+4/−1).
- Better: after load, walk from root with a depth cap; any dir not reached
  exactly once gets `parent = NULL` (falls into the existing deferred-orphan
  policy). Also enforces depth ≤ 16 at mount, which is currently a documented
  constraint with no enforcement anywhere (~+40).

### M2. Dirlog replay accepts hostile names (`.`, `..`, embedded `/`)

`src/s64_vfs.c:1180-1252` (`s64_dirlog_replay_cb_apply`) — **est. +16/−2**

The dirent load pass explicitly skips literal `.` / `..` names
(`s64_vfs.c:3353-3356`), but dirlog replay upserts **any** validated-length
name straight into the in-memory directory: a crafted dirlog CREATE record can
insert a child named `..` (hijacks path resolution: `resolve_path` does a plain
dirent lookup per segment, so `/x/../y` resolves through the attacker's entry
to an arbitrary inode), or a name containing `/` (unreachable, undeletable
entry that still gets emitted to readdir). Neither layer rejects `/` or
embedded NUL in names read from disk.

**Fix:** one shared validator — reject namelen 0, `"."`, `".."`, any `/` or NUL
byte — applied in `s64_dirent_validate_record` (`src/s64_disk.c:216`) and at the
top of the replay callback.

### M3. Inode-number recycling aliases live FUSE file handles

`src/s64_vfs.c:78-94` (free-ino stack), `:2423-2428` (unlink recycles immediately),
`src/slim64_fuse.c:169-172` (`fi->fh` = ino), `src/s64_vfs.c:1388` (getattr-by-ino)
— **est. +20/−4 (defer variant); ~+30/−10 for generation stamps**

Sequence: open F (kernel holds `fh = ino 7`) → unlink F (ino 7 destroyed and
pushed to `free_inos`) → create G (pops ino 7). Now `fstat` on F's still-open
fd returns **G's** metadata, and F's eventual `release` runs
`s64_vfs_release_orphan(7)` against G (currently saved only by the
`din.links != 0` guard). No memory unsafety, but a stale handle observing an
unrelated file is an information-exposure and correctness hazard, and the
release-time guard is load-bearing by accident.

**Fix:** don't recycle an ino while a kernel handle may reference it — simplest
is to defer `s64_vfs_push_free_ino` for inos ever handed out via `fi->fh` until
release; or add a per-slot generation stamp in the entry and encode
`(gen << 48 | ino)` into `fi->fh`.

### M4. No permission model; `allow_other` would be full bypass

`src/slim64_fuse.c:562-585` (`s64_init`), whole VFS layer — **est. +6/−1**

The filesystem stores `uid`/`gid`/`mode` (including setuid/setgid bits —
`s64_vfs_chmod_disk` keeps the full 07777, `s64_vfs.c:3069`) but never checks
them: no `access` callback, no per-op uid checks, `default_permissions` is not
set (the test suite even relies on that, `tools/baby_xfstests.sh:1303`). Safe
today only because FUSE's default policy restricts the mount to the mounting
user. If anyone mounts with `-o allow_other` (root helper scripts, kiosk
setups), every local user gets unrestricted read/write on all files.

**Fix:** set `default_permissions` in the mount options from `main()` (kernel
then enforces the stored modes — zero code in the VFS), and document that
`allow_other` must be paired with it. Note that unprivileged FUSE mounts get
`nosuid,nodev` from the kernel; a root-initiated mount does not, so the stored
setuid bits matter there.

### M5. Block devices skip the size check at mount

`src/s64_fs.c:1057-1064` — **est. +10/−0**

`s64_validate_super_geometry` verifies
`st_size >= total_blocks * 4096` **only for `S_ISREG`**. Format was fixed in V14
to check block-device size (`s64_fs.c:1099-1108`), but open was not: a superblock
claiming more blocks than the device holds mounts fine and fails at runtime
mid-operation (asymmetric EIOs; fill-or-kill holds but the failure mode is
noisy and late, and `alloc` can hand out block numbers past the device).

**Fix:** in the `fstat` branch, for `S_ISBLK` use `lseek(fd, 0, SEEK_END)` (as
format already does) or `BLKGETSIZE64` and apply the same `required` check.

### M6. Fixed 512-byte parent-path buffers reject legal deep paths (with stale errno)

`src/s64_vfs.c:1900, 2155, 2611-2612, 2944` and `src/slim64_fuse.c:301`
— **est. +30/−40 (net −10)**

Spec limits are 255-byte names × depth 16 → legal paths up to ~4 KB. But
`write_file_disk`, `mkdir_disk`, `rename_disk`, `symlink_disk` and the FUSE
`mkdir` parent helper all use `char buf[512]`; any operation whose *parent
path* is ≥ 512 bytes fails — several via bare `return -1` with **stale errno**
(e.g. `s64_vfs.c:1905`, `2160`), which `s64_errno_result()` then converts to a
random errno. `unlink`/`rmdir` already use the heap variant
(`s64_split_parent_base_alloc`) — the fix is to use it everywhere, which
deletes more boilerplate than it adds.

Not attacker-exploitable, but it is a silent functional hole in the supported
namespace and an errno-hygiene bug.

---

## LOW

### L1. Commit-record CRC computed over the in-memory struct, not the wire form

`src/s64_fs.c:132-136` — **est. +3/−1**

`s64_commit_crc` CRCs `&tmp, sizeof(tmp)` (104 bytes:
100 wire bytes + 4 padding). The superblock (`s64_super_crc`, `s64_fs.c:985`)
and txn header (`s64_txn.c:26`) were both converted to serialize-then-CRC in
V14; the commit record was missed. Consequences: CRC depends on host struct
layout/endianness (BE-written images unreadable on LE and vice versa), and the
CRC silently covers 4 padding bytes. Padding is always memset-zeroed today, so
this is latent, not live.

**Fix:** `uint8_t w[S64_DISK_COMMIT_SIZE]; s64_commit_encode(w, &tmp); return s64_crc32c(0, w, sizeof w);`
Byte-identical on LE hosts → no format bump, same trick as the txn fix.

### L2. Mount-time allocations sized by unvalidated inode fields

`src/s64_vfs.c:3321` (dir payload `malloc(dir_size)`), `:3184` (symlink payload)
— **est. +12/−2**

Sizes come straight from the (CRC-protected but
attacker-writable) inode table before any cross-check against extent coverage.
A claimed multi-GB directory size triggers a huge overcommit alloc and a
page-touching read loop before extent validation finally EIOs. Graceful
degradation exists (`malloc` failure → dir treated empty), but it's an easy
memory-pressure DoS at mount.

**Fix:** before allocating, clamp: `s64_data_blocks_for_size(din.size)` must be
≤ the blocks actually reachable from the (validated) extent map / `first_block`
run; reject or truncate otherwise. Symlinks: clamp to `S64_BLOCK_DATA_SIZE`
(the create path already enforces that limit, `s64_vfs.c:2939`).

### L3. `RWF_DSYNC` write has no fallback

`src/s64_fs.c:214-224` — **est. +10/−0**

`pwritev2(..., RWF_DSYNC)` fails with
`EOPNOTSUPP`/`EINVAL` on some kernels/filesystems hosting the image file; every
file/dir create then fails (`s64_fs_write_inode_dsync` is on the create path).
Robustness, not security. **Fix:** on `EOPNOTSUPP`, fall back to
`pwrite + fdatasync` once and remember.

### L4. Debug-ops logging leaks paths and caller identity; env checked per op

`src/slim64_fuse.c:330-336, 349-355, 369-375` — **est. +7/−3**

With `S64_DEBUG_OPS` set, full
paths + pid/uid/comm of every caller go to stderr (often captured in shared
logs). Also `getenv` runs on every unlink/rmdir/rename even when disabled.
Cache the flag like `s64_debug_enabled()` does; document the logging exposure.

### L5. Library-level format is unconditionally destructive

`src/s64_fs.c:1085-1086` — **est. +20/−5**

`s64_fs_format` opens any regular path with
`O_CREAT|O_TRUNC` and never looks at existing content; the only guard is the
mkfs CLI `--force` flag. Combined with H2 (no lock), formatting a mounted image
is possible. The H2 flock plus a "refuse if valid superblock present unless
forced" check in the library would close this.

---

## Deviations worth documenting (not fixing)

- **Unlink-while-open frees data immediately** (`s64_vfs.c:2409-2428`) and
  path-based read/write means open fds lose access (ENOENT). Orphan keep-alive
  exists only for rename-overwrite. If this is the intended enshrined POSIX
  deviation, make sure `docs/known_limitations.md` says *unlink*, not just
  rename-over.
- ~~**Depth ≤ 16 is a spec constraint with zero runtime enforcement**~~
  **RESOLVED 2026-07-09:** writer-enforced at `mkdir` (`S64_DIR_DEPTH_MAX`,
  `ENAMETOOLONG`; baby_xfstests 106). Readers tolerate deeper foreign trees by
  design; the rename edge is enshrined in `docs/known_limitations.md`.

## What's already good (keep it that way)

- All on-disk parsing goes through explicit LE decoders; no struct-punning of
  wire data (`_Static_assert`s enforce wire sizes).
- `s64_dirent_validate_record` and the dirlog record validator are strict
  (reclen/namelen/type/offset all range-checked) — the M2 gap is name *content*,
  not bounds.
- Extent ranges validated against `[alloc_start, alloc_end)` on both decode and
  encode paths; overflow-block counts capped.
- No recursion anywhere on untrusted data; chain walks (except H1) depth-capped.
- Full-length pread/pwrite wrappers with EINTR handling; short-read → error.
- Superblock geometry cross-validation is thorough (layout arithmetic re-derived
  and compared field by field).
