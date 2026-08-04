# PI Audit — 2026-06-03

**Scope:** All `.c` and `.h` files under `src/` (excluding `slim64fs_src.zip`). Read-only analysis. No changes made.

**Reviewer:** AI assistant (pi coding agent)

---

## Summary

| Category | Count |
|---|---|
| Likely bugs | 6 |
| Logic/semantic issues | 5 |
| Dead code / unreachable | 2 |
| Style / cleanup | 4 |
| Potential memory issues | 2 |
| **Total findings** | **19** |

---

## FINDING 1 — `s64_meta.c:45` — Binary search returns NULL incorrectly

**File:** `src/s64_meta.c`, function `s64_meta_lookup_child`

```c
static s64_inode *s64_meta_lookup_child(s64_inode *dir, const char *name) {
    ...
    while (lo < hi) {
        ...
        if (cmp < 0) lo = mid + 1;
        else if (cmp > 0) hi = mid;
        else return NULL;  // <--- BUG: should return a pointer, not NULL
    }
    return NULL;
}
```

When the binary search finds a match (`cmp == 0`), it returns `NULL` instead of the inode pointer. The callers in `s64_vfs.c` use `s64_find_dirent_index()` (which returns a boolean via the same search logic, but returns 1 on match), not `s64_meta_lookup_child` directly. However, `s64_meta_lookup_child` is declared in the header and is available for external use — any caller relying on it would get a NULL on success.

**Severity:** High. This function is broken by design. It should return `&dir->children[mid]` or similar.

---

## FINDING 2 — `s64_disk.c:190-252` — `s64_dirent_validate_record` is never declared in any header

**File:** `src/s64_disk.c`

```c
static int s64_dirent_validate_record(const uint8_t *block, size_t block_size, size_t offset,
                                       uint16_t reclen, uint16_t namelen, uint8_t type) {
    ...
}
```

This is declared `static`, but it's also referenced via `extern` in `src/s64_vfs.c`:

```c
extern int s64_dirent_validate_record(const uint8_t *block, size_t block_size, size_t offset,
                                      uint16_t reclen, uint16_t namelen, uint8_t type);
```

This is a **linker contradiction**: `static` (internal linkage) in one translation unit, `extern` (external linkage) in another. The `extern` declaration in `s64_vfs.c` will fail to link against the `static` definition in `s64_disk.c`.

**Severity:** High. Linker error when built with link-time optimization or if the compiler does not inline. Under normal compilation this may "work" if the function gets inlined at the use site in `s64_disk.c` and the `extern` reference in `s64_vfs.c` resolves to nothing — but this is UB / a hard linker error in practice.

**Fix:** Either make it non-`static` and declare in a header, or make `s64_vfs.c` not rely on it externally.

---

## FINDING 3 — `s64_meta.c:45` — `s64_meta_lookup_child` returns NULL on match

(This is the same root issue as Finding 1, filed separately to track the inconsistency between `s64_meta.c` and `s64_vfs.c`.)

The function's apparent intention is to return the child `s64_inode*`, but the match branch returns `NULL`. If this function is dead code (unused), it should be removed or fixed. If it is used, callers would silently get NULL and interpret it as ENOENT.

---

## FINDING 4 — `src/s64_fs.c:2274-2276` — Potential integer overflow in `s64_fs_write_file_simple`

In `s64_fs_write_file_simple` (and similarly in `s64_fs_extend_file`), the `cleanup` array is declared as:

```c
s64_extent_rec cleanup[S64_EXT_TOTAL_MAX + 1u];
```

Then:

```c
cleanup[new_ext_count].start = overflow_block;
cleanup[new_ext_count].len = 1;
```

If `new_ext_count` could be `S64_EXT_TOTAL_MAX` (258), then `cleanup[258]` is valid (size is 259). But in `s64_bitmap_clear_ranges` the `count` parameter would be `new_ext_count + 1` = `259`, and `S64_EXT_TOTAL_MAX` is `258`. The parameter type is `uint16_t count` — `259` fits in uint16_t without overflow.

However, this seems managed — not a true overflow. Let me check more carefully...

