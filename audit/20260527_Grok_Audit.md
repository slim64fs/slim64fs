**FULL BUG LIST for Slim64FS** (as of the provided codebase)

I performed a systematic review of all ~19 files / 7k LOC. Issues are grouped by severity and category.

### 1. Critical / Likely to Cause Data Loss or Corruption

**1.1 Global Mutex + Reentrancy / Deadlock Risk (High Impact)**  
- Single `pthread_mutex_t lock` in `slim64_fuse.c` wraps **every** FUSE callback.  
- `s64_fsync` → `s64_vfs_flush_all_dirty_dirs` does heavy I/O (multiple `s64_fs_write_inode`, block writes).  
- During this, FUSE kernel can issue reentrant calls (getattr, readdir, statfs on the same mount) → **deadlock**.  
- `s64_getattr_by_ino` (used by fstat) and release paths also hit under lock.  
- **Fix needed**: Finer-grained locking or async checkpoint thread.

**1.2 Incomplete Dirlog Replay & Recovery**  
- `s64_vfs_load_from_fs` + dirlog replay has gaps in orphan/parent pointer restoration.  
- Rename replay (`S64_DIROP_RENAME_FROM/TO`) can leave dangling references or duplicate names.  
- Crash between dirlog append and inode update → dirent pointing to deleted (mode=0) inode.  
- `s64_debug_inode_death_precheck` catches some cases but is debug-only.

**1.3 Transaction / Durability Holes (Option A)**  
- No real atomicity for multi-block operations (extend/rewrite).  
- Some error paths in `s64_fs_extend_file` and `s64_fs_write_file_simple` free blocks but leave inode pointing to them (or vice versa).  
- `s64_fs_write_inode_dsync` is used in some places but not consistently before dirlog appends.  
- Checkpoint can be called with dirty dirs remaining (despite checks).

**1.4 Extent Map Rollback Failures**  
- Overflow extent block often **not freed** on allocation failure paths.  
- `s64_bitmap_clear_ranges` called inconsistently.  
- `s64_fs_reconcile_bitmap` exists but is never invoked on mount/recovery.

### 2. Serious Correctness & Race Issues

**2.1 Namespace Mutation Races**  
- Children array is kept sorted with binary search (`s64_find_dirent_index`).  
- Mutations (`upsert`/`remove`) during `readdir_offset` (which uses cookie-based offsets) can cause **skipped entries, duplicates, or ENOENT** on valid paths.  
- `s64_vfs_rename_disk` does not fully protect against concurrent lookup/unlink.

**2.2 Orphan / Unlink Races**  
- `s64_vfs_release_orphan` races with concurrent unlink.  
- nlink=0 handling is fragile; open-unlinked files can leak or cause double-free.

**2.3 Path Splitting Inconsistencies**  
- Multiple implementations (`s64_parent_path`, `s64_split_parent_base`, `s64_split_parent_base_alloc`, `s64_path_split_next`) with slightly different edge-case handling (root, trailing slash, ENAMETOOLONG).

**2.4 ENOTEMPTY Robustness**  
- Heavy debug code around `rmdir` suggests frequent "ghost children" bugs (survivors after delete).  
- Trace ring and classification functions indicate the author knows this area is problematic.

### 3. Security / Reliability Issues

- **Symlink target** written without length validation or sanitization.  
- No real permission enforcement in VFS layer (kernel FUSE does some, but bypassable).  
- TOCTOU in create/rename paths.  
- Debug `fprintf` calls in hot paths (`unlink`, `rmdir`, `rename`) — can slow down or fill logs under load.  
- `s64_get_caller_info` opens `/proc/<pid>/comm` on every unlink/rmdir/rename — expensive and racy.

### 4. Performance & Resource Issues

- Single global lock → no parallelism at all.  
- Directory flush on every `fsync` (even for unrelated files).  
- `s64_vfs_flush_all_dirty_dirs` walks entire inode hash table.  
- Extent allocation is first-fit with poor coalescing in some paths.  
- Inode cache is per-block but invalidated frequently.

### 5. Minor / Cleanliness Issues

- Lots of duplicated path logic.  
- Magic numbers and inconsistent error handling.  
- Debug-only asserts and dumps left in production paths.  
- Missing `fsck`-style consistency checker.  
- `s64_fs_validate` is basic; doesn't check dirlog chains fully.  
- Some `calloc`/`realloc` without proper zeroing or overflow checks.  
- Unused files (`s64_alloc.c/h`) suggest abandoned allocation redesign.

### Summary Severity
- **Showstoppers (must fix before real use)**: 1.1, 1.2, 1.3  
- **High risk under load/crashes**: 2.x series  
- **Polish / future-proofing**: 3–5

This is a very ambitious and well-structured hobby FS — far beyond typical "toy" filesystems. The dirlog + Option A design is genuinely clever. With targeted fixes (especially locking and replay robustness), it could be quite solid.

Would you like:
1. Prioritized fix patches / code suggestions for the top 5 issues, or
2. Deep dive on one subsystem (e.g. rename + dirlog correctness)?

Let me know how you'd like to proceed.