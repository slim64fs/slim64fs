// SPDX-License-Identifier: MIT
#define _GNU_SOURCE

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <errno.h>
#include <stdlib.h>
#include <limits.h>
#include <stdarg.h>
#include <inttypes.h>

#include "s64_fs.h"
#include "s64_disk.h"
#include "s64_extent_map.h"
#include "s64_txn.h"

static int s64_open_debug_enabled(void) {
    const char *v = getenv("S64_OPEN_DEBUG");
    return (v && *v && strcmp(v, "0") != 0) ? 1 : 0;
}

__attribute__((format(printf, 1, 2)))
static void s64_open_debugf(const char *fmt, ...) {
    if (!s64_open_debug_enabled()) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[s64_open_debug] ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

/* Basic pwrite/pread helpers that insist on full-length IO. */
static int s64_pwrite_all(int fd, const void *buf, size_t len, off_t off) {
    const unsigned char *p = (const unsigned char *)buf;
    size_t left = len;
    while (left > 0) {
        ssize_t n = pwrite(fd, p, left, off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        left -= (size_t)n;
        p    += n;
        off  += n;
    }
    return 0;
}

static int s64_pread_all(int fd, void *buf, size_t len, off_t off) {
    unsigned char *p = (unsigned char *)buf;
    size_t left = len;
    while (left > 0) {
        ssize_t n = pread(fd, p, left, off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        left -= (size_t)n;
        p    += n;
        off  += n;
    }
    return 0;
}

static int s64_u64_add(uint64_t a, uint64_t b, uint64_t *out) {
    if (!out || a > UINT64_MAX - b) {
        errno = EOVERFLOW;
        return -1;
    }
    *out = a + b;
    return 0;
}

static int s64_block_offset(uint64_t blockno, off_t *out) {
    uint64_t max_start = ((uint64_t)INT64_MAX - ((uint64_t)S64_BLOCK_SIZE - 1u)) /
                         (uint64_t)S64_BLOCK_SIZE;
    if (!out || blockno > max_start) {
        errno = EOVERFLOW;
        return -1;
    }
    *out = (off_t)(blockno * (uint64_t)S64_BLOCK_SIZE);
    return 0;
}

static int s64_blocks_to_size(uint64_t blocks, size_t *out) {
    if (!out || blocks > (uint64_t)(SIZE_MAX / S64_BLOCK_SIZE)) {
        errno = EOVERFLOW;
        return -1;
    }
    *out = (size_t)blocks * S64_BLOCK_SIZE;
    return 0;
}

static int s64_block_range_within(uint64_t first, uint64_t count,
                                  uint64_t range_start, uint64_t range_end) {
    return count > 0 && first >= range_start && first < range_end &&
           count <= range_end - first;
}

static int s64_fs_alloc_range_valid(const s64_fs *fs, uint64_t first, uint64_t count) {
    if (!fs || fs->sb.alloc_start > fs->sb.total_blocks ||
        fs->sb.alloc_len > fs->sb.total_blocks - fs->sb.alloc_start) {
        return 0;
    }
    return s64_block_range_within(first, count, fs->sb.alloc_start,
                                  fs->sb.alloc_start + fs->sb.alloc_len);
}

/* Bitmap helpers: one bit per block. */

static void s64_bm_set(uint8_t *bm, uint64_t idx) {
    bm[idx / 8u] |= (uint8_t)(1u << (idx % 8u));
}

static void s64_bm_clear(uint8_t *bm, uint64_t idx) {
    bm[idx / 8u] &= (uint8_t)~(1u << (idx % 8u));
}

static int s64_bm_test(const uint8_t *bm, uint64_t idx) {
    return (bm[idx / 8u] & (uint8_t)(1u << (idx % 8u))) != 0;
}

/* Bitmap block (within the bitmap region) that holds the bit for data block idx. */
static uint64_t s64_bm_block_of(uint64_t idx) {
    return idx / ((uint64_t)S64_BLOCK_SIZE * 8u);
}

static void s64_bm_mark_dirty(s64_fs *fs, uint64_t idx) {
    uint64_t bblk = s64_bm_block_of(idx);
    if (fs->bitmap_dirty && bblk < fs->bitmap_dirty_len) {
        fs->bitmap_dirty[bblk] = 1u;
        fs->bitmap_dirty_any = 1;
    }
}

/* Cache-path mutators: set/clear the bit AND record which bitmap block changed
 * so the flush can write only the dirty blocks. All allocation/free paths use
 * these; only s64_fs_format (which writes its whole local bitmap once) uses the
 * raw s64_bm_set/clear above. */
static void s64_bm_cache_set(s64_fs *fs, uint64_t idx) {
    /* Free is idempotent, so only a real 0->1 transition retires a free block. */
    if (fs->free_blocks_cache_valid && !s64_bm_test(fs->bitmap_cache, idx) &&
        fs->free_blocks_cache > 0) {
        fs->free_blocks_cache--;
    }
    s64_bm_set(fs->bitmap_cache, idx);
    s64_bm_mark_dirty(fs, idx);
}

static void s64_bm_cache_clear(s64_fs *fs, uint64_t idx) {
    if (fs->free_blocks_cache_valid && s64_bm_test(fs->bitmap_cache, idx)) {
        fs->free_blocks_cache++;
    }
    s64_bm_clear(fs->bitmap_cache, idx);
    s64_bm_mark_dirty(fs, idx);
}

static uint32_t s64_commit_crc(const s64_commit *in) {
    s64_commit tmp = *in;
    tmp.commit_crc32c = 0;
    /* CRC over the serialized wire form so the value is independent of host
     * struct layout/endianness (matches s64_super_crc / s64_txn_crc). The +4
     * zero bytes reproduce the struct tail padding the legacy raw-struct CRC
     * covered — existing LE-written images stay valid, no format bump. */
    uint8_t wire[S64_DISK_COMMIT_SIZE + 4u];
    memset(wire, 0, sizeof(wire));
    s64_commit_encode(wire, &tmp);
    return s64_crc32c(0, wire, sizeof(wire));
}

enum {
    S64_COMMIT_SLOT_A = 0u,
    S64_COMMIT_SLOT_B = 1u,
};

/* RFC-1982-style serial comparison for the 32-bit checkpoint generation.
 * This keeps commit selection correct across UINT32_MAX -> 0 rollover. */
static int s64_generation_newer(uint32_t a, uint32_t b) {
    uint32_t delta = a - b;
    return delta != 0u && delta < 0x80000000u;
}

static uint64_t s64_u64_le_get(const uint8_t *p) {
    return (uint64_t)p[0] |
           ((uint64_t)p[1] << 8) |
           ((uint64_t)p[2] << 16) |
           ((uint64_t)p[3] << 24) |
           ((uint64_t)p[4] << 32) |
           ((uint64_t)p[5] << 40) |
           ((uint64_t)p[6] << 48) |
           ((uint64_t)p[7] << 56);
}

static void s64_u64_le_put(uint8_t *p, uint64_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
    p[4] = (uint8_t)((v >> 32) & 0xffu);
    p[5] = (uint8_t)((v >> 40) & 0xffu);
    p[6] = (uint8_t)((v >> 48) & 0xffu);
    p[7] = (uint8_t)((v >> 56) & 0xffu);
}

static uint64_t s64_sb_commit_block_a(const s64_super *sb) {
    return sb->inode_table_start + sb->inode_table_blocks;
}

static uint64_t s64_sb_commit_block_b(const s64_super *sb) {
    return s64_u64_le_get(sb->reserved + 0);
}

static void s64_sb_set_commit_block_b(s64_super *sb, uint64_t blockno) {
    s64_u64_le_put(sb->reserved + 0, blockno);
}

static uint8_t s64_sb_active_commit_slot_hint(const s64_super *sb) {
    return (uint8_t)(sb->reserved[8] & 1u);
}

static void s64_sb_set_active_commit_slot_hint(s64_super *sb, uint8_t slot) {
    sb->reserved[8] = (uint8_t)(slot & 1u);
}

typedef struct {
    s64_commit a;
    s64_commit b;
    int valid_a;
    int valid_b;
    uint64_t blockno_a;
    uint64_t blockno_b;
} s64_commit_pair;

static uint64_t s64_sb_txn_blockno(const s64_super *sb) {
    uint64_t b = s64_sb_commit_block_b(sb);
    if (b == 0) return 0;
    return b + 1u;
}

static int s64_read_raw_block_fd(int fd, uint64_t blockno, void *buf) {
    off_t off;
    if (s64_block_offset(blockno, &off) != 0) return -1;
    return s64_pread_all(fd, buf, S64_BLOCK_SIZE, off);
}

static int s64_write_raw_block_fd(int fd, uint64_t blockno, const void *buf) {
    off_t off;
    if (s64_block_offset(blockno, &off) != 0) return -1;
    return s64_pwrite_all(fd, buf, S64_BLOCK_SIZE, off);
}

/* Single-block write with per-write durability (O_DSYNC semantics for one block).
 * Used to order inode writes before dirlog appends without flushing all dirty data. */
static int s64_write_raw_block_fd_dsync(int fd, uint64_t blockno, const void *buf) {
    struct iovec iov;
    iov.iov_base = (void *)buf;
    iov.iov_len  = S64_BLOCK_SIZE;
    off_t off;
    if (s64_block_offset(blockno, &off) != 0) return -1;
    ssize_t n = pwritev2(fd, &iov, 1, off, RWF_DSYNC);
    if (n < 0 && (errno == EOPNOTSUPP || errno == ENOSYS || errno == EINVAL)) {
        /* Host filesystem/kernel without RWF_DSYNC: plain write + fdatasync
         * gives the same single-block durability ordering. */
        if (s64_pwrite_all(fd, buf, S64_BLOCK_SIZE, off) != 0) return -1;
        return fdatasync(fd);
    }
    if (n < 0) return -1;
    if ((size_t)n != S64_BLOCK_SIZE) { errno = EIO; return -1; }
    return 0;
}

static int s64_bitmap_bytes(const s64_super *sb, size_t *out) {
    if (!sb) {
        errno = EINVAL;
        return -1;
    }
    return s64_blocks_to_size(sb->bitmap_blocks, out);
}

static int s64_inode_table_bytes(const s64_super *sb, size_t *out) {
    if (!sb) {
        errno = EINVAL;
        return -1;
    }
    return s64_blocks_to_size(sb->inode_table_blocks, out);
}

/* Read all inode table blocks (live or shadow) into a flat buffer. */
static int s64_read_inode_blocks(int fd, uint64_t start_block, uint64_t nblocks,
                                 uint8_t *out, size_t buflen) {
    size_t need = 0;
    if (!out || s64_blocks_to_size(nblocks, &need) != 0 ||
        buflen < need || start_block > UINT64_MAX - nblocks) {
        errno = EINVAL;
        return -1;
    }
    for (uint64_t i = 0; i < nblocks; ++i) {
        if (s64_read_raw_block_fd(fd, start_block + i,
                                  out + (size_t)i * S64_BLOCK_SIZE) != 0) {
            return -1;
        }
    }
    return 0;
}

static int s64_write_inode_blocks(int fd, uint64_t start_block, uint64_t nblocks,
                                  const uint8_t *in) {
    size_t ignored = 0;
    if (!in || s64_blocks_to_size(nblocks, &ignored) != 0 ||
        start_block > UINT64_MAX - nblocks) {
        errno = EINVAL;
        return -1;
    }
    for (uint64_t i = 0; i < nblocks; ++i) {
        if (s64_write_raw_block_fd(fd, start_block + i,
                                   in + (size_t)i * S64_BLOCK_SIZE) != 0) {
            return -1;
        }
    }
    return 0;
}

static int s64_read_bitmap_blocks_fd(int fd, const s64_super *sb, uint8_t *bitmap) {
    for (uint64_t i = 0; i < sb->bitmap_blocks; ++i) {
        if (s64_read_raw_block_fd(fd, sb->bitmap_start + i, bitmap + i * S64_BLOCK_SIZE) != 0) {
            return -1;
        }
    }
    return 0;
}

static int s64_write_bitmap_blocks_fd(int fd, const s64_super *sb, const uint8_t *bitmap) {
    for (uint64_t i = 0; i < sb->bitmap_blocks; ++i) {
        if (s64_write_raw_block_fd(fd, sb->bitmap_start + i, bitmap + i * S64_BLOCK_SIZE) != 0) {
            return -1;
        }
    }
    return 0;
}

static int s64_read_shadow_bitmap_blocks_fd(int fd, const s64_super *sb, uint8_t *bitmap) {
    for (uint64_t i = 0; i < sb->bitmap_blocks; ++i) {
        if (s64_read_raw_block_fd(fd, sb->shadow_bitmap_start + i, bitmap + i * S64_BLOCK_SIZE) != 0) {
            return -1;
        }
    }
    return 0;
}

static int s64_write_shadow_bitmap_blocks_fd(int fd, const s64_super *sb, const uint8_t *bitmap) {
    for (uint64_t i = 0; i < sb->bitmap_blocks; ++i) {
        if (s64_write_raw_block_fd(fd, sb->shadow_bitmap_start + i, bitmap + i * S64_BLOCK_SIZE) != 0) {
            return -1;
        }
    }
    return 0;
}

static int s64_read_bitmap(const s64_fs *fs, uint8_t *bitmap, size_t len) {
    size_t need = 0;
    if (!fs || s64_bitmap_bytes(&fs->sb, &need) != 0 || len < need) {
        errno = EINVAL;
        return -1;
    }
    return s64_read_bitmap_blocks_fd(fs->fd, &fs->sb, bitmap);
}

static int s64_bitmap_cache_ensure(s64_fs *fs) {
    if (!fs || fs->fd < 0) {
        errno = EINVAL;
        return -1;
    }
    size_t len = 0;
    if (s64_bitmap_bytes(&fs->sb, &len) != 0) return -1;
    if (!fs->bitmap_cache || fs->bitmap_cache_len != len) {
        free(fs->bitmap_cache);
        fs->bitmap_cache = (uint8_t *)calloc(1, len);
        if (!fs->bitmap_cache) {
            fs->bitmap_cache_len = 0;
            fs->bitmap_cache_valid = 0;
            errno = ENOMEM;
            return -1;
        }
        fs->bitmap_cache_len = len;
        fs->bitmap_cache_valid = 0;
        /* (Re)size the dirty-flag array: one byte per bitmap block. */
        free(fs->bitmap_dirty);
        fs->bitmap_dirty = (uint8_t *)calloc(1, (size_t)fs->sb.bitmap_blocks);
        if (!fs->bitmap_dirty) {
            fs->bitmap_dirty_len = 0;
            errno = ENOMEM;
            return -1;
        }
        fs->bitmap_dirty_len = (size_t)fs->sb.bitmap_blocks;
        fs->bitmap_dirty_any = 0;
    }
    if (!fs->bitmap_cache_valid) {
        if (s64_read_bitmap_blocks_fd(fs->fd, &fs->sb, fs->bitmap_cache) != 0) {
            return -1;
        }
        /* Bitmap content just changed underneath the incremental counter. */
        fs->free_blocks_cache_valid = 0;
        fs->bitmap_cache_valid = 1;
        /* Cache now matches disk — nothing dirty. */
        if (fs->bitmap_dirty) memset(fs->bitmap_dirty, 0, fs->bitmap_dirty_len);
        fs->bitmap_dirty_any = 0;
    }
    return 0;
}

static int s64_bitmap_cache_flush(s64_fs *fs) {
    if (!fs || fs->fd < 0 || !fs->bitmap_cache || !fs->bitmap_cache_valid) {
        errno = EINVAL;
        return -1;
    }
    if (fs->readonly) {
        errno = EACCES;
        return -1;
    }
    /* Write only the bitmap blocks touched since the last flush. Falls back to
     * a full write if dirty tracking is unavailable (e.g. array not allocated). */
    if (!fs->bitmap_dirty || fs->bitmap_dirty_len != fs->sb.bitmap_blocks) {
        return s64_write_bitmap_blocks_fd(fs->fd, &fs->sb, fs->bitmap_cache);
    }
    if (!fs->bitmap_dirty_any) {
        return 0;
    }
    for (uint64_t i = 0; i < fs->sb.bitmap_blocks; ++i) {
        if (!fs->bitmap_dirty[i]) continue;
        if (s64_write_raw_block_fd(fs->fd, fs->sb.bitmap_start + i,
                                   fs->bitmap_cache + (size_t)i * S64_BLOCK_SIZE) != 0) {
            return -1;
        }
        fs->bitmap_dirty[i] = 0u;
    }
    fs->bitmap_dirty_any = 0;
    return 0;
}

static int s64_bitmap_clear_ranges(s64_fs *fs,
                                   const s64_extent_rec *rec,
                                   uint16_t count) {
    if (!fs || fs->fd < 0) {
        errno = EINVAL;
        return -1;
    }
    if (!rec && count != 0) {
        errno = EINVAL;
        return -1;
    }
    if (fs->readonly) {
        errno = EACCES;
        return -1;
    }

    if (s64_bitmap_cache_ensure(fs) != 0) {
        return -1;
    }

    for (uint16_t i = 0; i < count; ++i) {
        if (!s64_fs_alloc_range_valid(fs, rec[i].start, rec[i].len)) {
            errno = EIO;
            return -1;
        }
        for (uint64_t j = 0; j < rec[i].len; ++j) {
            s64_bm_cache_clear(fs, rec[i].start + j);
        }
    }

    return s64_bitmap_cache_flush(fs);
}

/* Batched data-block I/O: one pread/pwrite per run of physically contiguous
 * blocks instead of one syscall (and one heap allocation) per 4 KB block.
 * CRC granularity is unchanged — every block still carries and is verified
 * against its own CRC32C. */
#define S64_IO_RUN_BLOCKS 64u /* bounce buffer cap: 64 blocks = 256 KB */

static int s64_fs_block_range_ok(const s64_fs *fs, uint64_t first, uint64_t count) {
    return fs && fs->fd >= 0 && count > 0 && first < fs->sb.total_blocks &&
           count <= fs->sb.total_blocks - first;
}

/* Read `count` contiguous raw blocks into `raw` and verify each block's CRC.
 * On success `raw` holds the blocks with their CRC fields zeroed. */
static int s64_fs_read_verify_run(const s64_fs *fs, uint64_t first_block,
                                  uint64_t count, uint8_t *raw) {
    off_t off;
    if (!s64_fs_block_range_ok(fs, first_block, count) || !raw) {
        errno = EINVAL;
        return -1;
    }
    if (s64_block_offset(first_block, &off) != 0 ||
        s64_pread_all(fs->fd, raw, (size_t)count * S64_BLOCK_SIZE, off) != 0) {
        return -1;
    }
    for (uint64_t i = 0; i < count; ++i) {
        uint8_t *blk = raw + (size_t)i * S64_BLOCK_SIZE;
        uint32_t stored = s64_data_block_crc_get(blk);
        s64_data_block_crc_set(blk, 0);
        if (stored != s64_crc32c(0, blk, S64_BLOCK_SIZE)) {
            errno = EIO;
            return -1;
        }
    }
    return 0;
}

int s64_fs_write_data_run(const s64_fs *fs, uint64_t first_block, uint64_t block_count,
                          const void *data, size_t data_len) {
    if (!s64_fs_block_range_ok(fs, first_block, block_count) ||
        (!data && data_len > 0)) {
        errno = EINVAL;
        return -1;
    }
    if (fs->readonly) {
        errno = EACCES;
        return -1;
    }
    uint64_t cap = block_count < (uint64_t)S64_IO_RUN_BLOCKS
                   ? block_count : (uint64_t)S64_IO_RUN_BLOCKS;
    uint8_t *bounce = (uint8_t *)malloc((size_t)cap * S64_BLOCK_SIZE);
    if (!bounce) {
        errno = ENOMEM;
        return -1;
    }
    const uint8_t *p = (const uint8_t *)data;
    size_t rem = data_len;
    uint64_t blockno = first_block;
    uint64_t left = block_count;
    while (left > 0) {
        uint64_t run = left < cap ? left : cap;
        memset(bounce, 0, (size_t)run * S64_BLOCK_SIZE);
        for (uint64_t i = 0; i < run; ++i) {
            uint8_t *blk = bounce + (size_t)i * S64_BLOCK_SIZE;
            size_t chunk = rem < (size_t)S64_BLOCK_DATA_SIZE ? rem : (size_t)S64_BLOCK_DATA_SIZE;
            if (chunk > 0) {
                memcpy(blk + S64_BLOCK_HDR_SIZE, p, chunk);
                p += chunk;
                rem -= chunk;
            }
            /* CRC covers the whole block with the CRC field zeroed. */
            s64_data_block_crc_set(blk, s64_crc32c(0, blk, S64_BLOCK_SIZE));
        }
        off_t off;
        if (s64_block_offset(blockno, &off) != 0 ||
            s64_pwrite_all(fs->fd, bounce, (size_t)run * S64_BLOCK_SIZE, off) != 0) {
            free(bounce);
            return -1;
        }
        blockno += run;
        left -= run;
    }
    free(bounce);
    return 0;
}

int s64_fs_inode_read_at(const s64_fs *fs, const s64_disk_inode *din,
                         uint64_t off, void *buf_out, size_t len) {
    if (!fs || fs->fd < 0 || !din) {
        errno = EINVAL;
        return -1;
    }
    if (len == 0) {
        return 0;
    }
    if (!buf_out || off > UINT64_MAX - (uint64_t)len) {
        errno = EINVAL;
        return -1;
    }

    s64_extent_rec rec[S64_EXT_TOTAL_MAX];
    uint16_t count = 0;
    uint64_t overflow_block = 0;
    if (s64_extent_map_decode(fs, din, rec, &count, &overflow_block) != 0) {
        return -1;
    }

    uint64_t first_lb = off / (uint64_t)S64_BLOCK_DATA_SIZE;
    uint64_t last_lb  = (off + (uint64_t)len - 1u) / (uint64_t)S64_BLOCK_DATA_SIZE;
    uint64_t cap = last_lb - first_lb + 1u;
    if (cap > (uint64_t)S64_IO_RUN_BLOCKS) cap = (uint64_t)S64_IO_RUN_BLOCKS;
    uint8_t *bounce = (uint8_t *)malloc((size_t)cap * S64_BLOCK_SIZE);
    if (!bounce) {
        errno = ENOMEM;
        return -1;
    }

    uint8_t *out = (uint8_t *)buf_out;
    uint64_t lb_base = 0; /* logical block index of current extent's first block */
    uint64_t pos = off;   /* current logical byte position */
    size_t out_off = 0;
    size_t rem = len;
    for (uint16_t e = 0; e < count && rem > 0; ++e) {
        uint64_t ext_len = rec[e].len;
        if (lb_base + ext_len <= first_lb) {
            lb_base += ext_len;
            continue;
        }
        if (lb_base > last_lb) break;
        uint64_t lb_from = first_lb > lb_base ? first_lb : lb_base;
        uint64_t ext_last = lb_base + ext_len - 1u;
        uint64_t lb_to = last_lb < ext_last ? last_lb : ext_last;
        uint64_t phys = rec[e].start + (lb_from - lb_base);
        uint64_t nblocks = lb_to - lb_from + 1u;
        uint64_t lb = lb_from;
        while (nblocks > 0 && rem > 0) {
            uint64_t run = nblocks < cap ? nblocks : cap;
            if (s64_fs_read_verify_run(fs, phys, run, bounce) != 0) {
                free(bounce);
                return -1;
            }
            for (uint64_t i = 0; i < run && rem > 0; ++i, ++lb) {
                uint64_t block_begin = lb * (uint64_t)S64_BLOCK_DATA_SIZE;
                size_t in_off = pos > block_begin ? (size_t)(pos - block_begin) : 0u;
                size_t take = (size_t)S64_BLOCK_DATA_SIZE - in_off;
                if (take > rem) take = rem;
                memcpy(out + out_off,
                       bounce + (size_t)i * S64_BLOCK_SIZE + S64_BLOCK_HDR_SIZE + in_off,
                       take);
                out_off += take;
                pos += (uint64_t)take;
                rem -= take;
            }
            phys += run;
            nblocks -= run;
        }
        lb_base += ext_len;
    }
    free(bounce);
    if (rem != 0) {
        errno = EIO;
        return -1;
    }
    return 0;
}

int s64_fs_inode_read_all(const s64_fs *fs, const s64_disk_inode *din, void *buf_out, size_t len) {
    return s64_fs_inode_read_at(fs, din, 0, buf_out, len);
}

int s64_fs_inode_free_blocks(s64_fs *fs, const s64_disk_inode *din) {
    if (!fs || fs->fd < 0 || !din) {
        errno = EINVAL;
        return -1;
    }
    if (fs->readonly) {
        errno = EACCES;
        return -1;
    }
    if (din->first_block == 0) {
        return 0;
    }

    if (S_ISDIR(din->mode)) {
        /* Directories use a contiguous data run at first_block/size and keep
         * dirlog_head in reserved[0..7] (not extent map data). */
        uint64_t blocks = s64_data_blocks_for_size(din->size);
        if (blocks == 0) blocks = 1;
        s64_extent_rec drec;
        drec.start = din->first_block;
        drec.len = blocks;
        return s64_bitmap_clear_ranges(fs, &drec, 1);
    }

    s64_extent_rec rec[S64_EXT_TOTAL_MAX + 1u];
    uint16_t count = 0;
    uint64_t overflow_block = 0;
    if (s64_extent_map_decode(fs, din, rec, &count, &overflow_block) != 0) {
        return -1;
    }
    if (overflow_block != 0) {
        rec[count].start = overflow_block;
        rec[count].len = 1;
        count++;
    }
    return s64_bitmap_clear_ranges(fs, rec, count);
}

static int s64_restore_shadow_if_needed(int fd, const s64_super *sb, const s64_commit *c, int apply_restore) {
    size_t bitmap_len = 0;
    size_t inode_len = 0;
    if (s64_bitmap_bytes(sb, &bitmap_len) != 0 ||
        s64_inode_table_bytes(sb, &inode_len) != 0) {
        return -1;
    }
    uint8_t *bitmap = calloc(1, bitmap_len);
    uint8_t *inode_tbl = calloc(1, inode_len);
    uint8_t *shadow_bitmap = calloc(1, bitmap_len);
    uint8_t *shadow_inode_tbl = calloc(1, inode_len);
    if (!bitmap || !inode_tbl || !shadow_bitmap || !shadow_inode_tbl) {
        free(bitmap); free(inode_tbl); free(shadow_bitmap); free(shadow_inode_tbl);
        errno = ENOMEM;
        return -1;
    }

    if (s64_read_bitmap_blocks_fd(fd, sb, bitmap) != 0 ||
        s64_read_inode_blocks(fd, sb->inode_table_start, sb->inode_table_blocks, inode_tbl, inode_len) != 0 ||
        s64_read_shadow_bitmap_blocks_fd(fd, sb, shadow_bitmap) != 0 ||
        s64_read_inode_blocks(fd, sb->shadow_inode_start, sb->inode_table_blocks, shadow_inode_tbl, inode_len) != 0) {
        s64_open_debugf("restore_shadow: read failed bitmap_start=%" PRIu64
                        " inode_start=%" PRIu64 " shadow_bitmap_start=%" PRIu64
                        " shadow_inode_start=%" PRIu64 " errno=%d",
                        sb->bitmap_start, sb->inode_table_start,
                        sb->shadow_bitmap_start, sb->shadow_inode_start, errno);
        free(bitmap); free(inode_tbl); free(shadow_bitmap); free(shadow_inode_tbl);
        return -1;
    }

    uint32_t active_bitmap = s64_crc32c(0, bitmap, bitmap_len);
    uint32_t active_inode  = s64_crc32c(0, inode_tbl, inode_len);
    if (active_bitmap == c->bitmap_crc32c && active_inode == c->inode_crc32c) {
        s64_open_debugf("restore_shadow: active primary matches commit gen=%" PRIu32
                        " bitmap_crc=0x%08x inode_crc=0x%08x",
                        c->generation, active_bitmap, active_inode);
        free(bitmap); free(inode_tbl); free(shadow_bitmap); free(shadow_inode_tbl);
        return 0;
    }

    uint32_t sbm  = s64_crc32c(0, shadow_bitmap, bitmap_len);
    uint32_t sino = s64_crc32c(0, shadow_inode_tbl, inode_len);
    if (sbm != c->shadow_bitmap_crc32c || sino != c->shadow_inode_crc32c) {
        s64_open_debugf("restore_shadow: CRC mismatch and no valid shadow fallback "
                        "gen=%" PRIu32 " active(bm=0x%08x ino=0x%08x) "
                        "expect_primary(bm=0x%08x ino=0x%08x) "
                        "shadow(bm=0x%08x ino=0x%08x) "
                        "expect_shadow(bm=0x%08x ino=0x%08x)",
                        c->generation,
                        active_bitmap, active_inode,
                        c->bitmap_crc32c, c->inode_crc32c,
                        sbm, sino,
                        c->shadow_bitmap_crc32c, c->shadow_inode_crc32c);
        free(bitmap); free(inode_tbl); free(shadow_bitmap); free(shadow_inode_tbl);
        errno = EIO;
        return -1;
    }

    if (!apply_restore) {
        s64_open_debugf("restore_shadow: primary dirty; shadow valid in readonly path gen=%" PRIu32,
                        c->generation);
        free(bitmap); free(inode_tbl); free(shadow_bitmap); free(shadow_inode_tbl);
        return 0;
    }

    if (s64_write_bitmap_blocks_fd(fd, sb, shadow_bitmap) != 0 ||
        s64_write_inode_blocks(fd, sb->inode_table_start, sb->inode_table_blocks, shadow_inode_tbl) != 0 ||
        fsync(fd) != 0) {
        s64_open_debugf("restore_shadow: writeback of shadow->primary failed errno=%d", errno);
        free(bitmap); free(inode_tbl); free(shadow_bitmap); free(shadow_inode_tbl);
        return -1;
    }
    s64_open_debugf("restore_shadow: restored shadow->primary gen=%" PRIu32, c->generation);
    free(bitmap); free(inode_tbl); free(shadow_bitmap); free(shadow_inode_tbl);
    return 0;
}

static int s64_recover_if_active_shadow_coherent(int fd, const s64_super *sb) {
    size_t bitmap_len = 0;
    size_t inode_len = 0;
    if (s64_bitmap_bytes(sb, &bitmap_len) != 0 ||
        s64_inode_table_bytes(sb, &inode_len) != 0) {
        return -1;
    }
    uint8_t *bitmap = calloc(1, bitmap_len);
    uint8_t *inode_tbl = calloc(1, inode_len);
    uint8_t *shadow_bitmap = calloc(1, bitmap_len);
    uint8_t *shadow_inode_tbl = calloc(1, inode_len);
    if (!bitmap || !inode_tbl || !shadow_bitmap || !shadow_inode_tbl) {
        free(bitmap); free(inode_tbl); free(shadow_bitmap); free(shadow_inode_tbl);
        errno = ENOMEM;
        return -1;
    }

    if (s64_read_bitmap_blocks_fd(fd, sb, bitmap) != 0 ||
        s64_read_inode_blocks(fd, sb->inode_table_start, sb->inode_table_blocks, inode_tbl, inode_len) != 0 ||
        s64_read_shadow_bitmap_blocks_fd(fd, sb, shadow_bitmap) != 0 ||
        s64_read_inode_blocks(fd, sb->shadow_inode_start, sb->inode_table_blocks, shadow_inode_tbl, inode_len) != 0) {
        free(bitmap); free(inode_tbl); free(shadow_bitmap); free(shadow_inode_tbl);
        return -1;
    }

    uint32_t active_bitmap = s64_crc32c(0, bitmap, bitmap_len);
    uint32_t active_inode  = s64_crc32c(0, inode_tbl, inode_len);
    uint32_t sbm           = s64_crc32c(0, shadow_bitmap, bitmap_len);
    uint32_t sino          = s64_crc32c(0, shadow_inode_tbl, inode_len);
    free(bitmap); free(inode_tbl); free(shadow_bitmap); free(shadow_inode_tbl);

    if (active_bitmap == sbm && active_inode == sino) {
        s64_open_debugf("recover: commit mismatch fallback accepted coherent active==shadow "
                        "(bm=0x%08x ino=0x%08x)", active_bitmap, active_inode);
        return 0;
    }
    errno = EIO;
    return -1;
}

static int s64_read_commit_pair(int fd, const s64_super *sb, s64_commit_pair *pair) {
    if (!sb || !pair) {
        errno = EINVAL;
        return -1;
    }
    if (sb->shadow_bitmap_start == 0) {
        s64_open_debugf("select_commit: invalid superblock shadow_bitmap_start=0");
        errno = EIO;
        return -1;
    }

    memset(pair, 0, sizeof(*pair));
    pair->blockno_a = s64_sb_commit_block_a(sb);
    pair->blockno_b = s64_sb_commit_block_b(sb);

    uint8_t *block_a = (uint8_t *)calloc(1, S64_BLOCK_SIZE);
    uint8_t *block_b = (uint8_t *)calloc(1, S64_BLOCK_SIZE);
    if (!block_a || !block_b) {
        free(block_a);
        free(block_b);
        errno = ENOMEM;
        return -1;
    }

    if (s64_read_raw_block_fd(fd, pair->blockno_a, block_a) != 0) {
        s64_open_debugf("select_commit: read commit A block %" PRIu64 " failed errno=%d",
                        pair->blockno_a, errno);
        free(block_a);
        free(block_b);
        return -1;
    }
    if (pair->blockno_b != 0 && s64_read_raw_block_fd(fd, pair->blockno_b, block_b) != 0) {
        s64_open_debugf("select_commit: read commit B block %" PRIu64 " failed errno=%d",
                        pair->blockno_b, errno);
        free(block_a);
        free(block_b);
        return -1;
    }

    if (s64_commit_decode(&pair->a, block_a) == 0 &&
        pair->a.magic == S64_COMMIT_MAGIC &&
        pair->a.version == S64_SUPER_VERSION &&
        pair->a.commit_crc32c == s64_commit_crc(&pair->a)) {
        pair->valid_a = 1;
    }
    if (pair->blockno_b != 0 &&
        s64_commit_decode(&pair->b, block_b) == 0 &&
        pair->b.magic == S64_COMMIT_MAGIC &&
        pair->b.version == S64_SUPER_VERSION &&
        pair->b.commit_crc32c == s64_commit_crc(&pair->b)) {
        pair->valid_b = 1;
    }
    free(block_a);
    free(block_b);

    if (!pair->valid_a && !pair->valid_b) {
        s64_open_debugf("select_commit: neither commit valid block_a=%" PRIu64 " block_b=%" PRIu64,
                        pair->blockno_a, pair->blockno_b);
        errno = EIO;
        return -1;
    }
    return 0;
}

int s64_fs_select_active_commit(int fd, const s64_super *sb, s64_commit *out) {
    if (!sb || !out) {
        errno = EINVAL;
        return -1;
    }

    s64_commit_pair pair;
    if (s64_read_commit_pair(fd, sb, &pair) != 0) {
        return -1;
    }

    const s64_commit *selected = NULL;
    if (pair.valid_a && !pair.valid_b) {
        selected = &pair.a;
    } else if (!pair.valid_a && pair.valid_b) {
        selected = &pair.b;
    } else if (pair.a.generation != pair.b.generation) {
        selected = s64_generation_newer(pair.a.generation, pair.b.generation)
                 ? &pair.a : &pair.b;
    } else {
        selected = (s64_sb_active_commit_slot_hint(sb) == S64_COMMIT_SLOT_B) ? &pair.b : &pair.a;
    }

    *out = *selected;
    s64_open_debugf("select_commit: chose gen=%" PRIu32 " valid_a=%d valid_b=%d active_hint=%u",
                    selected->generation, pair.valid_a, pair.valid_b, (unsigned)s64_sb_active_commit_slot_hint(sb));
    return 0;
}

static int s64_recover_from_commit(int fd, const s64_super *sb, int apply_restore) {
    s64_commit_pair pair;
    if (s64_read_commit_pair(fd, sb, &pair) != 0) return -1;

    const s64_commit *first = NULL;
    const s64_commit *second = NULL;
    if (pair.valid_a && pair.valid_b) {
        if (s64_generation_newer(pair.a.generation, pair.b.generation)) {
            first = &pair.a; second = &pair.b;
        } else if (s64_generation_newer(pair.b.generation, pair.a.generation)) {
            first = &pair.b; second = &pair.a;
        } else if (s64_sb_active_commit_slot_hint(sb) == S64_COMMIT_SLOT_B) {
            first = &pair.b; second = &pair.a;
        } else {
            first = &pair.a; second = &pair.b;
        }
    } else if (pair.valid_a) {
        first = &pair.a;
    } else if (pair.valid_b) {
        first = &pair.b;
    } else {
        errno = EIO;
        return -1;
    }

    if (first && s64_restore_shadow_if_needed(fd, sb, first, apply_restore) == 0) {
        s64_open_debugf("recover: selected commit gen=%" PRIu32 " succeeded", first->generation);
        return 0;
    }

    if (second) {
        int first_err = errno;
        s64_open_debugf("recover: selected commit gen=%" PRIu32
                        " failed errno=%d; trying fallback gen=%" PRIu32,
                        first ? first->generation : 0, first_err, second->generation);
        if (s64_restore_shadow_if_needed(fd, sb, second, apply_restore) == 0) {
            s64_open_debugf("recover: fallback commit gen=%" PRIu32 " succeeded", second->generation);
            return 0;
        }
        s64_open_debugf("recover: fallback commit gen=%" PRIu32 " failed errno=%d",
                        second->generation, errno);
    }
    if (s64_recover_if_active_shadow_coherent(fd, sb) == 0) {
        return 0;
    }
    errno = EIO;
    return -1;
}

static int s64_open_txn_classify(int fd, const s64_super *sb, int writable) {
    uint64_t txn_blockno = s64_sb_txn_blockno(sb);
    uint8_t block[S64_BLOCK_SIZE];
    s64_txn_header txn;
    s64_txn_class cls;

    if (txn_blockno == 0) {
        return 0;
    }
    if (s64_read_raw_block_fd(fd, txn_blockno, block) != 0) {
        return -1;
    }
    cls = s64_txn_classify(block, &txn);
    (void)txn;
    if (cls == S64_TXN_CLASS_ZERO) return 0;
    if (cls == S64_TXN_CLASS_PENDING) {
        /* W7: shadow restore (already run) reverted bitmap+inode to last
         * checkpoint. Clear the stale PENDING block so subsequent mounts
         * start clean instead of re-classifying PENDING indefinitely. */
        s64_open_debugf("txn_classify: PENDING on open — clearing txn_block");
        if (writable) {
            uint8_t zero[S64_BLOCK_SIZE];
            memset(zero, 0, sizeof(zero));
            if (s64_write_raw_block_fd(fd, txn_blockno, zero) != 0) return -1;
        }
        return 0;
    }
    if (cls == S64_TXN_CLASS_COMMITTED) return 0;
    return 0; /* INVALID: shadow restore already ran; treat as absent */
}

static int s64_txn_write_state(s64_fs *fs, uint32_t state, uint64_t txn_id, uint64_t parent_gen) {
    uint64_t txn_blockno;
    uint8_t block[S64_BLOCK_SIZE];
    s64_txn_header txn;

    if (!fs || fs->fd < 0) {
        errno = EINVAL;
        return -1;
    }
    txn_blockno = s64_sb_txn_blockno(&fs->sb);
    if (txn_blockno == 0) {
        return 0;
    }
    memset(&txn, 0, sizeof(txn));
    txn.magic = S64_TXN_MAGIC;
    txn.txn_id = txn_id;
    txn.parent_checkpoint_gen = parent_gen;
    txn.kind = S64_TXN_KIND_EXTEND;
    txn.state = state;
    txn.crc32c = s64_txn_crc(&txn);
    s64_txn_encode_block(block, &txn);
    if (s64_write_raw_block_fd(fs->fd, txn_blockno, block) != 0) {
        return -1;
    }
    return 0;
}

static int s64_txn_clear_block(s64_fs *fs) {
    uint8_t zero[S64_BLOCK_SIZE];
    uint64_t txn_blockno;

    if (!fs || fs->fd < 0) {
        errno = EINVAL;
        return -1;
    }
    txn_blockno = s64_sb_txn_blockno(&fs->sb);
    if (txn_blockno == 0) {
        return 0;
    }
    memset(zero, 0, sizeof(zero));
    if (s64_write_raw_block_fd(fs->fd, txn_blockno, zero) != 0) {
        return -1;
    }
    return 0;
}

/* Single source of truth for Slim64FS on-disk layout geometry.
 * Both s64_fs_format() and slim64fs-mkfs dry-run/reporting use this.
 * Never reimplement this formula elsewhere. */
int s64_fs_compute_layout(uint64_t total_blocks, s64_format_layout *out) {
    if (!out || total_blocks == 0 ||
        total_blocks > (uint64_t)INT64_MAX / (uint64_t)S64_BLOCK_SIZE) {
        errno = EINVAL;
        return -1;
    }

    memset(out, 0, sizeof(*out));
    out->total_blocks = total_blocks;

    {
        uint64_t volume_bytes = total_blocks * (uint64_t)S64_BLOCK_SIZE;
        uint64_t inode_count = volume_bytes / (64u * 1024u);
        if (inode_count < 4096u) inode_count = 4096u;
        out->inode_count = inode_count;
    }

    out->bitmap_start = 1u;
    out->bitmap_blocks = total_blocks / ((uint64_t)S64_BLOCK_SIZE * 8u) +
                         (uint64_t)((total_blocks % ((uint64_t)S64_BLOCK_SIZE * 8u)) != 0u);
    out->inode_table_blocks = out->inode_count / S64_INODES_PER_BLOCK +
                              (uint64_t)((out->inode_count % S64_INODES_PER_BLOCK) != 0u);
    if (s64_u64_add(out->bitmap_start, out->bitmap_blocks, &out->inode_table_start) != 0 ||
        s64_u64_add(out->inode_table_start, out->inode_table_blocks, &out->commit_block_a) != 0 ||
        s64_u64_add(out->commit_block_a, 1u, &out->commit_block_b) != 0 ||
        s64_u64_add(out->commit_block_b, 1u, &out->txn_block) != 0 ||
        s64_u64_add(out->txn_block, 1u, &out->shadow_bitmap_start) != 0 ||
        s64_u64_add(out->shadow_bitmap_start, out->bitmap_blocks, &out->shadow_inode_start) != 0 ||
        s64_u64_add(out->shadow_inode_start, out->inode_table_blocks, &out->alloc_start) != 0) {
        return -1;
    }

    if (out->alloc_start >= total_blocks) {
        errno = EINVAL;
        return -1;
    }

    out->alloc_len = total_blocks - out->alloc_start;
    return 0;
}

/* Canonical superblock CRC. Always computed over the on-disk serialized form so
 * format, mount, and checkpoint agree regardless of host struct layout, padding,
 * or endianness. Operates on a copy so the caller's sb is never disturbed. */
static uint32_t s64_super_crc(const s64_super *sb) {
    s64_super tmp = *sb;
    tmp.sb_crc32c = 0;
    uint8_t disk[S64_DISK_SUPER_SIZE];
    s64_super_encode(disk, &tmp);
    return s64_crc32c(0, disk, S64_DISK_SUPER_SIZE);
}

static int s64_validate_super_geometry(int fd, const s64_super *sb) {
    const uint64_t bits_per_bitmap_block = (uint64_t)S64_BLOCK_SIZE * 8u;
    uint64_t min_bitmap_blocks;
    uint64_t cursor;
    uint64_t commit_block_a;
    uint64_t commit_block_b;
    uint64_t legacy_shadow_start;
    uint64_t current_shadow_start;
    size_t ignored = 0;
    struct stat st;

    if (fd < 0 || !sb || sb->block_size != S64_BLOCK_SIZE ||
        sb->total_blocks == 0 ||
        sb->total_blocks > (uint64_t)INT64_MAX / (uint64_t)S64_BLOCK_SIZE ||
        sb->root_ino != 1u ||
        sb->bitmap_start != 1u ||
        sb->bitmap_blocks == 0 ||
        sb->inode_table_blocks == 0 ||
        sb->inode_count == 0 ||
        sb->inode_table_blocks != (sb->inode_count / S64_INODES_PER_BLOCK +
                                   (uint64_t)((sb->inode_count % S64_INODES_PER_BLOCK) != 0u))) {
        goto invalid;
    }

    min_bitmap_blocks = sb->total_blocks / bits_per_bitmap_block +
                        (uint64_t)((sb->total_blocks % bits_per_bitmap_block) != 0u);
    if (sb->bitmap_blocks < min_bitmap_blocks ||
        s64_u64_add(sb->bitmap_start, sb->bitmap_blocks, &cursor) != 0 ||
        sb->inode_table_start != cursor ||
        s64_u64_add(cursor, sb->inode_table_blocks, &commit_block_a) != 0 ||
        commit_block_a >= sb->total_blocks) {
        goto invalid;
    }

    commit_block_b = s64_sb_commit_block_b(sb);
    if (commit_block_b != 0) {
        if (s64_u64_add(commit_block_a, 1u, &cursor) != 0 ||
            commit_block_b != cursor ||
            s64_u64_add(cursor, 2u, &cursor) != 0 ||
            sb->shadow_bitmap_start != cursor) {
            goto invalid;
        }
    } else {
        if (s64_u64_add(commit_block_a, 1u, &legacy_shadow_start) != 0 ||
            s64_u64_add(legacy_shadow_start, 2u, &current_shadow_start) != 0 ||
            (sb->shadow_bitmap_start != legacy_shadow_start &&
             sb->shadow_bitmap_start != current_shadow_start)) {
            goto invalid;
        }
    }

    cursor = sb->shadow_bitmap_start;
    if (s64_u64_add(cursor, sb->bitmap_blocks, &cursor) != 0 ||
        sb->shadow_inode_start != cursor ||
        s64_u64_add(cursor, sb->inode_table_blocks, &cursor) != 0 ||
        sb->alloc_start != cursor ||
        sb->alloc_start >= sb->total_blocks ||
        sb->alloc_len != sb->total_blocks - sb->alloc_start ||
        s64_bitmap_bytes(sb, &ignored) != 0 ||
        s64_inode_table_bytes(sb, &ignored) != 0) {
        goto invalid;
    }

    if (fstat(fd, &st) != 0) return -1;
    if (S_ISREG(st.st_mode)) {
        uint64_t required = sb->total_blocks * (uint64_t)S64_BLOCK_SIZE;
        if (st.st_size < 0 || (uint64_t)st.st_size < required) {
            errno = EIO;
            return -1;
        }
    } else if (S_ISBLK(st.st_mode)) {
        /* A superblock claiming more blocks than the device holds must fail
         * at mount, not with asymmetric EIOs mid-operation (mirrors format). */
        uint64_t required = sb->total_blocks * (uint64_t)S64_BLOCK_SIZE;
        off_t dev_size = lseek(fd, 0, SEEK_END);
        if (dev_size < 0 || (uint64_t)dev_size < required) {
            errno = EIO;
            return -1;
        }
    }
    return 0;

invalid:
    errno = EIO;
    return -1;
}

/* Advisory image lock: one writer XOR many readers per image. Prevents two
 * mounts (or mkfs/fsck against a mounted image) from silently corrupting
 * state neither CRC layer can detect. Released automatically on close/exit. */
static int s64_fs_lock_image(int fd, int exclusive) {
    if (flock(fd, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) != 0) {
        if (errno == EWOULDBLOCK) errno = EBUSY;
        return -1;
    }
    return 0;
}

/* Does the target already hold a structurally valid slim64fs superblock?
 * Read-only probe; any read/decode failure counts as "no". */
static int s64_fs_has_valid_superblock(int fd) {
    uint8_t sb_disk[S64_DISK_SUPER_SIZE];
    s64_super sb;
    if (s64_pread_all(fd, sb_disk, S64_DISK_SUPER_SIZE, 0) != 0) return 0;
    if (s64_super_decode(&sb, sb_disk) != 0) return 0;
    return sb.magic == S64_SUPER_MAGIC && sb.sb_crc32c == s64_super_crc(&sb);
}

static int s64_fs_format_impl(const char *path, uint64_t total_blocks, int force) {
    if (!path || total_blocks == 0) {
        errno = EINVAL;
        return -1;
    }

    s64_format_layout layout;
    if (s64_fs_compute_layout(total_blocks, &layout) != 0) {
        return -1;
    }

    struct stat st;
    int have_stat = (stat(path, &st) == 0);
    int is_block_device = have_stat && S_ISBLK(st.st_mode);

    /* Open without O_TRUNC: the image lock and the existing-filesystem guard
     * must both pass before anything destructive happens. O_NOFOLLOW refuses
     * a symlinked regular-file target so a wrong path or symlink race cannot
     * redirect the ftruncate below onto an unrelated file. */
    int fd = is_block_device ? open(path, O_RDWR)
                             : open(path, O_CREAT | O_RDWR | O_NOFOLLOW, 0644);
    if (fd < 0) {
        return -1;
    }
    if (s64_fs_lock_image(fd, 1) != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    if (!force) {
        if (s64_fs_has_valid_superblock(fd)) {
            close(fd);
            errno = EEXIST;
            return -1;
        }
        /* Any other pre-existing regular file: refuse rather than truncate
         * unrelated data. Only s64_fs_format_force may overwrite it. */
        if (!is_block_device && have_stat && S_ISREG(st.st_mode)) {
            close(fd);
            errno = EEXIST;
            return -1;
        }
    }

    /* Allocate file size: total_blocks * S64_BLOCK_SIZE. */
    off_t size = (off_t)(total_blocks * (uint64_t)S64_BLOCK_SIZE);
    if (!is_block_device &&
        (ftruncate(fd, 0) != 0 || ftruncate(fd, size) != 0)) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    if (is_block_device) {
        /* Regular files are sized by ftruncate above; a block device must
         * already be at least as large as the requested geometry. */
        off_t dev_size = lseek(fd, 0, SEEK_END);
        if (dev_size < 0 || dev_size < size) {
            close(fd);
            errno = ENOSPC;
            return -1;
        }
    }

    s64_super sb;
    memset(&sb, 0, sizeof(sb));
    sb.magic        = S64_SUPER_MAGIC;
    sb.version      = S64_SUPER_VERSION;
    sb.block_size   = S64_BLOCK_SIZE;
    sb.total_blocks = total_blocks;
    sb.root_ino     = 1;  /* root inode is 1 by convention */

    sb.bitmap_start = layout.bitmap_start;
    sb.bitmap_blocks = layout.bitmap_blocks;
    sb.inode_table_start = layout.inode_table_start;
    sb.inode_table_blocks = layout.inode_table_blocks;
    sb.inode_count = layout.inode_count;
    sb.shadow_bitmap_start = layout.shadow_bitmap_start;
    sb.shadow_inode_start = layout.shadow_inode_start;
    s64_sb_set_commit_block_b(&sb, layout.commit_block_b);
    s64_sb_set_active_commit_slot_hint(&sb, S64_COMMIT_SLOT_A);
    sb.alloc_start = layout.alloc_start;
    sb.alloc_len = layout.alloc_len;

    /* Compute CRC32C over the serialized superblock (see s64_super_crc). */
    sb.sb_crc32c = s64_super_crc(&sb);

    /* Write superblock to block 0. */
    uint8_t sb_disk[S64_DISK_SUPER_SIZE];
    s64_super_encode(sb_disk, &sb);
    if (s64_pwrite_all(fd, sb_disk, S64_DISK_SUPER_SIZE, 0) != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }

    /* Initialize bitmap block: mark all reserved metadata blocks used. */
    size_t bitmap_len = 0;
    if (s64_bitmap_bytes(&sb, &bitmap_len) != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    uint8_t *bitmap = calloc(1, bitmap_len);
    if (!bitmap) {
        int err = ENOMEM;
        close(fd);
        errno = err;
        return -1;
    }
    for (uint64_t b = 0; b < total_blocks && b < sb.alloc_start; ++b) {
        s64_bm_set(bitmap, b);
    }

    const uint32_t bitmap_crc = s64_crc32c(0, bitmap, bitmap_len);
    if (s64_write_bitmap_blocks_fd(fd, &sb, bitmap) != 0) {
        int err = errno;
        free(bitmap);
        close(fd);
        errno = err;
        return -1;
    }
    if (s64_write_shadow_bitmap_blocks_fd(fd, &sb, bitmap) != 0) {
        int err = errno;
        free(bitmap);
        close(fd);
        errno = err;
        return -1;
    }
    free(bitmap);

    /* Zero-initialise all live inode table blocks. */
    uint8_t *zero = (uint8_t *)calloc(1, S64_BLOCK_SIZE);
    if (!zero) {
        int err = ENOMEM;
        close(fd);
        errno = err;
        return -1;
    }
    for (uint64_t i = 0; i < sb.inode_table_blocks; ++i) {
        uint64_t blkno = sb.inode_table_start + i;
        if (total_blocks > blkno &&
            s64_write_raw_block_fd(fd, blkno, zero) != 0) {
            int err = errno;
            free(zero);
            close(fd);
            errno = err;
            return -1;
        }
    }

    /* Commit block. */
    if (total_blocks > layout.commit_block_a &&
        s64_write_raw_block_fd(fd, layout.commit_block_a, zero) != 0) {
        int err = errno;
        free(zero);
        close(fd);
        errno = err;
        return -1;
    }
    if (total_blocks > layout.commit_block_b &&
        s64_write_raw_block_fd(fd, layout.commit_block_b, zero) != 0) {
        int err = errno;
        free(zero);
        close(fd);
        errno = err;
        return -1;
    }

    if (total_blocks > layout.txn_block &&
        s64_write_raw_block_fd(fd, layout.txn_block, zero) != 0) {
        int err = errno;
        free(zero);
        close(fd);
        errno = err;
        return -1;
    }

    /* Shadow inode table blocks. */
    for (uint64_t i = 0; i < sb.inode_table_blocks; ++i) {
        uint64_t blkno = sb.shadow_inode_start + i;
        if (total_blocks > blkno && s64_write_raw_block_fd(fd, blkno, zero) != 0) {
            int err = errno;
            free(zero);
            close(fd);
            errno = err;
            return -1;
        }
    }

    s64_commit c;
    memset(&c, 0, sizeof(c));
    c.magic = S64_COMMIT_MAGIC;
    c.version = S64_SUPER_VERSION;
    c.generation = 0;
    c.bitmap_crc32c = bitmap_crc;
    c.shadow_bitmap_crc32c = c.bitmap_crc32c;
    size_t inode_len = 0;
    if (s64_inode_table_bytes(&sb, &inode_len) != 0) {
        int err = errno;
        free(zero);
        close(fd);
        errno = err;
        return -1;
    }
    uint8_t *inode_zero = (uint8_t *)calloc(1, inode_len);
    if (!inode_zero) {
        int err = ENOMEM;
        free(zero);
        close(fd);
        errno = err;
        return -1;
    }
    c.inode_crc32c = s64_crc32c(0, inode_zero, inode_len);
    c.shadow_inode_crc32c = c.inode_crc32c;
    free(inode_zero);
    c.commit_crc32c = s64_commit_crc(&c);
    uint8_t *commit_disk = (uint8_t *)calloc(1, S64_BLOCK_SIZE);
    if (!commit_disk) {
        int err = ENOMEM;
        free(zero);
        close(fd);
        errno = err;
        return -1;
    }
    s64_commit_encode(commit_disk, &c);
    if (s64_write_raw_block_fd(fd, layout.commit_block_a, commit_disk) != 0 ||
        s64_write_raw_block_fd(fd, layout.commit_block_b, commit_disk) != 0 ||
        fsync(fd) != 0) {
        int err = errno;
        free(commit_disk);
        free(zero);
        close(fd);
        errno = err;
        return -1;
    }

    free(commit_disk);
    free(zero);
    close(fd);
    return 0;
}

int s64_fs_format(const char *path, uint64_t total_blocks) {
    return s64_fs_format_impl(path, total_blocks, 0);
}

/* Reformats even over an existing valid filesystem — CLI --force path only. */
int s64_fs_format_force(const char *path, uint64_t total_blocks) {
    return s64_fs_format_impl(path, total_blocks, 1);
}

int s64_fs_open(s64_fs *fs, const char *path) {
    if (!fs || !path) {
        errno = EINVAL;
        return -1;
    }
    memset(fs, 0, sizeof(*fs));
    fs->fd = -1;

    int fd = open(path, O_RDWR);
    if (fd < 0) {
        return -1;
    }
    if (s64_fs_lock_image(fd, 1) != 0) {
        int err = errno;
        s64_open_debugf("open: image locked by another process errno=%d", err);
        close(fd);
        errno = err;
        return -1;
    }

    uint8_t sb_disk[S64_DISK_SUPER_SIZE];
    if (s64_pread_all(fd, sb_disk, S64_DISK_SUPER_SIZE, 0) != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    s64_super sb;
    if (s64_super_decode(&sb, sb_disk) != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }

    /* Validate magic and version. */
    if (sb.magic != S64_SUPER_MAGIC) {
        s64_open_debugf("open: bad superblock magic=0x%016" PRIx64, sb.magic);
        close(fd);
        errno = EINVAL;
        return -1;
    }
    if (sb.version != S64_SUPER_VERSION) {
        s64_open_debugf("open: unsupported superblock version=%u expected=%u",
                        sb.version, (unsigned)S64_SUPER_VERSION);
        close(fd);
        errno = ENOTSUP;
        return -1;
    }

    /* Validate CRC. */
    uint32_t stored_crc = sb.sb_crc32c;
    uint32_t calc_crc = s64_super_crc(&sb);
    if (stored_crc != calc_crc) {
        s64_open_debugf("open: superblock CRC mismatch stored=0x%08x calc=0x%08x",
                        stored_crc, calc_crc);
        close(fd);
        errno = EIO;
        return -1;
    }

    if (s64_validate_super_geometry(fd, &sb) != 0) {
        int err = errno;
        s64_open_debugf("open: invalid superblock geometry errno=%d", err);
        close(fd);
        errno = err;
        return -1;
    }

    if (s64_recover_from_commit(fd, &sb, 1) != 0) {
        int err = errno;
        s64_open_debugf("open: recover_from_commit failed errno=%d", err);
        close(fd);
        errno = err;
        return -1;
    }
    if (s64_open_txn_classify(fd, &sb, 1) != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }

    fs->fd = fd;
    fs->readonly = 0;
    fs->sb = sb;
    fs->alloc_cursor = sb.alloc_start;
    fs->used_inodes_cache_valid = 0;
    fs->inode_blk_cache_valid = 0;
    fs->inode_blk_cache_dirty = 0;
    fs->bitmap_cache_valid = 0;
    fs->free_blocks_cache_valid = 0;
    return 0;
}

int s64_fs_open_readonly(s64_fs *fs, const char *path) {
    if (!fs || !path) {
        errno = EINVAL;
        return -1;
    }
    memset(fs, 0, sizeof(*fs));
    fs->fd = -1;

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    if (s64_fs_lock_image(fd, 0) != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }

    uint8_t sb_disk[S64_DISK_SUPER_SIZE];
    if (s64_pread_all(fd, sb_disk, S64_DISK_SUPER_SIZE, 0) != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    s64_super sb;
    if (s64_super_decode(&sb, sb_disk) != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }

    if (sb.magic != S64_SUPER_MAGIC) {
        close(fd);
        errno = EINVAL;
        return -1;
    }
    if (sb.version != S64_SUPER_VERSION) {
        close(fd);
        errno = ENOTSUP;
        return -1;
    }

    uint32_t stored_crc = sb.sb_crc32c;
    uint32_t calc_crc = s64_super_crc(&sb);
    if (stored_crc != calc_crc) {
        close(fd);
        errno = EIO;
        return -1;
    }

    if (s64_validate_super_geometry(fd, &sb) != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }

    if (s64_recover_from_commit(fd, &sb, 0) != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    if (s64_open_txn_classify(fd, &sb, 0) != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }

    fs->fd = fd;
    fs->readonly = 1;
    fs->sb = sb;
    fs->alloc_cursor = sb.alloc_start;
    fs->used_inodes_cache_valid = 0;
    fs->inode_blk_cache_valid = 0;
    fs->inode_blk_cache_dirty = 0;
    fs->bitmap_cache_valid = 0;
    fs->free_blocks_cache_valid = 0;
    return 0;
}

void s64_fs_close(s64_fs *fs) {
    if (!fs) return;
    free(fs->bitmap_cache);
    fs->bitmap_cache = NULL;
    fs->bitmap_cache_len = 0;
    fs->bitmap_cache_valid = 0;
    fs->free_blocks_cache_valid = 0;
    free(fs->bitmap_dirty);
    fs->bitmap_dirty = NULL;
    fs->bitmap_dirty_len = 0;
    fs->bitmap_dirty_any = 0;
    if (fs->fd >= 0) {
        close(fs->fd);
    }
    fs->fd = -1;
}

int s64_fs_checkpoint(s64_fs *fs) {
    if (!fs || fs->fd < 0) {
        errno = EINVAL;
        return -1;
    }
    if (fs->readonly) {
        errno = EACCES;
        return -1;
    }

    size_t bitmap_len = 0;
    size_t inode_len = 0;
    if (s64_bitmap_bytes(&fs->sb, &bitmap_len) != 0 ||
        s64_inode_table_bytes(&fs->sb, &inode_len) != 0) {
        return -1;
    }
    uint8_t *bitmap = calloc(1, bitmap_len);
    uint8_t *inode_tbl = calloc(1, inode_len);
    if (!bitmap || !inode_tbl) {
        free(bitmap); free(inode_tbl);
        errno = ENOMEM;
        return -1;
    }

    if (s64_txn_clear_block(fs) != 0) {
        free(bitmap); free(inode_tbl);
        return -1;
    }

    if (s64_read_bitmap(fs, bitmap, bitmap_len) != 0) { free(bitmap); free(inode_tbl); return -1; }
    if (s64_read_inode_blocks(fs->fd, fs->sb.inode_table_start, fs->sb.inode_table_blocks,
                              inode_tbl, inode_len) != 0) {
        free(bitmap); free(inode_tbl);
        return -1;
    }

    /* Write shadow copies. */
    if (s64_write_shadow_bitmap_blocks_fd(fs->fd, &fs->sb, bitmap) != 0) { free(bitmap); free(inode_tbl); return -1; }
    if (s64_write_inode_blocks(fs->fd, fs->sb.shadow_inode_start, fs->sb.inode_table_blocks, inode_tbl) != 0) {
        free(bitmap); free(inode_tbl);
        return -1;
    }
    /* Seal the shadow before publishing a new commit record. */
    if (fsync(fs->fd) != 0) {
        free(bitmap); free(inode_tbl);
        return -1;
    }

    s64_commit c;
    memset(&c, 0, sizeof(c));
    c.magic = S64_COMMIT_MAGIC;
    c.version = S64_SUPER_VERSION;
    c.generation = ++fs->sb.generation;
    c.bitmap_crc32c        = s64_crc32c(0, bitmap, bitmap_len);
    c.inode_crc32c         = s64_crc32c(0, inode_tbl, inode_len);
    c.shadow_bitmap_crc32c = c.bitmap_crc32c;
    c.shadow_inode_crc32c  = c.inode_crc32c;
    c.commit_crc32c        = s64_commit_crc(&c);

    uint8_t *commit_block = (uint8_t *)calloc(1, S64_BLOCK_SIZE);
    if (!commit_block) {
        free(bitmap); free(inode_tbl);
        errno = ENOMEM;
        return -1;
    }
    s64_commit_encode(commit_block, &c);
    const uint64_t block_a = s64_sb_commit_block_a(&fs->sb);
    const uint64_t block_b = s64_sb_commit_block_b(&fs->sb);
    const uint8_t active_hint = s64_sb_active_commit_slot_hint(&fs->sb);
    uint64_t commit_dst = block_a;
    uint8_t new_hint = S64_COMMIT_SLOT_A;
    if (block_b != 0) {
        if (active_hint == S64_COMMIT_SLOT_B) {
            commit_dst = block_a;
            new_hint = S64_COMMIT_SLOT_A;
        } else {
            commit_dst = block_b;
            new_hint = S64_COMMIT_SLOT_B;
        }
    }
    if (s64_fs_write_block(fs, commit_dst, commit_block) != 0) {
        free(commit_block);
        free(bitmap); free(inode_tbl);
        return -1;
    }
    free(commit_block);
    s64_sb_set_active_commit_slot_hint(&fs->sb, new_hint);

    /*
     * Persist superblock after commit publication so on-disk super generation
     * and active-slot hint remain coherent with the authoritative commit record.
     */
    {
        uint8_t sb_disk[S64_DISK_SUPER_SIZE];
        fs->sb.sb_crc32c = s64_super_crc(&fs->sb);
        s64_super_encode(sb_disk, &fs->sb);
        if (s64_pwrite_all(fs->fd, sb_disk, S64_DISK_SUPER_SIZE, 0) != 0) {
            free(bitmap); free(inode_tbl);
            return -1;
        }
    }

    if (fsync(fs->fd) != 0) {
        free(bitmap); free(inode_tbl);
        return -1;
    }

    /* Promote shadows to primaries so slim64fs-check can verify the image
     * without needing to understand the shadow protocol. If killed here,
     * the commit record (already on disk) authorises the shadows, and
     * recovery at next mount promotes them again from the valid shadow copy. */
    if (s64_write_bitmap_blocks_fd(fs->fd, &fs->sb, bitmap) != 0 ||
        s64_write_inode_blocks(fs->fd, fs->sb.inode_table_start,
                               fs->sb.inode_table_blocks, inode_tbl) != 0 ||
        fsync(fs->fd) != 0) {
        free(bitmap); free(inode_tbl);
        return -1;
    }

    free(bitmap); free(inode_tbl);
    return 0;
}

int s64_fs_count_free_blocks(const s64_fs *fs, uint64_t *free_out) {
    if (!fs || fs->fd < 0 || !free_out) {
        errno = EINVAL;
        return -1;
    }
    /* The bitmap cache is mutable working state, like inode_blk_cache.
     * It is flushed on every mutation, so counting from it is exact and
     * avoids re-reading the whole bitmap from disk on every statfs. */
    s64_fs *mfs = (s64_fs *)fs;
    if (s64_bitmap_cache_ensure(mfs) != 0) return -1;

    if (mfs->free_blocks_cache_valid) {
        *free_out = mfs->free_blocks_cache;
        return 0;
    }

    /* Cache miss (first call, or the bitmap was just reloaded from disk):
     * popcount once, then every s64_bm_cache_set/clear keeps it current
     * incrementally instead of rescanning the whole bitmap per statfs. */
    const uint8_t *bitmap = mfs->bitmap_cache;
    uint64_t start = fs->sb.alloc_start;
    uint64_t end = fs->sb.total_blocks;
    uint64_t used = 0;
    uint64_t b = start;
    while (b < end && (b % 8u) != 0u) {
        used += (uint64_t)(s64_bm_test(bitmap, b) != 0);
        b++;
    }
    while (b + 8u <= end) {
        used += (uint64_t)__builtin_popcount((unsigned)bitmap[b / 8u]);
        b += 8u;
    }
    while (b < end) {
        used += (uint64_t)(s64_bm_test(bitmap, b) != 0);
        b++;
    }
    mfs->free_blocks_cache = (end - start) - used;
    mfs->free_blocks_cache_valid = 1;
    *free_out = mfs->free_blocks_cache;
    return 0;
}

int s64_fs_count_used_inodes(s64_fs *fs, uint64_t *used_out) {
    if (!fs || fs->fd < 0 || !used_out) {
        errno = EINVAL;
        return -1;
    }
    if (fs->used_inodes_cache_valid) {
        *used_out = fs->used_inodes_cache;
        return 0;
    }
    uint64_t used = 0;
    for (uint64_t ino = 1; ino <= fs->sb.inode_count; ++ino) {
        s64_disk_inode din;
        if (s64_fs_read_inode(fs, ino, &din) != 0) return -1;
        if (din.mode != 0) used++;
    }
    fs->used_inodes_cache = used;
    fs->used_inodes_cache_valid = 1;
    *used_out = used;
    return 0;
}

int s64_fs_validate(s64_fs *fs) {
    if (!fs || fs->fd < 0) {
        errno = EINVAL;
        return -1;
    }
    if (s64_validate_super_geometry(fs->fd, &fs->sb) != 0) {
        return -1;
    }
    uint64_t reserved_end = fs->sb.shadow_inode_start + fs->sb.inode_table_blocks;
    if (fs->sb.root_ino == 0 || fs->sb.root_ino > fs->sb.inode_count ||
        fs->sb.alloc_start < reserved_end ||
        fs->sb.alloc_start + fs->sb.alloc_len > fs->sb.total_blocks) {
        errno = EIO;
        return -1;
    }

    size_t bitmap_len = 0;
    if (s64_bitmap_bytes(&fs->sb, &bitmap_len) != 0) return -1;
    uint8_t *bitmap = calloc(1, bitmap_len);
    if (!bitmap) { errno = ENOMEM; return -1; }
    if (s64_read_bitmap(fs, bitmap, bitmap_len) != 0) { free(bitmap); return -1; }
    for (uint64_t b = 0; b < fs->sb.total_blocks && b < reserved_end; ++b) {
        if (!s64_bm_test(bitmap, b)) {
            errno = EIO;
            free(bitmap);
            return -1;
        }
    }
    free(bitmap);

    s64_disk_inode root;
    if (s64_fs_read_inode(fs, fs->sb.root_ino, &root) != 0) return -1;
    if (!S_ISDIR(root.mode) || root.first_block >= fs->sb.total_blocks) {
        errno = EIO;
        return -1;
    }
    return 0;
}

int s64_fs_read_block(const s64_fs *fs, uint64_t blockno, void *buf) {
    if (!fs || fs->fd < 0 || !buf) {
        errno = EINVAL;
        return -1;
    }
    if (blockno >= fs->sb.total_blocks) {
        errno = EINVAL;
        return -1;
    }
    off_t off;
    if (s64_block_offset(blockno, &off) != 0) return -1;
    return s64_pread_all(fs->fd, buf, S64_BLOCK_SIZE, off);
}

int s64_fs_write_block(const s64_fs *fs, uint64_t blockno, const void *buf) {
    if (!fs || fs->fd < 0 || !buf) {
        errno = EINVAL;
        return -1;
    }
    if (fs->readonly) {
        errno = EACCES;
        return -1;
    }
    if (blockno >= fs->sb.total_blocks) {
        errno = EINVAL;
        return -1;
    }
    off_t off;
    if (s64_block_offset(blockno, &off) != 0) return -1;
    return s64_pwrite_all(fs->fd, buf, S64_BLOCK_SIZE, off);
}

/* Free-space bitmap allocator: simple first-fit. */

int s64_fs_alloc_block(s64_fs *fs, uint64_t *blockno_out) {
    if (!fs || fs->fd < 0 || !blockno_out) {
        errno = EINVAL;
        return -1;
    }
    if (fs->readonly) {
        errno = EACCES;
        return -1;
    }

    if (s64_bitmap_cache_ensure(fs) != 0) {
        return -1;
    }
    uint8_t *bitmap = fs->bitmap_cache;

    uint64_t max_blocks = fs->sb.total_blocks;
    uint64_t reserved_end = fs->sb.shadow_inode_start + fs->sb.inode_table_blocks;
    uint64_t alloc_start = fs->sb.alloc_start;
    if (alloc_start < reserved_end) alloc_start = reserved_end;
    uint64_t alloc_end = max_blocks;
    if (fs->sb.alloc_len > 0 && alloc_start <= max_blocks) {
        uint64_t span_end = alloc_start + fs->sb.alloc_len;
        if (span_end < alloc_start || span_end > max_blocks) span_end = max_blocks;
        alloc_end = span_end;
    }
    if (alloc_start >= alloc_end || alloc_start >= max_blocks) {
        errno = ENOSPC;
        return -1;
    }

    /* Two-pass cursor scan: [cursor..end) then [alloc_start..cursor). */
    uint64_t scan_starts[2] = { fs->alloc_cursor, alloc_start };
    uint64_t scan_ends[2]   = { alloc_end,         fs->alloc_cursor };
    if (scan_starts[0] < alloc_start || scan_starts[0] >= alloc_end)
        scan_starts[0] = alloc_start;
    for (int pass = 0; pass < 2; ++pass) {
        uint64_t start = scan_starts[pass];
        uint64_t end   = scan_ends[pass];
        if (start >= end) continue;
        for (uint64_t b = start; b < end; ++b) {
            if (!s64_bm_test(bitmap, b)) {
                s64_bm_cache_set(fs, b);
                if (s64_bitmap_cache_flush(fs) != 0) return -1;
                fs->alloc_cursor = b + 1;
                if (fs->alloc_cursor >= alloc_end) fs->alloc_cursor = alloc_start;
                *blockno_out = b;
                return 0;
            }
        }
    }

    errno = ENOSPC;
    return -1;
}

int s64_fs_free_block(s64_fs *fs, uint64_t blockno) {
    if (!fs || fs->fd < 0) {
        errno = EINVAL;
        return -1;
    }
    if (fs->readonly) {
        errno = EACCES;
        return -1;
    }
    if (blockno >= fs->sb.total_blocks) {
        errno = EINVAL;
        return -1;
    }
    uint64_t reserved_end = fs->sb.shadow_inode_start + fs->sb.inode_table_blocks;
    if (blockno < reserved_end) {
        errno = EINVAL;
        return -1;
    }

    if (s64_bitmap_cache_ensure(fs) != 0) {
        return -1;
    }

    s64_bm_cache_clear(fs, blockno);
    if (s64_bitmap_cache_flush(fs) != 0) {
        return -1;
    }
    return 0;
}

/* Inode table helpers: single-block inode table (block 2). */


int s64_fs_alloc_run(s64_fs *fs, uint64_t count, uint64_t *first_block_out) {
    if (!fs || fs->fd < 0 || !first_block_out || count == 0) {
        errno = EINVAL;
        return -1;
    }
    if (fs->readonly) {
        errno = EACCES;
        return -1;
    }

    if (s64_bitmap_cache_ensure(fs) != 0) {
        return -1;
    }
    uint8_t *bitmap = fs->bitmap_cache;

    uint64_t max_blocks = fs->sb.total_blocks;
    if (count > max_blocks) {
        errno = ENOSPC;
        return -1;
    }

    /* Simple first-fit search within allocatable range. */
    uint64_t start = fs->sb.alloc_start;
    uint64_t end   = fs->sb.alloc_start + fs->sb.alloc_len;
    if (end > max_blocks) end = max_blocks;
    if (start >= end || count > end - start) {
        errno = ENOSPC;
        return -1;
    }

    for (uint64_t b = start; b <= end - count; ++b) {
        /* Check if [b, b+count) is all free. */
        int ok = 1;
        for (uint64_t j = 0; j < count; ++j) {
            if (s64_bm_test(bitmap, b + j)) {
                ok = 0;
                /* Skip past this used bit (accounting for outer-loop ++b). */
                b += (j + 1u);
                b--;
                break;
            }
        }
        if (!ok) continue;

        /* Mark the run used. */
        for (uint64_t j = 0; j < count; ++j) {
            s64_bm_cache_set(fs, b + j);
        }

        if (s64_bitmap_cache_flush(fs) != 0) {
            return -1;
        }
        *first_block_out = b;
        return 0;
    }

    errno = ENOSPC;
    return -1;
}

int s64_fs_find_run(s64_fs *fs, uint64_t count, uint64_t *first_out) {
    if (!fs || fs->fd < 0 || !first_out || count == 0) {
        errno = EINVAL;
        return -1;
    }
    if (s64_bitmap_cache_ensure(fs) != 0) return -1;
    uint8_t *bitmap = fs->bitmap_cache;

    uint64_t start = fs->sb.alloc_start;
    uint64_t end   = fs->sb.alloc_start + fs->sb.alloc_len;
    if (end > fs->sb.total_blocks) end = fs->sb.total_blocks;
    if (start >= end || count > end - start) {
        errno = ENOSPC;
        return -1;
    }

    for (uint64_t b = start; b <= end - count; ++b) {
        int ok = 1;
        for (uint64_t j = 0; j < count; ++j) {
            if (s64_bm_test(bitmap, b + j)) {
                ok = 0;
                b += (j + 1u);
                b--;
                break;
            }
        }
        if (!ok) continue;
        *first_out = b;
        return 0;
    }
    errno = ENOSPC;
    return -1;
}

int s64_fs_mark_run(s64_fs *fs, uint64_t first, uint64_t count) {
    if (!fs || fs->fd < 0 || count == 0) {
        errno = EINVAL;
        return -1;
    }
    if (fs->readonly) {
        errno = EACCES;
        return -1;
    }
    if (!s64_fs_alloc_range_valid(fs, first, count)) {
        errno = EINVAL;
        return -1;
    }
    if (s64_bitmap_cache_ensure(fs) != 0) {
        return -1;
    }
    for (uint64_t i = 0; i < count; ++i) {
        s64_bm_cache_set(fs, first + i);
    }
    return s64_bitmap_cache_flush(fs);
}

int s64_fs_write_data_block(const s64_fs *fs, uint64_t blockno,
                             const void *data, size_t data_len) {
    uint8_t blk[S64_BLOCK_SIZE];
    if (!fs || fs->fd < 0) {
        errno = EINVAL;
        return -1;
    }
    if (fs->readonly) {
        errno = EACCES;
        return -1;
    }
    memset(blk, 0, sizeof(blk));
    size_t copy = data_len < S64_BLOCK_DATA_SIZE ? data_len : S64_BLOCK_DATA_SIZE;
    if (copy > 0 && data) {
        memcpy(blk + S64_BLOCK_HDR_SIZE, data, copy);
    }
    /* CRC covers the whole block with the CRC field zeroed. */
    uint32_t crc = s64_crc32c(0, blk, S64_BLOCK_SIZE);
    s64_data_block_crc_set(blk, crc);
    return s64_fs_write_block(fs, blockno, blk);
}

int s64_fs_read_data_block(const s64_fs *fs, uint64_t blockno,
                            void *data_out, size_t data_cap) {
    uint8_t blk[S64_BLOCK_SIZE];
    if (!fs || fs->fd < 0 || !data_out) {
        errno = EINVAL;
        return -1;
    }
    if (s64_fs_read_block(fs, blockno, blk) != 0) {
        return -1;
    }
    uint32_t stored_crc = s64_data_block_crc_get(blk);
    s64_data_block_crc_set(blk, 0);
    uint32_t calc_crc = s64_crc32c(0, blk, S64_BLOCK_SIZE);
    if (stored_crc != calc_crc) {
        errno = EIO;
        return -1;
    }
    size_t copy = data_cap < S64_BLOCK_DATA_SIZE ? data_cap : S64_BLOCK_DATA_SIZE;
    memcpy(data_out, blk + S64_BLOCK_HDR_SIZE, copy);
    return 0;
}

int s64_fs_extend_file(s64_fs *fs, uint64_t ino, const void *append_buf, size_t append_len) {
    if (!fs || fs->fd < 0 || ino == 0 || (!append_buf && append_len > 0)) {
        errno = EINVAL;
        return -1;
    }
    if (fs->readonly) {
        errno = EACCES;
        return -1;
    }
    if (append_len == 0) {
        return 0;
    }

    s64_disk_inode din;
    if (s64_fs_read_inode(fs, ino, &din) != 0) {
        return -1;
    }

    uint64_t old_size = din.size;
    uint64_t append64 = (uint64_t)append_len;
    if ((size_t)append64 != append_len || old_size > UINT64_MAX - append64) {
        errno = EFBIG;
        return -1;
    }
    uint64_t new_size = old_size + append64;
    uint64_t old_blocks = s64_data_blocks_for_size(old_size);
    uint64_t new_blocks = s64_data_blocks_for_size(new_size);
    if (old_blocks > UINT32_MAX || new_blocks > UINT32_MAX) {
        errno = EFBIG;
        return -1;
    }
    uint64_t delta_blocks = (new_blocks > old_blocks) ? (new_blocks - old_blocks) : 0;

    s64_extent_rec ext[S64_EXT_TOTAL_MAX];
    uint16_t ext_count = 0;
    uint64_t old_overflow_block = 0;
    if (s64_extent_map_decode(fs, &din, ext, &ext_count, &old_overflow_block) != 0) {
        return -1;
    }

    {
        uint64_t txn_id = (uint64_t)fs->sb.generation + 1u;
        uint64_t parent_gen = (uint64_t)fs->sb.generation;
        if (s64_txn_write_state(fs, S64_TXN_STATE_PENDING, txn_id, parent_gen) != 0) {
            return -1;
        }
    }

    s64_extent_rec alloc_ext[S64_EXT_TOTAL_MAX];
    uint16_t alloc_count = 0;
    memset(alloc_ext, 0, sizeof(alloc_ext));

    if (delta_blocks > 0) {
        if (s64_bitmap_cache_ensure(fs) != 0) {
            return -1;
        }
        uint8_t *bitmap = fs->bitmap_cache;
        uint64_t alloc_end = fs->sb.alloc_start + fs->sb.alloc_len;
        if (alloc_end > fs->sb.total_blocks) alloc_end = fs->sb.total_blocks;
        uint64_t remain = delta_blocks;

        while (remain > 0) {
            uint64_t best_start = 0, best_len = 0;
            /* Start scan from alloc_cursor (not always from alloc_start) so
             * sequential allocation is O(1) amortized instead of O(n_total). */
            uint64_t scan_starts[2] = { fs->alloc_cursor, fs->sb.alloc_start };
            uint64_t scan_ends[2]   = { alloc_end,        fs->alloc_cursor   };
            for (int pass = 0; pass < 2 && best_len == 0; ++pass) {
                uint64_t start = scan_starts[pass];
                uint64_t end   = scan_ends[pass];
                if (start >= end) continue;
                uint64_t run_start = 0, run_len = 0;
                for (uint64_t b = start; b < end; ++b) {
                    if (!s64_bm_test(bitmap, b)) {
                        if (run_len == 0) run_start = b;
                        run_len++;
                    } else if (run_len > 0) {
                        if (run_len > best_len) {
                            best_len = run_len;
                            best_start = run_start;
                        }
                        run_len = 0;
                    }
                    if (best_len >= remain) break;
                }
                if (run_len > best_len) {
                    best_len = run_len;
                    best_start = run_start;
                }
            }
            if (best_len == 0) {
                for (uint16_t i = 0; i < alloc_count; ++i) {
                    for (uint64_t j = 0; j < alloc_ext[i].len; ++j) {
                        s64_bm_cache_clear(fs, alloc_ext[i].start + j);
                    }
                }
                errno = ENOSPC;
                return -1;
            }

            uint64_t take = best_len > remain ? remain : best_len;
            if (alloc_count > 0 &&
                alloc_ext[alloc_count - 1u].start + alloc_ext[alloc_count - 1u].len == best_start) {
                alloc_ext[alloc_count - 1u].len += take;
            } else {
                if (alloc_count >= S64_EXT_TOTAL_MAX) {
                    for (uint16_t i = 0; i < alloc_count; ++i) {
                        for (uint64_t j = 0; j < alloc_ext[i].len; ++j) {
                            s64_bm_cache_clear(fs, alloc_ext[i].start + j);
                        }
                    }
                    errno = ENOSPC;
                    return -1;
                }
                alloc_ext[alloc_count].start = best_start;
                alloc_ext[alloc_count].len = take;
                alloc_count++;
            }
            for (uint64_t i = 0; i < take; ++i) {
                s64_bm_cache_set(fs, best_start + i);
            }
            fs->alloc_cursor = best_start + take;
            if (fs->alloc_cursor >= alloc_end) fs->alloc_cursor = fs->sb.alloc_start;
            remain -= take;
        }

        if (s64_bitmap_cache_flush(fs) != 0) {
            return -1;
        }
    }

    s64_extent_rec final_ext[S64_EXT_TOTAL_MAX];
    uint16_t final_count = ext_count;
    memset(final_ext, 0, sizeof(final_ext));
    if (ext_count > 0) {
        memcpy(final_ext, ext, (size_t)ext_count * sizeof(s64_extent_rec));
    }

    for (uint16_t i = 0; i < alloc_count; ++i) {
        if (final_count > 0 &&
            final_ext[final_count - 1u].start + final_ext[final_count - 1u].len == alloc_ext[i].start) {
            final_ext[final_count - 1u].len += alloc_ext[i].len;
        } else {
            if (final_count >= S64_EXT_TOTAL_MAX) {
                (void)s64_bitmap_clear_ranges(fs, alloc_ext, alloc_count);
                errno = ENOSPC;
                return -1;
            }
            final_ext[final_count++] = alloc_ext[i];
        }
    }

    uint64_t overflow_block = old_overflow_block;
    uint16_t inline_count = final_count > S64_EXT_INLINE_MAX ? S64_EXT_INLINE_MAX : final_count;
    uint16_t overflow_count = final_count > S64_EXT_INLINE_MAX
        ? (uint16_t)(final_count - S64_EXT_INLINE_MAX) : 0;
    if (overflow_count > 0 && overflow_block == 0) {
        if (s64_fs_alloc_block(fs, &overflow_block) != 0) {
            (void)s64_bitmap_clear_ranges(fs, alloc_ext, alloc_count);
            return -1;
        }
    }

    const uint8_t *p = (const uint8_t *)append_buf;
    size_t rem = append_len;
    uint8_t tail_block[S64_BLOCK_DATA_SIZE];

    if (old_size > 0 && (old_size % S64_BLOCK_DATA_SIZE) != 0) {
        uint64_t logical_tail = old_blocks - 1u;
        uint64_t phys_tail = 0;
        uint64_t cur = 0;
        int found = 0;
        for (uint16_t e = 0; e < ext_count && !found; ++e) {
            if (logical_tail < cur + ext[e].len) {
                phys_tail = ext[e].start + (logical_tail - cur);
                found = 1;
            }
            cur += ext[e].len;
        }
        if (!found) {
            if (alloc_count > 0) {
                (void)s64_bitmap_clear_ranges(fs, alloc_ext, alloc_count);
            }
            if (overflow_block != 0 && old_overflow_block == 0) {
                (void)s64_fs_free_block(fs, overflow_block);
            }
            errno = EIO;
            return -1;
        }
        if (s64_fs_read_data_block(fs, phys_tail, tail_block, S64_BLOCK_DATA_SIZE) != 0) {
            if (alloc_count > 0) {
                (void)s64_bitmap_clear_ranges(fs, alloc_ext, alloc_count);
            }
            if (overflow_block != 0 && old_overflow_block == 0) {
                (void)s64_fs_free_block(fs, overflow_block);
            }
            return -1;
        }
        size_t tail_off = (size_t)(old_size % S64_BLOCK_DATA_SIZE);
        size_t chunk = S64_BLOCK_DATA_SIZE - tail_off;
        if (chunk > rem) chunk = rem;
        memcpy(tail_block + tail_off, p, chunk);
        if (s64_fs_write_data_block(fs, phys_tail, tail_block, tail_off + chunk) != 0) {
            if (alloc_count > 0) {
                (void)s64_bitmap_clear_ranges(fs, alloc_ext, alloc_count);
            }
            if (overflow_block != 0 && old_overflow_block == 0) {
                (void)s64_fs_free_block(fs, overflow_block);
            }
            return -1;
        }
        p += chunk;
        rem -= chunk;
    }

    for (uint16_t e = 0; e < alloc_count && rem > 0; ++e) {
        uint64_t ext_bytes = alloc_ext[e].len * (uint64_t)S64_BLOCK_DATA_SIZE;
        size_t chunk = (uint64_t)rem < ext_bytes ? rem : (size_t)ext_bytes;
        if (s64_fs_write_data_run(fs, alloc_ext[e].start,
                                  s64_data_blocks_for_size((uint64_t)chunk),
                                  p, chunk) != 0) {
            if (alloc_count > 0) {
                (void)s64_bitmap_clear_ranges(fs, alloc_ext, alloc_count);
            }
            if (overflow_block != 0 && old_overflow_block == 0) {
                (void)s64_fs_free_block(fs, overflow_block);
            }
            return -1;
        }
        p += chunk;
        rem -= chunk;
    }
    if (rem != 0) {
        if (alloc_count > 0) {
            (void)s64_bitmap_clear_ranges(fs, alloc_ext, alloc_count);
        }
        if (overflow_block != 0 && old_overflow_block == 0) {
            (void)s64_fs_free_block(fs, overflow_block);
        }
        errno = EIO;
        return -1;
    }

    if (overflow_count > 0 &&
        s64_extent_map_write_overflow(fs, overflow_block, &final_ext[S64_EXT_INLINE_MAX], overflow_count) != 0) {
        if (alloc_count > 0) {
            (void)s64_bitmap_clear_ranges(fs, alloc_ext, alloc_count);
        }
        if (overflow_block != 0 && old_overflow_block == 0) {
            (void)s64_fs_free_block(fs, overflow_block);
        }
        return -1;
    }

    din.first_block = (final_count > 0) ? final_ext[0].start : 0;
    din.size = new_size;
    /* Stamp mtime here: the inode is being written anyway, so the FUSE layer
     * does not need a separate resolve/read/write round-trip per write op. */
    {
        uint64_t now = (uint64_t)time(NULL);
        din.mtime_sec = now;
        din.ctime_sec = now;
    }
    s64_extent_map_encode(&din, final_count ? final_ext : NULL, inline_count, overflow_count ? overflow_block : 0);
    if (s64_fs_write_inode(fs, ino, &din) != 0) {
        if (alloc_count > 0) {
            (void)s64_bitmap_clear_ranges(fs, alloc_ext, alloc_count);
        }
        if (overflow_block != 0 && old_overflow_block == 0) {
            (void)s64_fs_free_block(fs, overflow_block);
        }
        return -1;
    }

    {
        uint64_t txn_id = (uint64_t)fs->sb.generation + 1u;
        uint64_t parent_gen = (uint64_t)fs->sb.generation;
        if (s64_txn_write_state(fs, S64_TXN_STATE_COMMITTED, txn_id, parent_gen) != 0) {
            return -1;
        }
    }

    return 0;
}

/* Simple whole-file rewrite semantics:
 * - allocate+mark new run first
 * - write new data
 * - switch inode to new run
 * - only then free old run
 */
int s64_fs_write_file_simple(s64_fs *fs, uint64_t ino, const void *buf, size_t len) {
    if (!fs || fs->fd < 0 || ino == 0 || (!buf && len > 0)) {
        errno = EINVAL;
        return -1;
    }
    if (fs->readonly) {
        errno = EACCES;
        return -1;
    }

    s64_disk_inode din;
    if (s64_fs_read_inode(fs, ino, &din) != 0) {
        return -1;
    }

    s64_disk_inode old_din = din;

    if (len == 0) {
        din.first_block = 0;
        din.size = 0;
        {
            uint64_t now = (uint64_t)time(NULL);
            din.mtime_sec = now;
            din.ctime_sec = now;
        }
        s64_extent_map_encode(&din, NULL, 0, 0);
        if (s64_fs_write_inode(fs, ino, &din) != 0) {
            return -1;
        }
        if (s64_fs_inode_free_blocks(fs, &old_din) != 0) {
#ifdef S64_DEBUG
            fprintf(stderr, "[s64] leak: failed to free old blocks for inode %llu after commit\n",
                    (unsigned long long)ino);
#endif
            return 0;
        }
        return 0;
    }

    uint64_t len64 = (uint64_t)len;
    if ((size_t)len64 != len) {
        errno = EFBIG;
        return -1;
    }
    uint64_t new_blocks = s64_data_blocks_for_size(len64);
    if (new_blocks > UINT32_MAX) {
        errno = EFBIG;
        return -1;
    }
    if (s64_bitmap_cache_ensure(fs) != 0) {
        return -1;
    }
    uint8_t *bitmap = fs->bitmap_cache;

    s64_extent_rec new_ext[S64_EXT_TOTAL_MAX];
    memset(new_ext, 0, sizeof(new_ext));
    uint16_t new_ext_count = 0;
    uint64_t remain = new_blocks;
    uint64_t start = fs->sb.alloc_start;
    uint64_t end = fs->sb.alloc_start + fs->sb.alloc_len;
    if (end > fs->sb.total_blocks) end = fs->sb.total_blocks;

    while (remain > 0) {
        uint64_t best_start = 0, best_len = 0;
        uint64_t run_start = 0, run_len = 0;
        for (uint64_t b = start; b < end; ++b) {
            if (!s64_bm_test(bitmap, b)) {
                if (run_len == 0) run_start = b;
                run_len++;
            } else if (run_len > 0) {
                if (run_len > best_len) {
                    best_len = run_len;
                    best_start = run_start;
                }
                run_len = 0;
            }
            if (best_len >= remain) break;
        }
        if (run_len > best_len) {
            best_len = run_len;
            best_start = run_start;
        }
        if (best_len == 0) {
            for (uint16_t ce = 0; ce < new_ext_count; ++ce) {
                for (uint64_t cb = 0; cb < new_ext[ce].len; ++cb) {
                    s64_bm_cache_clear(fs, new_ext[ce].start + cb);
                }
            }
            errno = ENOSPC;
            return -1;
        }
        uint64_t take = best_len > remain ? remain : best_len;
        if (new_ext_count > 0 &&
            new_ext[new_ext_count - 1u].start + new_ext[new_ext_count - 1u].len == best_start) {
            /* Coalesce successive adjacent picks to preserve logical order and
             * reduce inline extent slot pressure. */
            new_ext[new_ext_count - 1u].len += take;
        } else {
            if (new_ext_count >= S64_EXT_TOTAL_MAX) {
                for (uint16_t ce = 0; ce < new_ext_count; ++ce) {
                    for (uint64_t cb = 0; cb < new_ext[ce].len; ++cb) {
                        s64_bm_cache_clear(fs, new_ext[ce].start + cb);
                    }
                }
                errno = ENOSPC;
#ifdef S64_DEBUG
                fprintf(stderr,
                        "[s64] extent slot exhaustion: ino=%llu needs %llu more blocks but all %d total extent slots used\n",
                        (unsigned long long)ino,
                        (unsigned long long)remain,
                        S64_EXT_TOTAL_MAX);
#endif
                return -1;
            }
            new_ext[new_ext_count].start = best_start;
            new_ext[new_ext_count].len = take;
            new_ext_count++;
        }
        for (uint64_t i = 0; i < take; ++i) {
            s64_bm_cache_set(fs, best_start + i);
        }
        remain -= take;
    }

    if (s64_bitmap_cache_flush(fs) != 0) {
        return -1;
    }

    uint64_t overflow_block = 0;
    uint16_t inline_count = new_ext_count > S64_EXT_INLINE_MAX ? S64_EXT_INLINE_MAX : new_ext_count;
    uint16_t overflow_count = (new_ext_count > S64_EXT_INLINE_MAX)
        ? (uint16_t)(new_ext_count - S64_EXT_INLINE_MAX) : 0;
    if (overflow_count > 0) {
        if (s64_fs_alloc_block(fs, &overflow_block) != 0) {
            (void)s64_bitmap_clear_ranges(fs, new_ext, new_ext_count);
            return -1;
        }
        if (s64_extent_map_write_overflow(fs, overflow_block, &new_ext[S64_EXT_INLINE_MAX], overflow_count) != 0) {
            s64_extent_rec cleanup[S64_EXT_TOTAL_MAX + 1u];
            memcpy(cleanup, new_ext, (size_t)new_ext_count * sizeof(s64_extent_rec));
            cleanup[new_ext_count].start = overflow_block;
            cleanup[new_ext_count].len = 1;
            (void)s64_bitmap_clear_ranges(fs, cleanup, (uint16_t)(new_ext_count + 1u));
            return -1;
        }
    }

    /* Step 2: write data blocks with CRC headers (batched per extent;
     * trailing blocks past the payload are zero-filled, as before). */
    const uint8_t *p = (const uint8_t *)buf;
    size_t rem = len;
    for (uint16_t e = 0; e < new_ext_count; ++e) {
        uint64_t ext_bytes = new_ext[e].len * (uint64_t)S64_BLOCK_DATA_SIZE;
        size_t chunk = (uint64_t)rem < ext_bytes ? rem : (size_t)ext_bytes;
        if (s64_fs_write_data_run(fs, new_ext[e].start, new_ext[e].len, p, chunk) != 0) {
            s64_extent_rec cleanup[S64_EXT_TOTAL_MAX + 1u];
            memcpy(cleanup, new_ext, (size_t)new_ext_count * sizeof(s64_extent_rec));
            uint16_t cleanup_count = new_ext_count;
            if (overflow_block != 0) {
                cleanup[cleanup_count].start = overflow_block;
                cleanup[cleanup_count].len = 1;
                cleanup_count++;
            }
            (void)s64_bitmap_clear_ranges(fs, cleanup, cleanup_count);
            return -1;
        }
        p   += chunk;
        rem -= chunk;
    }

    /* Step 3: update inode to point to new map. */
    din.first_block = new_ext[0].start;
    din.size        = (uint64_t)len;
    {
        uint64_t now = (uint64_t)time(NULL);
        din.mtime_sec = now;
        din.ctime_sec = now;
    }
    s64_extent_map_encode(&din, new_ext, inline_count, overflow_block);
    if (s64_fs_write_inode(fs, ino, &din) != 0) {
        s64_extent_rec cleanup[S64_EXT_TOTAL_MAX + 1u];
        memcpy(cleanup, new_ext, (size_t)new_ext_count * sizeof(s64_extent_rec));
        uint16_t cleanup_count = new_ext_count;
        if (overflow_block != 0) {
            cleanup[cleanup_count].start = overflow_block;
            cleanup[cleanup_count].len = 1;
            cleanup_count++;
        }
        (void)s64_bitmap_clear_ranges(fs, cleanup, cleanup_count);
        return -1;
    }

    /* Step 4: free old data mapping after inode commit. */
    if (s64_fs_inode_free_blocks(fs, &old_din) != 0) {
#ifdef S64_DEBUG
        fprintf(stderr, "[s64] leak: failed to free old blocks for inode %llu after commit\n",
                (unsigned long long)ino);
#endif
        return 0;
    }

    return 0;
}

/*
 * Write buf[0..len) into the existing allocated blocks of inode ino at file
 * offset off.  The caller MUST guarantee that off+len <= file size (no growth).
 * Only the blocks that overlap [off, off+len) are touched; no blocks are
 * allocated or freed and the inode size is not changed.
 */
int s64_fs_write_file_inplace(s64_fs *fs, uint64_t ino,
                               const void *buf, size_t len, size_t off) {
    if (!fs || fs->fd < 0 || ino == 0 || !buf || len == 0) {
        errno = EINVAL;
        return -1;
    }
    if (fs->readonly) {
        errno = EACCES;
        return -1;
    }

    s64_disk_inode din;
    if (s64_fs_read_inode(fs, ino, &din) != 0) return -1;

    /* Caller guarantee: write range must fit inside the existing file. */
    if (off > din.size || len > din.size - off) {
        errno = EINVAL;
        return -1;
    }

    s64_extent_rec rec[S64_EXT_TOTAL_MAX];
    uint16_t count = 0;
    uint64_t overflow_block = 0;
    if (s64_extent_map_decode(fs, &din, rec, &count, &overflow_block) != 0) return -1;

    uint8_t *blk_buf = (uint8_t *)malloc(S64_BLOCK_DATA_SIZE);
    if (!blk_buf) { errno = ENOMEM; return -1; }

    const uint8_t *src = (const uint8_t *)buf;
    /* First and last logical block indices that overlap [off, off+len). */
    size_t first_blk = off / (size_t)S64_BLOCK_DATA_SIZE;
    size_t last_blk  = (off + len - 1u) / (size_t)S64_BLOCK_DATA_SIZE;
    size_t logical_blk = 0;
    int rc = 0;
    int done = 0;

    for (uint16_t e = 0; e < count && rc == 0 && !done; e++) {
        /* Skip extents that end before first_blk entirely. */
        if (logical_blk + (size_t)rec[e].len <= first_blk) {
            logical_blk += (size_t)rec[e].len;
            continue;
        }
        /* Start j at the first block within this extent that we need. */
        uint64_t j_start = (logical_blk < first_blk)
                           ? (uint64_t)(first_blk - logical_blk) : 0u;
        for (uint64_t j = j_start; j < rec[e].len && rc == 0; j++) {
            size_t lb   = logical_blk + (size_t)j;
            if (lb > last_blk) { done = 1; break; }

            size_t boff = lb * (size_t)S64_BLOCK_DATA_SIZE;
            size_t bend = boff + (size_t)S64_BLOCK_DATA_SIZE;
            uint64_t phys   = rec[e].start + j;
            size_t wstart   = boff < off ? off : boff;
            size_t wend     = bend < off + len ? bend : off + len;
            size_t blk_off  = wstart - boff;
            size_t wlen     = wend - wstart;

            if (blk_off == 0 && wlen == (size_t)S64_BLOCK_DATA_SIZE) {
                /* Full block overwrite — no read needed. */
                rc = s64_fs_write_data_block(fs, phys,
                                              src + (wstart - off),
                                              (size_t)S64_BLOCK_DATA_SIZE);
            } else {
                /* Partial block — read, overlay, write. */
                if (s64_fs_read_data_block(fs, phys, blk_buf,
                                            (size_t)S64_BLOCK_DATA_SIZE) != 0) {
                    rc = -1;
                } else {
                    memcpy(blk_buf + blk_off, src + (wstart - off), wlen);
                    rc = s64_fs_write_data_block(fs, phys, blk_buf,
                                                  (size_t)S64_BLOCK_DATA_SIZE);
                }
            }
        }
        logical_blk += (size_t)rec[e].len;
    }
    free(blk_buf);
    if (rc == 0) {
        /* Stamp mtime with the inode block already cached — replaces the FUSE
         * layer's separate resolve/read/write mtime round-trip per write op. */
        uint64_t now = (uint64_t)time(NULL);
        din.mtime_sec = now;
        din.ctime_sec = now;
        rc = s64_fs_write_inode(fs, ino, &din);
    }
    return rc;
}

int s64_fs_read_inode(const s64_fs *fs, uint64_t ino, s64_disk_inode *out) {
    if (!fs || fs->fd < 0 || !out || ino == 0) {
        errno = EINVAL;
        return -1;
    }
    uint64_t index = ino - 1;
    if (index >= fs->sb.inode_count) {
        errno = EINVAL;
        return -1;
    }

    uint64_t blk_idx   = index / S64_INODES_PER_BLOCK;
    uint64_t in_blk    = index % S64_INODES_PER_BLOCK;

    s64_fs *mfs = (s64_fs *)fs;
    uint64_t blkno = fs->sb.inode_table_start + blk_idx;
    if (!mfs->inode_blk_cache_valid || mfs->inode_blk_cache_no != blkno) {
        if (s64_fs_read_block(fs, blkno, mfs->inode_blk_cache) != 0) {
            return -1;
        }
        mfs->inode_blk_cache_no = blkno;
        mfs->inode_blk_cache_valid = 1;
        mfs->inode_blk_cache_dirty = 0;
    }

    size_t off = (size_t)in_blk * S64_INODE_SIZE;
    return s64_inode_decode(out, mfs->inode_blk_cache + off);
}

int s64_fs_write_inode(const s64_fs *fs, uint64_t ino, const s64_disk_inode *in) {
    if (!fs || fs->fd < 0 || !in || ino == 0) {
        errno = EINVAL;
        return -1;
    }
    if (fs->readonly) {
        errno = EACCES;
        return -1;
    }
    uint64_t index = ino - 1;
    if (index >= fs->sb.inode_count) {
        errno = EINVAL;
        return -1;
    }

    uint64_t blk_idx   = index / S64_INODES_PER_BLOCK;
    uint64_t in_blk    = index % S64_INODES_PER_BLOCK;
    uint64_t blkno     = fs->sb.inode_table_start + blk_idx;
    s64_fs *mfs = (s64_fs *)fs;

    if (!mfs->inode_blk_cache_valid || mfs->inode_blk_cache_no != blkno) {
        if (s64_fs_read_block(fs, blkno, mfs->inode_blk_cache) != 0) {
            return -1;
        }
        mfs->inode_blk_cache_no = blkno;
        mfs->inode_blk_cache_valid = 1;
        mfs->inode_blk_cache_dirty = 0;
    }

    size_t off = (size_t)in_blk * S64_INODE_SIZE;
    s64_disk_inode old;
    if (s64_inode_decode(&old, mfs->inode_blk_cache + off) != 0) {
        return -1;
    }
    s64_inode_encode(mfs->inode_blk_cache + off, in);
    mfs->inode_blk_cache_dirty = 1;

    if (s64_fs_write_block(fs, blkno, mfs->inode_blk_cache) != 0) {
        return -1;
    }
    mfs->inode_blk_cache_dirty = 0;

    if (mfs->used_inodes_cache_valid) {
        int old_used = old.mode != 0;
        int new_used = in->mode != 0;
        if (!old_used && new_used) mfs->used_inodes_cache++;
        else if (old_used && !new_used && mfs->used_inodes_cache > 0) mfs->used_inodes_cache--;
    }

    return 0;
}

/* Like s64_fs_write_inode but uses RWF_DSYNC so the inode block is durable before
 * the caller appends a dirlog record.  Prevents DIRENT_TO_FREE_INODE on crash. */
int s64_fs_write_inode_dsync(const s64_fs *fs, uint64_t ino, const s64_disk_inode *in) {
    if (!fs || fs->fd < 0 || !in || ino == 0) {
        errno = EINVAL;
        return -1;
    }
    if (fs->readonly) {
        errno = EACCES;
        return -1;
    }
    uint64_t index = ino - 1;
    if (index >= fs->sb.inode_count) {
        errno = EINVAL;
        return -1;
    }

    uint64_t blk_idx = index / S64_INODES_PER_BLOCK;
    uint64_t in_blk  = index % S64_INODES_PER_BLOCK;
    uint64_t blkno   = fs->sb.inode_table_start + blk_idx;
    s64_fs *mfs = (s64_fs *)fs;

    if (!mfs->inode_blk_cache_valid || mfs->inode_blk_cache_no != blkno) {
        if (s64_fs_read_block(fs, blkno, mfs->inode_blk_cache) != 0) {
            return -1;
        }
        mfs->inode_blk_cache_no = blkno;
        mfs->inode_blk_cache_valid = 1;
        mfs->inode_blk_cache_dirty = 0;
    }

    size_t off = (size_t)in_blk * S64_INODE_SIZE;
    s64_disk_inode old;
    if (s64_inode_decode(&old, mfs->inode_blk_cache + off) != 0) {
        return -1;
    }
    s64_inode_encode(mfs->inode_blk_cache + off, in);
    mfs->inode_blk_cache_dirty = 1;

    if (s64_write_raw_block_fd_dsync(fs->fd, blkno, mfs->inode_blk_cache) != 0) {
        return -1;
    }
    mfs->inode_blk_cache_dirty = 0;

    if (mfs->used_inodes_cache_valid) {
        int old_used = old.mode != 0;
        int new_used = in->mode != 0;
        if (!old_used && new_used) mfs->used_inodes_cache++;
        else if (old_used && !new_used && mfs->used_inodes_cache > 0) mfs->used_inodes_cache--;
    }

    return 0;
}

int s64_fs_reconcile_bitmap(s64_fs *fs) {
    if (!fs || fs->fd < 0 || fs->readonly) { errno = EINVAL; return -1; }

    uint64_t inode_count = fs->sb.inode_count;
    uint64_t total_blocks = fs->sb.total_blocks;
    uint64_t alloc_start  = fs->sb.alloc_start;
    uint64_t alloc_end    = alloc_start + fs->sb.alloc_len;
    if (alloc_end > total_blocks) alloc_end = total_blocks;

    uint64_t claimed_u64 = total_blocks / 8u +
                           (uint64_t)((total_blocks % 8u) != 0u);
    if (claimed_u64 > SIZE_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    size_t claimed_bytes = (size_t)claimed_u64;
    uint8_t *claimed = (uint8_t *)calloc(1, claimed_bytes);
    if (!claimed) { errno = ENOMEM; return -1; }

    s64_disk_inode rdin;
    s64_extent_rec rec[S64_EXT_TOTAL_MAX];

    for (uint64_t ino = 1; ino <= inode_count; ++ino) {
        if (s64_fs_read_inode(fs, ino, &rdin) != 0) {
            free(claimed);
            return -1;
        }
        if (rdin.mode == 0) continue;

        uint16_t cnt = 0;
        uint64_t ovfb = 0;
        if (S_ISDIR(rdin.mode)) {
            if (rdin.first_block != 0) {
                uint64_t blocks = s64_data_blocks_for_size(rdin.size);
                if (blocks == 0) blocks = 1;
                if (!s64_fs_alloc_range_valid(fs, rdin.first_block, blocks)) {
                    free(claimed);
                    errno = EIO;
                    return -1;
                }
                rec[0].start = rdin.first_block;
                rec[0].len = blocks;
                cnt = 1;
            }
        } else if (s64_extent_map_decode(fs, &rdin, rec, &cnt, &ovfb) != 0) {
            int err = errno;
            free(claimed);
            errno = err ? err : EIO;
            return -1;
        }
        {
            if (ovfb != 0 && ovfb < total_blocks)
                claimed[ovfb / 8u] |= (uint8_t)(1u << (ovfb % 8u));
            for (uint16_t i = 0; i < cnt; ++i)
                for (uint64_t j = 0; j < rec[i].len; ++j)
                    claimed[(rec[i].start + j) / 8u] |=
                        (uint8_t)(1u << ((rec[i].start + j) % 8u));
        }

        /* Directories keep a dirlog chain in reserved[0..7]; mark those blocks. */
        if (S_ISDIR(rdin.mode)) {
            uint8_t blkbuf[S64_BLOCK_DATA_SIZE];
            uint64_t dlblk = s64_le64_get(rdin.reserved + 0);
            uint64_t steps = 0;
            while (dlblk != 0 && dlblk < total_blocks && ++steps <= inode_count) {
                /* Claim before reading so a CRC-bad block is still protected. */
                claimed[dlblk / 8u] |= (uint8_t)(1u << (dlblk % 8u));
                if (s64_fs_read_data_block(fs, dlblk, blkbuf, S64_BLOCK_DATA_SIZE) != 0) break;
                dlblk = s64_le64_get(blkbuf + 0); /* next-block pointer at data offset 0 */
            }
        }
    }

    if (s64_bitmap_cache_ensure(fs) != 0) { free(claimed); return -1; }

    uint64_t freed = 0;
    for (uint64_t b = alloc_start; b < alloc_end; ++b) {
        if (s64_bm_test(fs->bitmap_cache, b) &&
            !(claimed[b / 8u] & (uint8_t)(1u << (b % 8u)))) {
            s64_bm_cache_clear(fs, b);
            ++freed;
        }
    }
    free(claimed);

    if (freed > 0) {
        fprintf(stderr, "[s64] reconcile_bitmap: cleared %llu leaked block(s)\n",
                (unsigned long long)freed);
        return s64_bitmap_cache_flush(fs);
    }
    return 0;
}