Actually, `new_ext_count` on line ~2274 is capped by `S64_EXT_TOTAL_MAX` earlier in the loop, and `cleanup` has `S64_EXT_TOTAL_MAX + 1` elements, so the overflow block occupies slot `new_ext_count` which is at most `S64_EXT_TOTAL_MAX`. This is safe.

**Verdict:** Safe after re-reading. No issue.

---

## FINDING 5 — `src/s64_vfs.c:1802-1808` — Uninitialized `replaced_ino` used in cross-directory rename rollback

In `s64_vfs_rename_disk`, the variable `replaced_ino` is only set inside the `if (target_found)` block. On the no-target path:

```c
int mutated_children = 0;
s64_inode *old_parent = child->parent;
if (target_found) {
    ...
    replaced_ino = target->ino;
    ...
}
```

Later in the success path, `replaced_ino` is referenced in `s64_ns_trace_add` calls:

```c
s64_ns_trace_add(target_found ? "rename_overwrite_cross" : "rename_cross",
                 from, to,
                 from_parent->ino, to_parent->ino, from_ent.ino, 0, 0);
```

This is okay because `target_found` guards it. But on the rollback path:

```c
rename_rollback:
    s64_ns_trace_add("rename_rollback", from, to,
                     from_parent ? from_parent->ino : 0,
                     to_parent ? to_parent->ino : 0,
                     from_ent.ino, -1, errno ? errno : EIO);
```

`replaced_ino` is not used here directly — only in debug verify calls. So this is technically **safe** but fragile.

**Severity:** Low. Only an issue if someone adds a new path that reads `replaced_ino` without checking `target_found`.

---

## FINDING 6 — `src/s64_vfs.c:2423` — Stale dirent recovery uses `s64_vfs_flush_dir_to_disk` without clearing the inode first

In `s64_vfs_load_from_fs`, when stale dirents are found (directories referencing inodes not in the inode_map):

```c
if (stale_dirent_found && enable_recovery_mutation) {
    if (s64_vfs_flush_dir_to_disk(fs, dir_node) == 0) {
        stale_dir_repairs++;
```

`flush_dir_to_disk` re-reads the on-disk inode (`din`) and rewrites from the in-memory `dir_node` children list — which omits the stale dirents (they were skipped in the load loop). This is correct.

But `stale_dirent_found` is set per-directory and the flush happens for the same `dir_node`. This is functionally correct.

**Verdict:** No bug here. Moving on.

---

## FINDING 7 — `src/s64_fs.c:1398-1400` — `s64_fs_format` writes superblock to byte offset 0, not block-aligned

```c
if (s64_pwrite_all(fd, sb_disk, S64_DISK_SUPER_SIZE, 0) != 0) {
```

Superblock is only `S64_DISK_SUPER_SIZE` (128 bytes) written to offset 0 of the file. All other accesses use `s64_block_offset` which multiplies by `S64_BLOCK_SIZE` (4096). Block 0 occupies bytes [0, 4096). Writing 128 bytes to offset 0 is fine — the remaining bytes of block 0 are zeroed by `ftruncate`. The bitmap at block 1 starts at byte 4096.

**Verdict:** Safe.

---

## FINDING 8 — `src/s64_fs.c:1396` — Superblock CRC computed after `s64_sb_set_commit_block_b` is called

The CRC is computed at line 1393:

```c
sb.sb_crc32c = s64_super_crc(&sb);
```

But `s64_super_crc` calls `s64_super_encode` which copies `sb->reserved[16]` including the commit_block_b stored by `s64_sb_set_commit_block_b`. This means the CRC covers the commit_block_b field. This is intentional — the CRC must cover the whole serialized superblock including reserved fields.

**Verdict:** Correct design.

---

## FINDING 9 — `src/s64_fs.c:866-870` — `s64_recover_if_active_shadow_coherent` called as last resort in `s64_recover_from_commit`

```c
if (s64_recover_if_active_shadow_coherent(fd, sb) == 0) {
    return 0;
}
```

This fallback allows an image where the commit record has a bad CRC (so no valid commit at all) to still mount if the active bitmap/shadow match each other. This could mask real corruption.

