# Slim64FS Optimization Audit - 2026-07-10

Scope: all files under `src/`, with the 2026-07-08 optimization report used as
a baseline. Items O7/O9/O10/O12 from that report remain open unless superseded
below. No benchmark numbers are claimed without a physical-media rerun.

## Completed during this pass

- `s64_dirlog_free_chain` now publishes its zero head once instead of rewriting
  the directory inode for every chain block (closes prior O11; ~`+6/-5` LOC).
- Failed staged creates recycle their inode number immediately (~`+8/-0` LOC).
- Zero-length writes return before path resolution/allocation and cannot grow a
  sparse file (~`+1/-0` LOC).
- **P2 fixed** — `s64_fs` now carries an incremental `free_blocks_cache`,
  updated on every `s64_bm_cache_set`/`s64_bm_cache_clear` transition (free is
  idempotent, so only real 0→1/1→0 flips adjust the counter) and invalidated
  wherever the bitmap cache itself is invalidated (open/close/reload). `statfs`
  now costs O(1) instead of a full-bitmap popcount under the global mutex.
- **P8 fixed** — `s64_vfs_mkdir_disk` now stamps `atime/mtime/ctime` directly
  into the new directory's own initial inode write and folds the parent's
  mtime/ctime bump into the existing nlink-increment write, instead of two
  separate read-modify-write passes. The FUSE `mkdir` callback's two
  `s64_touch_mtime_locked` calls (and the now-dead `s64_touch_mtime_locked`/
  `s64_parent_path` helpers) were removed. Net LOC negative.
- **P9c fixed** — deleted the `if (1) return;`-gated namespace/readdir debug
  functions (`s64_debug_dump_enotempty_victim`, `s64_ns_trace_*`,
  `s64_debug_dump_tree_limited`), the always-false `readdir` `trace` block and
  its backing `s64_readdir_state` ring, and all ~25 dead `s64_ns_trace_add`
  call sites in `s64_vfs.c`. ~`-220` LOC, zero behavior change (all of it was
  unreachable).

## Estimated implementation size

Estimates are production-source LOC in `+added/-removed` form and exclude tests,
benchmarks, documentation, and format-only churn. Structural estimates include
the compatibility/fallback path described in each recommendation but not a
full on-disk migration utility.

| ID | Estimated LOC | Confidence | Main scope |
|----|---------------|------------|------------|
| P1 | ~`+220/-80` | Low | Dirty metadata sets, incremental digest, checkpoint fallback |
| P2 | ~`+35/-6` | High | Cached free count with transition-aware bitmap updates |
| P3 | ~`+110/-30` | Medium | Resizable/open-addressed inode table |
| P4 | ~`+180/-90` | Low | Blockwise inode scan, compact live vector, free ranges |
| P5 | ~`+90/-35` | Medium | Batched aligned runs plus two edge-block overlays |
| P6 | ~`+120/-55` | Medium | Cursor scans, word skipping, coarse free-run summaries |
| P7 | ~`+220/-100` | Low | Incremental size tracking and chunked/COW directory storage |
| P8 | ~`+25/-35` | High | Fold timestamp updates into existing inode writes |
| P9a | ~`+55/-4` | Medium | ARMv8 CRC32C implementation and runtime dispatch |
| P9b | ~`+45/-15` | Medium | Slice-by-8 software CRC fallback |
| P9c | ~`+0/-220` | Medium | Delete disabled namespace/readdir diagnostics |

## Ranked opportunities

### P1. Global checkpoint rewrites all metadata (Critical)

Every fsync reads the full bitmap and inode table, writes both to shadow, fsyncs,
publishes commit/superblock, fsyncs, writes both back to primary, then fsyncs
again. This is prior O7 and remains the dominant large-volume cost.

Track dirty inode-table blocks, checkpoint only dirty bitmap/inode blocks, and
maintain an incremental or block-tree metadata digest. Keep the full-copy path
as a compatibility fallback until crash-matrix coverage proves the incremental
protocol.

### P2. `statfs` still scans the complete bitmap under the global mutex (High)

The July fix removed disk I/O and uses byte popcount, but every `statvfs` still
walks the entire cached bitmap. On multi-terabyte images this is a 100+ MB scan
that blocks all FUSE operations.

Maintain `free_blocks` in `s64_fs`, initialized once with popcount and adjusted
by set/clear transitions (not merely calls, because free is idempotent).

### P3. Fixed 128-bucket inode hash does not scale (High)

The in-memory inode table always has 128 buckets. Large or crafted dense images
turn lookup and insertion into long linked-list walks while mount performs
millions of them. Size the table from used-inode count/load factor and rehash,
or use an open-addressed table.

### P4. Mount performs volume-sized scans and allocations (High)

Load allocates `inode_count + 1` pointers, scans every inode to build objects,
scans holes again, then scans every inode again for directories/orphans. At the
documented 4 TB scale the pointer map alone is hundreds of MB.

Read inode-table blocks sequentially, build a compact vector of live inodes,
and derive the free-inode structure from block-local free ranges. This also
reduces cache-thrashing from repeated hash lookups.

### P5. In-place overwrites still issue per-block I/O (High)

`s64_fs_write_file_inplace` allocates a 4 KB scratch buffer and performs one
read/write pair per partial block or one write per aligned block. The batched
run helpers added for prior O8 are not used here. Coalesce physically contiguous
extent spans, using bounce buffers only for the two edge blocks.

### P6. Run allocation and whole-file rewrite rescan the bitmap (Medium)

`s64_fs_alloc_run`, `s64_fs_find_run`, and the best-run loop in
`s64_fs_write_file_simple` still start at the allocation range and inspect bits
one at a time. This is prior O9 and becomes quadratic as fragmented media fills.
Use the cursor in every allocator, skip full bitmap words, and maintain coarse
free-run summaries per bitmap block.

### P7. Directory persistence repeatedly rebuilds full payloads (Medium)

Every batch flush recomputes size, allocates a full directory buffer, serializes
all entries, allocates a new contiguous run, and frees the old run. Large
directory creation therefore accumulates quadratic copying and allocation work.
Track serialized size incrementally and defer the full compacted image to the
durability boundary, or persist chunked directory pages with copy-on-write.

### P8. Namespace timestamp writes remain redundant (Low)

`touch_dir_times` reads and rewrites parent inodes after namespace operations;
the FUSE mkdir path adds further timestamp calls. Carry updated timestamps in
the inode writes already required by create/mkdir/rename.

### P9. Architecture and housekeeping (Low)

- Add ARMv8 CRC32C runtime dispatch (prior O10).
- Consider slice-by-8 only for the software fallback (prior O12).
- Remove disabled namespace/readdir diagnostic machinery guarded by constant
  false branches; it adds maintenance surface and instruction-cache footprint
  in debug builds.
