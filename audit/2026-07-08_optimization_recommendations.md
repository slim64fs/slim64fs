# Slim64FS Optimization Recommendations — 2026-07-08

Full manual source scan of `src/` (all 21 files) plus build-system inspection by
Claude Fable 5. Ranked by expected impact ÷ effort (64/4 first: the top three
items are small diffs that likely dominate every published benchmark number).

## Resolution status (updated 2026-07-09)

| ID | Item | Status |
|----|------|--------|
| O1 | build flags + hardware CRC dispatch | ✅ FIXED — ~10.8× CRC (sw@-O0 1.15 → hw@-O2 12.4 GB/s on dev host) |
| O2 | gate debug verification | ✅ FIXED — gated behind `!NDEBUG` |
| O3 | dirty-bitmap-block flush | ✅ FIXED — per-block dirty set; verified on 4-bitmap-block image |
| O4 | statfs from cache | ✅ FIXED (commit `0681eed`) |
| O5 | mtime in write path | ✅ FIXED (`0681eed`) |
| O6 | dirlog tail cache | ✅ FIXED (`0681eed`) |
| O8 | batched I/O + stack buffers | ✅ FIXED (`0681eed`) |
| O7 | incremental checkpoint | open (structural — next wave) |
| O9 | cursor run-allocation | open |
| O10 | ARM hardware CRC | open (left per owner decision) |
| O11 | dirlog free-chain single inode write | open |
| O12 | software slice-by-8 | open (only helps no-hardware fallback) |

**Media re-baseline outstanding:** the O1 CRC numbers above are a dev-host
micro-bench. `docs/media_matrix.md` (V12 physical SD/USB/NVMe throughput) was
captured on the old software-CRC `-O0` binary and must be re-run on the
`-O2`/hardware binary before those figures are quoted as current. Tracked as
a V14.2 item.

---

## CRITICAL — fix before quoting any more performance numbers

### O1. Production builds ship `-O0` with the hardware CRC path compiled out

`tools/build_phase9.sh:33-44` — `COMMON` has **no `-O` flag** (gcc default:
`-O0`) and **no `-msse4.2`**. `src/s64_crc32c.c:78` gates the SSE4.2
implementation on `#if defined(__SSE4_2__)`, which is only defined when the
compiler is *told* to target SSE4.2 — so in every binary built by
`build_phase9.sh` (the documented build path, used by the smoke test and the
media-matrix runs), `s64_crc32c_have_sse42()` is the stub returning 0 and **all
CRC is bit-table software at -O0**. The only target that enables it is the CRC
unit test (`Makefile:143`). The Makefile default is `COMMON_DEBUG` (`-g -O0`)
too; only `make release` gets `-O2`.

This directly contradicts Invariant 4 ("hardware accelerated, nearly free") —
the invariant is true of the design and false of every shipped binary.

**Fix:**
1. Add `-O2 -DNDEBUG` to `COMMON` in `build_phase9.sh` (keep a `DEBUG=1` env
   escape hatch).