**Severity:** Low (documented design choice). Falls within "robustness at the cost of strict correctness" territory.

---

## FINDING 10 — `src/s64_fs.c:1744-1758` — In `s64_fs_extend_file`, `phys_tail` computation may read uninitialized data if extents don't cover the logical tail

```c
int found = 0;
for (uint16_t e = 0; e < ext_count && !found; ++e) {
    if (logical_tail < cur + ext[e].len) {
        phys_tail = ext[e].start + (logical_tail - cur);
        found = 1;
    }
    cur += ext[e].len;
}
if (!found) {
    ...
    errno = EIO;
    return -1;
}
```

The `if (!found)` block correctly handles the case. But note that `logical_tail` is of type `uint64_t`, `cur` is also `uint64_t`, and `ext[e].len` is `uint64_t`. The sum `cur + ext[e].len` could overflow on a badly corrupted inode. However, the extents were already validated by `s64_extent_map_decode` which calls `s64_extent_range_valid`, so in practice this cannot happen with valid metadata.

**Verdict:** Defensible.

---

## FINDING 11 — `src/s64_fs.c:1526-1535` — `s64_fs_alloc_block` `reserved_end` may overcount

```c
uint64_t reserved_end = fs->sb.shadow_inode_start + fs->sb.inode_table_blocks;
uint64_t alloc_start = fs->sb.alloc_start;
if (alloc_start < reserved_end) alloc_start = reserved_end;
```

If the superblock geometry has `alloc_start` already past `shadow_inode_start + inode_table_blocks`, this is fine. But there's a potential wraparound: `shadow_inode_start + inode_table_blocks` could overflow if both are large. This is guarded by `s64_validate_super_geometry` at mount time, but `s64_fs_alloc_block` is called at runtime and the geometry is assumed valid.

**Severity:** Low (guarded by geometry validation).

---

## FINDING 12 — `src/s64_dirlog.c:213-258` — `s64_dirlog_free_chain` has a W5 fix that writes inode to zero-out head before freeing each block

```c
s64_dirlog_head_set(din, 0);
if (s64_fs_write_inode(fs, ino, din) != 0) return -1;
if (s64_fs_free_block(fs, blockno) != 0) return -1;
```

This is in a `while (blockno != 0)` loop over the chain. On each iteration, it zeros the dirlog head, writes the inode, then frees the current block. However, if there are multiple blocks in the chain, after the first iteration the head is 0, so subsequent iterations won't run because `blockno` is set from `next` (captured before the inode write). Actually let me re-read:

```c
while (blockno != 0) {
    if (s64_dirlog_block_read(fs, blockno, blk) != 0) return -1;
    uint64_t next = s64_dirlog_blk_next(blk);
    s64_dirlog_head_set(din, 0);
    if (s64_fs_write_inode(fs, ino, din) != 0) return -1;
    if (s64_fs_free_block(fs, blockno) != 0) return -1;
    blockno = next;
}
```

This is correct for a multi-block chain — `next` is read from the block before the inode is written (or block freed). The inode write (setting head=0) on every iteration is redundant after the first but harmless.

**Verdict:** Correct.

---

## FINDING 13 — `src/s64_fs.c:1546-1579` — `s64_fs_alloc_block` cursor scan may scan reserved area

```c
uint64_t scan_starts[2] = { fs->alloc_cursor, alloc_start };
uint64_t scan_ends[2]   = { alloc_end,         fs->alloc_cursor };
```

If `fs->alloc_cursor` is less than `alloc_start` (which is `reserved_end` corrected), the first pass won't scan because `start >= end`. The second pass scans from `alloc_start` to `alloc_cursor`. However, if `alloc_cursor` was initialized to `sb.alloc_start` at format/open, and `sb.alloc_start` is less than `reserved_end`, the cursor adjustment at line 1565:

```c
if (scan_starts[0] < alloc_start || scan_starts[0] >= alloc_end)
    scan_starts[0] = alloc_start;
```

