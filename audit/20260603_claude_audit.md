# Claude (Opus 4.8) Source Audit - 2026-06-03

Scope: independent manual read-through of all of `src/` (8,120 LOC across
17 files), performed after reviewing `audit/20260603_gpt5.5_audit.md`.

No edits were made during this audit. This file records findings *beyond*
the seven in the GPT-5.5 audit, plus a list of code paths verified sound.

The GPT-5.5 findings were independently confirmed accurate; the strongest of
them (malformed-image bitmap/extent hardening, #1/#2) matters more than its
framing implies, because auto-mounting untrusted removable media is the
literal product. Those are not re-listed here.

## New Findings

### Medium: Superblock CRC is computed two inconsistent ways

The superblock CRC is computed over the **in-memory struct** in mkfs/open, but
over the **serialized disk bytes** in checkpoint:

- `src/s64_fs.c:831`  — mkfs/format: `s64_crc32c(0, &sb, sizeof(sb))`
- `src/s64_fs.c:1025` — `s64_fs_open`: `s64_crc32c(0, &sb, sizeof(sb))`
- `src/s64_fs.c:1101` — `s64_fs_open_readonly`: `s64_crc32c(0, &sb, sizeof(sb))`
- `src/s64_fs.c:1237` — `s64_fs_checkpoint`: `s64_crc32c(0, sb_disk, S64_DISK_SUPER_SIZE)`

These agree only by coincidence on the target: x86-64 little-endian, `s64_super`
has zero internal/trailing padding, and `sizeof(s64_super) == S64_DISK_SUPER_SIZE
== 128`. It is a format-portability landmine: any field that introduces padding,
or a big-endian / different-ABI build, makes the formulas diverge. The result is
silent and total — `open` recomputes the struct-CRC, gets a different value than
checkpoint wrote, and every image fails to remount after its first checkpoint
(`EIO`). On-disk format correctness is currently coupled to compiler struct
layout.

Fix: standardize on the serialized form (`s64_super_encode` -> CRC over the
encoded bytes) in all four locations.

### Low / Medium: Unconditional debug spew + redundant lookup on the normal ENOENT path

`s64_vfs_resolve_path` writes multiple `[s64_dbg]` lines to stderr on every
failed component resolution, and calls `s64_find_dirent_index` a second time
solely to feed the print.

- `src/s64_vfs.c:1344` — `if (!found) {` enters the block unconditionally
- `src/s64_vfs.c:1345` — redundant second `s64_find_dirent_index`
- `src/s64_vfs.c:1346-1357` — unconditional multi-line stderr output

Failed lookups are extremely common (existence checks for `O_EXCL`/`O_CREAT`,
`stat` of missing paths, shell tab-completion). This is production stderr
pollution plus per-miss overhead. For contrast, the readdir tracing just below
is correctly gated by `int trace = 0;` (`src/s64_vfs.c:1563`); this miss-path
block is the one that escaped gating.

### Cosmetic: `s64_create` never sets `fi->fh` (no demonstrated impact)

`s64_create` returns success without setting `fi->fh`. Because `.create` is
defined, the kernel does not issue a follow-up `.open`, so the descriptor's
`fi->fh` stays 0 for its whole lifetime.

- `src/slim64_fuse.c:257` — `s64_create`, never assigns `fi->fh`
- `src/slim64_fuse.c:451` — `s64_release` early-returns when `fh == 0`
- `src/s64_vfs.c:1412` — `s64_vfs_release_orphan` (one reclamation path) is only
  reachable from `s64_release`

**CORRECTION (post-review, 2026-06-03):** My original write-up claimed this
leaks the create -> unlink-while-open inode. A focused mounted reproduction
(`open(O_CREAT)` -> `unlink` -> `read`/`fstat` -> `close`) **disproves** that
consequence under the default mount config: the file stayed readable with
`nlink=0` and its inode was reclaimed on `close`. libfuse's own hidden-file
lifecycle (`.fuse_hiddenNNN` rename, kept alive by `entry_timeout=0` raising
`lookup_count`, as documented in `s64_init` at `src/slim64_fuse.c:565-568`)
handles open-unlinked files independently of the user-defined `fi->fh`.

The missing assignment is a real inconsistency (the `fi->fh`-based
`release_orphan` path is simply dead for `.create`-opened fds), but it is not a
demonstrated bug. Downgraded to cosmetic.

### Low: `s64_extent_map_encode` can write a header count it does not honor

The encoder stores `inline_count` in the header unconditionally, but the write
loop is bounded by `i < S64_EXT_INLINE_MAX`.

- `src/s64_extent_map.c:150` — header `inline_count` written unconditionally
- `src/s64_extent_map.c:152` — write loop bounded by `S64_EXT_INLINE_MAX`

If any caller passes `inline_count > S64_EXT_INLINE_MAX`, the encoded map claims
more inline extents than were written. All current callers clamp first, so it is
latent — but the encoder silently lies instead of clamping/rejecting its own
header.

**CORRECTION (post-review, 2026-06-03):** My original write-up claimed the
decoder fails with `EIO`. It does not. An out-of-range `inline_count` trips the
*same* guard as a bad magic/version (`src/s64_extent_map.c:100-110`), so the
decoder silently falls back to **legacy contiguous mapping** from
`first_block`/`size`. The real consequence is a silent misinterpretation of the
extent layout — for a fragmented file this returns wrong data rather than an
error, which is arguably worse than `EIO`, but the EIO mechanism I described was
incorrect.

### Low: Unbounded dirlog tail-walk on append

The append path follows the dirlog `next` chain with no depth cap and no
`< total_blocks` bound, unlike `s64_dirlog_chain_ok` (which caps depth at 4096
and bounds-checks every link).

- `src/s64_dirlog.c:160-166` — unbounded tail-walk in `s64_dirlog_append_record`
- `src/s64_dirlog.c:274-287` — `s64_dirlog_chain_ok` shows the correct guarded pattern

A cyclic `next` chain (links forming a loop among in-range blocks) hangs the
appender in an infinite loop. Same malformed-image class as GPT-5.5 #2, but a
distinct location and a hang/DoS rather than a memory-safety write.

**CORRECTION (post-review, 2026-06-03):** My original write-up also claimed an
out-of-range `next` could read past the device. It cannot: the walk reads
through `s64_dirlog_block_read` -> `s64_fs_read_data_block` ->
`s64_fs_read_block`, which rejects `blockno >= total_blocks` with `EINVAL`
(`src/s64_fs.c`), so an out-of-range link safely aborts the append with `-1`.
Only the in-range cycle case hangs.

### Very Low: Missing NULL-source guards in in-memory meta helpers

- `src/s64_meta.c:56` — `s64_meta_write_file`: `memcpy` from `buf` when `len > 0`
  with no NULL check
- `src/s64_meta.c:66` — `s64_meta_read_file`: `memcpy` from `inode->data` when
  `size > 0` with no NULL check

Caller-controlled only — the same `buf == NULL && len > 0` gap GPT-5.5 noted in
the VFS layer (#5), mirrored in the pure in-memory layer.

## Verified Sound (checked, no defect found)

These paths were read and exercised; recorded so the coverage is auditable:

- `s64_fs_checkpoint` dual-slot / shadow-promotion ordering (`src/s64_fs.c:1145`)
  — shadow sealed before commit publish, super written after, correct fsync
  barriers and slot-hint flip.
- `s64_vfs_chmod_disk` (`src/s64_vfs.c:3008`) — correctly preserves `S_IFMT`
  type bits via `(mode & 0170000) | (new & 07777)`; the `(uint16_t)mode`
  truncation in the FUSE shim is harmless.
- `s64_vfs_read_file_at` (`src/s64_vfs.c:1751`) — offset / extent walk math.
- `s64_vfs_write_file_at_disk` (`src/s64_vfs.c:2025`) — append / in-place /
  sparse-rewrite branch selection.
- `s64_fs_write_file_inplace` (`src/s64_fs.c:2095`) — partial first/last-block
  read-modify-write and full-block fast path.
- `s64_fs_extend_file` rollback paths (`src/s64_fs.c:1622`) — alloc/overflow-block
  cleanup on every error exit.
- CRC32C (`src/s64_crc32c.c`) — slice-by-4 software table and SSE4.2 hardware
  path both correct.

## Overall Assessment

Consistent with the GPT-5.5 audit: no normal-workload post-fsync corruption bug
was found. The most important new item is the superblock-CRC inconsistency
(Medium) — a format-portability time bomb hiding behind a coincidental struct
layout match. It and the `resolve_path` miss-path logging (Low/Med) are the two
findings confirmed directly in the current tree with stated consequences intact.

Three of the original write-ups had their *consequences* corrected during review
(see CORRECTION notes): the `s64_create` `fi->fh` omission was downgraded to
cosmetic after a mounted reproduction showed libfuse's hidden-file lifecycle
already handles open-unlinked files; the `s64_extent_map_encode` header-count
issue produces a silent fallback to contiguous mapping rather than `EIO`; and
the dirlog walk hangs only on an in-range cycle (out-of-range links are rejected
by the block layer). The underlying source observations all stand; only the
impacts were overstated.

## Post-Review Status Summary

| # | Finding | Source confirmed | Consequence as originally written | Status |
|---|---------|------------------|-----------------------------------|--------|
| 1 | Superblock CRC computed two ways | yes | accurate | FIXED 2026-06-03 |
| 2 | resolve_path miss-path spew + double lookup | yes | accurate | FIXED 2026-06-03 |
| 3 | `s64_create` missing `fi->fh` | yes | INCORRECT (no leak; downgraded to cosmetic) | open (cosmetic) |
| 4 | `s64_extent_map_encode` oversized count | yes | INCORRECT (silent contiguous fallback, not EIO) | open |
| 5 | Dirlog tail-walk hang | yes | PARTIAL (cycle hangs; out-of-range safely rejected) | open |
| 6 | meta NULL-source memcpy guards | yes | accurate | FIXED 2026-06-03 |

### Fixes applied (2026-06-03)

- **#1** — Added `s64_super_crc()` (`src/s64_fs.c`), a single canonical CRC over
  the serialized on-disk form. Routed all four sites (format, `s64_fs_open`,
  `s64_fs_open_readonly`, `s64_fs_checkpoint`) through it. On-disk CRC values are
  byte-identical on this platform, so existing images remain mountable. Verified
  by a format -> mount -> fsync-checkpoint -> unmount -> `slim64fs-check` ->
  remount round-trip with data intact.
- **#2** — `s64_vfs_resolve_path` miss path now just `return NULL;` (caller maps
  to ENOENT). Removed the redundant second `s64_find_dirent_index` and all
  `[s64_dbg]` stderr output.
- **#6** — Added `buf == NULL && len > 0` guard to `s64_meta_write_file` and
  `buf`/`inode->data` NULL guards to `s64_meta_read_file` (`src/s64_meta.c`).

Build clean under `-std=c11 -Wall -Wextra -D_DEFAULT_SOURCE`; `s64_phase7_test`
passes.

---

## FINAL RESOLUTION (2026-06-04)

All six findings closed.

| # | Finding | Severity | Disposition |
|---|---------|----------|-------------|
| 1 | Superblock CRC computed two ways | Medium | **FIXED** `a3ddd48` — single `s64_super_crc()` over the serialized form, all four sites routed through it |
| 2 | `resolve_path` miss-path spew + double lookup | Low/Med | **FIXED** `a3ddd48` — miss path now `return NULL;`, no stderr, no redundant lookup |
| 3 | `s64_create` missing `fi->fh` | Cosmetic | **WON'T-FIX (by design)** — leak disproven; assigning `fi->fh` would activate the currently-dead `s64_vfs_release_orphan` path for `.create`-opened fds (behavioral change, no benefit). Left at 0 intentionally. |
| 4 | `s64_extent_map_encode` oversized count | Low | **FIXED** `45b2d0e` — encoder clamps `inline_count` to `S64_EXT_INLINE_MAX` |
| 5 | Dirlog tail-walk hang on in-range cycle | Low | **FIXED** `45b2d0e` — append tail-walk now depth-capped (4096), mirroring `s64_dirlog_chain_ok` |
| 6 | meta NULL-source memcpy guards | Very Low | **FIXED** `a3ddd48` — guards added to `s64_meta_write_file`/`read_file` |