2. Don't use a global `-msse4.2` (it would let the compiler emit SSE4.2
   anywhere and crash pre-Nehalem CPUs). Instead mark only the hw function:
   ```c
   __attribute__((target("sse4.2")))
   uint32_t s64_crc32c_hw(uint32_t crc, const void *data, size_t len) { ... }
   ```
   and drop the `#if defined(__SSE4_2__)` guard on x86 (keep the
   `__builtin_cpu_supports` runtime dispatch — it's already correct).
3. Add a one-line startup debug log of which CRC path is active so a regression
   like this is visible in test logs.

Expected: 10–20× on CRC alone; since every 4 KB data block is CRC'd on both
read and write, this lifts *all* throughput numbers. The V12 media-matrix
results should be re-baselined afterwards.

### O2. Debug verification runs unconditionally in production namespace ops

Three "debug" facilities do real work on every call with no gate (only their
*printing* is gated by `S64_DBG`):

- `s64_debug_verify_dir_lifecycle` (`src/s64_vfs.c:874-916`) — for **every
  child** of the affected directory: a binary-search self-check, a disk inode
  read (`s64_fs_read_inode`), and an O(n) duplicate scan → O(n²) per op.
  Called from `unlink` (:2480), `rmdir` (:2610), and all rename paths
  (:2792, 2795, 2865-2871, 2912-2915 — up to 3 full passes per rename).
- `s64_debug_inode_death_precheck` (`s64_vfs.c:741-774`) → 
  `s64_find_parent_ref_for_ino` (:714-739) — scans **every bucket, every
  directory, every child in the whole namespace** per unlink/rmdir/orphan
  release/create-failure.
- `s64_upsert_child_sorted` post-insert duplicate scan (`s64_vfs.c:688-696`) —
  O(n) `strcmp` per insert, making directory population (mount load *and*
  create bursts) O(n²).

Net effect: deleting one file in a 10,000-entry directory does ~10,000 inode
reads plus a 10⁸-order duplicate scan; filling that directory is quadratic.
These checks earned their keep during the V13 ENOTEMPTY hunt, but they are now
the namespace hot path.

**Fix:** compile-time gate (`#ifdef S64_PARANOIA`, on in `make debug`, off in
release) or an early `if (!s64_debug_enabled()) return;`. Keep
`s64_debug_verify_dir_basic` if you want a cheap invariant (it's O(n) memcmp,
no I/O). Also worth deleting outright: the dead `if (1) return;` dumpers
(`s64_debug_dump_enotempty_victim` :922, `s64_ns_trace_dump_recent` :1003,
`s64_ns_trace_classify_enotempty_survivors` :1054,
`s64_debug_dump_tree_limited` :1092) and the never-enabled readdir trace state
(`s64_readdir_states`, :967-983) — ~250 lines back toward the LOC budget.

### O3. Every single block alloc/free rewrites the ENTIRE allocation bitmap

`src/s64_fs.c:349-359` — `s64_bitmap_cache_flush` calls
`s64_write_bitmap_blocks_fd`, which writes **all** `bitmap_blocks`. It is
invoked by `s64_fs_alloc_block`, `s64_fs_free_block`, `s64_fs_mark_run`,
`s64_bitmap_clear_ranges` — i.e. on every allocation event.

Scale of the damage: 119 GB SD card → ~29 M blocks → ~3.6 MB bitmap → each
4 KB block allocated writes ~900× its size in bitmap traffic. 4 TB SSD →
~128 MB bitmap **per allocation**. Every dirlog block append allocates a block,
so namespace ops pay it too. This is the dominant write-amplification source in
the codebase and works squarely against the flash-endurance rationale behind
Invariant 5 (the FTL will wear-level it, but the volume of writes is real).

**Fix (~30 lines):** track a dirty range or a per-bitmap-block dirty bitset in
`s64_fs`; `s64_bm_set/clear` callers mark `blockno / (S64_BLOCK_SIZE*8)` dirty;
flush writes only dirty bitmap blocks and clears the set. Checkpoint still
reads/writes the full bitmap, which is fine (it's the commit boundary).
Expected: metadata write volume drops by 3–5 orders of magnitude on large
volumes; small-file create/delete throughput rises correspondingly.

---

## HIGH

### O4. `statfs` reads the whole bitmap from disk and scans it bit-by-bit

`src/s64_fs.c:1468-1485` (`s64_fs_count_free_blocks`), called from `s64_statfs`
(`slim64_fuse.c:493`). Each `df`/`statvfs`: allocate bitmap-sized buffer, read
the full bitmap from disk (bypasses `bitmap_cache` because the receiver is
`const`), then test every block bit individually — all under the global mutex,
stalling every other operation.

**Fix:** maintain a running `free_blocks` counter in `s64_fs`, updated in
alloc/free/mark/clear (initialize once at open with a popcount pass over the
cache). Fallback improvement if you want less state: use
`s64_bitmap_cache_ensure` + `__builtin_popcountll` over 64-bit words (~64×
fewer iterations, zero disk I/O when cache is valid).

### O5. Every FUSE write pays two extra path resolutions + a redundant inode rewrite for mtime

`src/slim64_fuse.c:241-256` — `s64_write` runs the write, then
`s64_touch_mtime_locked` (:116-136): `getattr` (path resolve #1 + inode read) →
`clock_gettime` → `s64_vfs_utime_disk` (path resolve #2 + inode read + full
4 KB inode-block write). The append path (`s64_fs_extend_file`) already writes
the inode at `s64_fs.c:2099`; the rewrite path already stamps mtime itself
(`s64_vfs_write_inode_payload_disk`, `s64_vfs.c:1920-1927`).

**Fix:** set `mtime/ctime` inside `s64_fs_extend_file` / `write_file_inplace`
where the inode is already in hand and being written, and delete the
`s64_touch_mtime_locked` call from `s64_write`. Halves the metadata I/O of the
sequential-write hot path (one inode-block write instead of two, zero extra
resolutions). Same pattern applies to `s64_mkdir`'s double `touch_mtime`
(`slim64_fuse.c:312-317` — resolves and rewrites two inodes it just wrote).

### O6. Dirlog append walks the whole chain head→tail on every namespace op

`src/s64_dirlog.c:160-175` — every create/unlink/rename record append reads
every block in the directory's dirlog chain to find the tail, then **re-reads
the tail block it just read** (:175). Chains grow until the next checkpoint, so
a burst of N namespace ops between fsyncs costs O(N²/records-per-block) block
reads.

**Fix:** cache `dirlog_tail_block` in `s64_inode_entry.rt` (the per-directory
runtime state already carries `dirlog_next_seq` — same lifecycle: reset when
the chain is truncated at checkpoint and on mount replay). Append becomes
read-tail → write, O(1). Also drop the redundant re-read: the walk loop
already holds the tail block's contents when it breaks.

### O7. Checkpoint cost scales with volume size, and `fsync` of one file pays all of it

`src/s64_fs.c:1345-1466` — each checkpoint: read full bitmap + full inode
table, write both to shadow, fsync, write commit + superblock, fsync, write
both back to primary, fsync. That's 2 full metadata rewrites + 3 fsyncs. The
inode table is `volume_bytes / 64 KiB` inodes × 128 B — ~2 MB per 1 GB of
volume, ~8.6 GB(!) for a full 4 TB format. Every `fsync(2)` on any file
triggers it (`slim64_fuse.c:517-549`), plus `s64_vfs_truncate_all_dirlogs`
which re-reads **every directory inode from disk** per checkpoint
(`s64_vfs.c:445-468`).

Structural, so not a quick diff, but the levers in order of effort:
1. Track dirty inode-table blocks (same dirty-set pattern as O3 — the
   single-block `inode_blk_cache` already knows exactly which blocks were
   written since the last checkpoint) and copy only those to shadow/primary.
   The commit record CRCs the whole table, so compute the full CRC
   incrementally or accept one full *read* (cheap) while limiting *writes*.
2. Keep an in-memory list of directories with live dirlog chains instead of
   scanning every inode in `truncate_all_dirlogs`.
3. The `fsync`→global-flush coupling is already marked `TODO(v5)`
   (`slim64_fuse.c:536`); per-parent-dir flush is the eventual answer.

### O8. Per-4 KB heap allocation and one syscall per block on the data path

- `s64_fs_write_data_block` (`s64_fs.c:1797`) does `calloc(4096)`+`free` per
  block written; `s64_fs_read_data_block` (:1820) `malloc(4096)`+`free` per
  block read; `s64_extent_map_read_overflow`/`write_overflow` likewise
  (`s64_extent_map.c:29, 85`). A 1 GB sequential read = ~256 K malloc/free
  pairs. Stack buffers of this size are already used elsewhere
  (`s64_dirlog.c:148`), and all callers run under the single FUSE mutex, so a
  4 KB stack buffer (or one scratch block hung off `s64_fs`) is safe. Trivial diff.
- One `pread`/`pwrite` per 4088-byte block even within a contiguous extent
  (`s64_fs_inode_read_all` :421, `s64_vfs_read_file_at` loop
  `s64_vfs.c:1844-1867`, write loops in `extend_file`/`write_file_simple`).
  **Fix:** batch runs of physically contiguous blocks into a single
  `pread` into a bounce buffer, then CRC-verify per block (CRC granularity
  unchanged — Invariant 4 untouched); mirror with `pwritev` on writes.
  Combined with the malloc removal this is the main sequential-throughput lever
  after O1. The 8-byte header interleave means data still needs one memcpy per
  block — unavoidable with the current block format, fine.

---

## MEDIUM

### O9. Run allocators scan from `alloc_start` bit-by-bit every time

`s64_fs_alloc_run` / `s64_fs_find_run` (`s64_fs.c:1670-1762`) ignore
`fs->alloc_cursor` (which `alloc_block` and `extend_file` do use), so every
**directory flush** (`find_run` via `s64_vfs_flush_dir_to_disk:341`) rescans
the bitmap from the start of the volume — O(volume) per flush on a filling
disk. Also, all scanners test one bit at a time.

**Fix:** use the cursor two-pass pattern already present in `alloc_block`
(:1611-1630); skip full words first (`while (bm64[i] == ~0ULL) ++i;` then
`__builtin_ctzll`) — a 64× inner-loop reduction that benefits every allocation
path including O3's callers.

### O10. No ARM hardware CRC32C — the target market's silicon

`src/s64_crc32c.c` implements only SSE4.2. Cameras and embedded readers —
the stated audience — are ARMv8, which has dedicated CRC32C instructions
(`__crc32cd`, baseline in ARMv8.1, near-universal in practice). Today every ARM
device runs the software table loop.

**Fix:** add a `__attribute__((target("+crc")))` (or `-march=armv8-a+crc` TU)
implementation using `__crc32cd`/`__crc32cb` with runtime detection via
`getauxval(AT_HWCAP) & HWCAP_CRC32`. ~40 lines, same dispatch shape as x86.
Do it together with O1's dispatch cleanup.

### O11. `s64_dirlog_free_chain` rewrites the directory inode once per chain block

`src/s64_dirlog.c:317-327` — the W5 ordering fix (zero head before freeing)
only needs the inode written **once**, before the first free; the loop rewrites
an identical inode block for every subsequent chain block. Hoist
`head_set(din,0) + write_inode` above the loop. (Fix alongside the missing
cycle cap — see security report H1.)

### O12. Software CRC slice-by-4 → slice-by-8

`src/s64_crc32c.c:45-76` — for the no-hardware fallback (old x86, ARM pre-fix),
slice-by-8 roughly doubles throughput for +4 tables (4 KB more static data).
Only worth it after O1/O10; the fallback then only matters on genuinely old
silicon.

---

## LOW / housekeeping

- **`getenv("S64_DEBUG_OPS")` per op** — `slim64_fuse.c:331, 350, 370`: cache
  once like `s64_debug_enabled()` (`s64_debug.h:19`).
- **Rename snapshots** copy both parents' entire child arrays per rename
  (`s64_vfs.c:2741-2749`) — O(n) memcpy ×2. Fine at current scale; revisit only
  if renames in huge directories show up in profiles.
- **`s64_vfs_load_from_fs`** re-reads each directory inode ~3× across its
  passes and re-scans the extent-repair candidates — mount-time only, cheap
  relative to the O2 fix (whose removal of the O(n²) upsert scan is what
  actually speeds mounts up).
- **Global mutex** serializes reads with writes (`slim64_fuse.c:37`). For the
  camera workload (single writer, race-to-idle) this is the *right* simplicity
  trade; note it as the known ceiling if concurrent-reader benchmarks ever
  matter. Don't add a rwlock preemptively.

---

## Suggested order of attack

| # | Item | Effort | Payoff |
|---|------|--------|--------|
| 1 | O1 build flags + CRC dispatch | ~10 lines + rebaseline | Everything gets faster; invariant 4 becomes true |
| 2 | O2 gate debug verification | ~20 lines | Namespace ops: O(n²)+I/O → O(log n) |
| 3 | O3 dirty-bitmap-block flush | ~30 lines | 100–100,000× less metadata write traffic |
| 4 | O5 fold mtime into write path | ~20 lines | ~2× fewer metadata writes per write op |
| 5 | O4 statfs counter | ~15 lines | df no longer stalls the mount |
| 6 | O6 dirlog tail cache | ~25 lines | Namespace bursts O(N²)→O(N) |
| 7 | O8 stack buffers + batched pread/pwritev | ~80 lines | Sequential throughput |
| 8 | O10 ARM CRC | ~40 lines | Target-market hardware |
| 9 | O7 incremental checkpoint | days | Large-volume fsync latency |

Items 1–6 are each independently testable against the existing gates
(`make test`, `make verify`, `tools/run_v9_ci.sh`), none touch the on-disk
format, and together they probably change every published benchmark by an
order of magnitude — worth a V15 "performance truth" pass with the same
rigor V12 applied to workload legitimacy.