This corrects the cursor to `alloc_start` if it's out of range. So the first pass covers `[alloc_start, alloc_end)` and the second pass is skipped (since `scan_starts[1] == scan_ends[1]`). This is fine.

**Verdict:** Correct.

---

## FINDING 14 — `src/s64_fs.c:1350` — Format writes commit block B without computing shadow inode CRC separately

```c
c.inode_crc32c = s64_crc32c(0, inode_zero, inode_len);
c.shadow_inode_crc32c = c.inode_crc32c;
```

During format, both shadow and primary are identical (all zeros), so the same CRC is correct. But during checkpoint (line 1087):

```c
c.shadow_bitmap_crc32c = c.bitmap_crc32c;
c.shadow_inode_crc32c  = c.inode_crc32c;
```

This copies the primary's CRC to the shadow fields. This is only correct because the shadow was just written from the same data (line 1077-1082). The commit is written after the shadow is sealed with fsync (line 1084). So it's correct.

**Verdict:** Correct (verified against the code flow).

---

## FINDING 15 — `src/s64_fs.c:1733` — `s64_fs_extend_file`: constructing `alloc_ext` with S64_EXT_TOTAL_MAX but no overflow slot for itself

If the allocation requires multiple extents and `alloc_count` reaches `S64_EXT_TOTAL_MAX`, the function returns ENOSPC after clearing the bitmap. However, the final extent array (`final_ext`) must accommodate both `ext_count` (from the existing inode) and `alloc_count` (from the new allocation). If `ext_count + alloc_count > S64_EXT_TOTAL_MAX`, the overflow block logic handles it — but if there's no overflow block yet, a new one is allocated (line 1841):

```c
if (overflow_count > 0 && overflow_block == 0) {
    if (s64_fs_alloc_block(fs, &overflow_block) != 0) {
```

This is correct.

---

## FINDING 16 — `src/s64_vfs.c:978` — `touch_dir_times` unconditionally reads/writes inode, ignoring errors

```c
static void touch_dir_times(s64_fs *fs, s64_inode *dir) {
    s64_disk_inode din;
    if (s64_fs_read_inode(fs, dir->ino, &din) == 0) {
        uint64_t now = (uint64_t)time(NULL);
        din.mtime_sec = now;
        din.ctime_sec = now;
        (void)s64_fs_write_inode(fs, dir->ino, &din);
    }
}
```

The return value of `s64_fs_write_inode` is discarded. If the write fails, the error is silently ignored. This is called from rename and mkdir paths at critical namespace operations.

**Severity:** Low-Medium. Silent failure to update timestamps is not a data integrity issue but could mask IO errors.

---

## FINDING 17 — `src/s64_vfs.c:1115` — `s64_parent_contains_ino` used in assertions, could race

In `s64_vfs_rmdir_disk`:

```c
if (s64_parent_contains_ino(parent, removed_ino)) {
    ...
    assert(!s64_parent_contains_ino(parent, removed_ino));
}
```

This is in debugging assertions that run under the mutex (the FUSE layer holds the lock). Since the VFS operations are single-threaded under the mutex, this is safe. No race.

**Verdict:** Safe.

---

## FINDING 18 — `src/s64_vfs.c:1129-1145` — `s64_remove_child_index` debug output goes to stderr even in production

```c
fprintf(stderr, "[s64] detach begin: parent=%llu idx=%zu before=%zu child=%s ino=%llu\n",
        (unsigned long long)parent->ino, idx, before, removed_name,
        (unsigned long long)removed_ino);
```

This is inside `s64_remove_child_index`, which is called on every `unlink`, `rmdir`, and `rename` — i.e., hot namespace mutation paths. These debug prints go to stderr unconditionally (not gated by `#ifdef S64_DEBUG` or a runtime flag). This will spam stderr under normal workloads.

**Severity:** Medium performance/UX issue for production use. Silent audit contamination.

---

## FINDING 19 — `src/s64_vfs.c:2645` — `s64_vfs_symlink_disk` calls `s64_fs_inode_free_blocks` on the inode before zeroing it on error

In the symlink error cleanup path:

```c
(void)s64_fs_inode_free_blocks(fs, &din);
(void)s64_fs_write_inode(fs, link->ino, &clear);
```

The order is: free blocks → zero inode. If a crash occurs between `free_blocks` and `write_inode(clear)`, the inode still references the freed blocks and the bitmap shows them as free. This is a **bitmap-inode inconsistency** on crash. The canonical ordering should be: zero inode first (breaks the reference), then free blocks.

This pattern appears in multiple places: `s64_vfs_write_file_disk` (lines 1774-1782, 1801-1809), `s64_vfs_mkdir_disk` (lines 1961-1971), `s64_vfs_symlink_disk` (lines 2909-2916).

**Severity:** Medium. Creates a recoverable inconsistency that fsck must clean up.

---

## FINDING 20 — `src/slim64_fuse.c:241` — `s64_touch_mtime_locked` calls `s64_vfs_getattr` then `s64_vfs_utime_disk` — two round trips to modify mtime

```c
static int s64_touch_mtime_locked(s64_ctx *ctx, const char *path) {
    ...
    if (s64_vfs_getattr(&ctx->vfs, path, &st) != 0) {
        return s64_errno_result();
    }
    ...
    if (s64_vfs_utime_disk(&ctx->vfs, &ctx->fs, path, (uint64_t)st.st_atime, (uint64_t)ts.tv_sec) != 0) {
        return s64_errno_result();
    }
    return 0;
}
```

This reads the inode's atime via getattr (which reads from disk), then writes both atime and mtime via utime_disk (which reads the inode again and writes it). So mtime update requires two inode reads and one write when one read+write would suffice. Minor performance issue.

**Severity:** Very Low. Performance, not correctness.

---

## FINDING 21 — `src/s64_vfs.c:985-990` — `s64_dirlog_next_seq` reads and increments from entry without memory ordering

```c
static uint64_t s64_dirlog_next_seq(s64_vfs *vfs, s64_inode *dir) {
    s64_inode_entry *e = s64_get_entry(vfs, dir->ino);
    uint64_t seq = 1;
    if (e && e->rt.dirlog_next_seq > 0) {
        seq = e->rt.dirlog_next_seq;
    }
    if (e) {
        e->rt.dirlog_next_seq = seq + 1u;
    }
    return seq;
}
```

This runs under the FUSE mutex, so it's single-threaded. No memory ordering issue.

**Verdict:** Safe.

---

## FINDING 22 — `src/s64_vfs.c:2481-2508` — `s64_vfs_load_from_fs` inode_map is never freed on successful path if root check fails

```c
if (!vfs->meta.root) {
    fprintf(stderr, "[s64] load_from_fs: root inode not found (root_ino=%llu)\n",
            (unsigned long long)fs->sb.root_ino);
    goto fail;
}

free(inode_map);
inode_map = NULL;
```

If the root check fails after the successful inode_map loop, the function jumps to `fail:` which frees `inode_map` via `free(inode_map)`. But wait — at the `fail` label:

```c
fail:
    free(dirbuf);
    if (inode_map) free(inode_map);
```

After the root check, we have NOT freed `inode_map` yet. The `goto fail` from the root check means we jump past the `free(inode_map)` on line 2506 and hit the `fail:` label which frees it. So it's cleaned up.

But note: the successful return path frees `inode_map` (line 2506), then the `fail:` path also frees`inode_map` if jumped to from the root check. These paths are mutually exclusive — the `fail:` path only runs on error and the `return 0` is after `free(inode_map)`. So no double-free.

**Verdict:** Safe.

---

## FINDING 23 — `src/s64_vfs.c:748-756` — Failed payload allocation in s64_write_file_at leaves stale disk state

In `s64_vfs_write_file_at_disk`, when the `merged` buffer allocation fails after the file has been partially written:

```c
merged = (char *)calloc(1, new_size);
if (!merged) {
    errno = ENOMEM;
    return -1;  // <--- data on disk may have been partially written
}
```

If this is the `end <= file->size` path (in-place write), the data was already written to disk via `s64_fs_write_file_inplace`. The fail returns -1 but the on-disk content has been modified. The caller sees an error but the write partially went through.

**Severity:** Low-Medium. Data integrity issue for partial writes that fail after I/O.

---

## FINDING 24 — `src/s64_fs.c:1111` — Checkpoint increments generation before writing new commit

```c
c.generation = ++fs->sb.generation;
```

The in-memory generation is incremented first, then the commit is written. If the commit write fails, the next checkpoint will increment again — so generation numbers can have gaps. Not a correctness issue (generation is only compared for equality/ordering), but worth noting.

**Verdict:** Acceptable.

---

## FINDING 25 — `src/s64_fs.c:849-857` — `s64_restore_shadow_if_needed` allocates 4 buffers but only checks the last one

```c
uint8_t *bitmap = calloc(1, bitmap_len);
uint8_t *inode_tbl = calloc(1, inode_len);
uint8_t *shadow_bitmap = calloc(1, bitmap_len);
uint8_t *shadow_inode_tbl = calloc(1, inode_len);
if (!bitmap || !inode_tbl || !shadow_bitmap || !shadow_inode_tbl) {
    free(bitmap); free(inode_tbl); free(shadow_bitmap); free(shadow_inode_tbl);
```

If `bitmap` allocation succeeds but `inode_tbl` fails, `free(bitmap)` on a valid pointer is fine. All four `free()` calls are safe because `free(NULL)` is a no-op. The check covers all four — the `||` short-circuits. This is correct.

**Verdict:** Correct.

---

## Summary of actionable findings

| # | Severity | File | Issue |
|---|----------|------|-------|
| 1 | **High** | `s64_meta.c:45` | `s64_meta_lookup_child` returns NULL on match |
| 2 | **High** | `s64_disk.c:190` / `s64_vfs.c:12` | `static` function referenced as `extern` — linker conflict |
| 18 | **Medium** | `s64_vfs.c:1129` | Debug stderr spam on every namespace mutation |
| 19 | **Medium** | `s64_vfs.c` (multiple) | Block-free before inode-zero ordering on error paths |
| 23 | **Low-Med** | `s64_vfs.c:748` | Partial write visible after failed merged-buffer alloc |
| 16 | **Low** | `s64_vfs.c:978` | Discarded return value from `s64_fs_write_inode` |
| 20 | **Low** | `slim64_fuse.c:241` | Double inode read for mtime update |
| 5 | **Low** | `s64_vfs.c:1802` | Uninitialized `replaced_ino` in rename rollback |

---

## FINAL RESOLUTION (2026-06-04)

Verified against the live tree. Most "verified safe" findings (4–15, 17,
21, 22, 24, 25) were already self-confirmed safe in this audit and need no
action. Actionable items:

| # | Severity | Disposition |
|---|----------|-------------|
| 1 / 3 | High | **FIXED** `cb99ce3` — `s64_meta_lookup_child` deleted (dead code; returned NULL on match). |
| 2 | High | **INVALID** — false alarm. `s64_dirent_validate_record` is `int` (external linkage) in `s64_disk.c`, not `static`; the `extern` decl in `s64_vfs.c` links fine. Builds clean under WERROR. Only nit: decl belongs in a header (style). |
| 18 | Medium | **FIXED** `cb99ce3` — removed unconditional `[s64] detach begin/end/residual` stderr in `s64_remove_child_index` + the redundant residual re-scan; kept the corruption-only invariant assert. |
| 19 | Medium | **FIXED** `cb99ce3` — error-path cleanup now zeroes the inode before freeing blocks (6 mkdir/symlink sites), so a crash mid-cleanup leaves a recoverable orphan rather than a bitmap-free-but-referenced block. |
| 23 | Low-Med | **ACCEPTED (no change)** — in-place writes are not durable until `s64_fs_checkpoint`; a crash before checkpoint reverts to the last commit via dual-slot/shadow. No persistent partial-write under the durability model. |
| 16 / 20 | Low | **WON'T-FIX** — discarded `write_inode` return on a best-effort timestamp touch / double inode read for mtime: perf/style, not correctness. |
| 5 | Low | **SAFE** — `replaced_ino` is guarded by `target_found`; not read on any path where it's uninitialized. |
