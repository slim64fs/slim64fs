// SPDX-License-Identifier: MIT
#include <errno.h>
#include <string.h>
#include <stdlib.h>

#include "s64_extent_map.h"
#include "s64_disk.h"

_Static_assert(16u + 16u * S64_EXT_INLINE_MAX == sizeof(((s64_disk_inode *)0)->reserved),
               "extent map must end before inode nanoseconds");

static int s64_extent_range_valid(const s64_fs *fs, uint64_t start, uint64_t len) {
    if (!fs || fs->sb.alloc_start > fs->sb.total_blocks ||
        fs->sb.alloc_len > fs->sb.total_blocks - fs->sb.alloc_start) {
        return 0;
    }
    uint64_t alloc_end = fs->sb.alloc_start + fs->sb.alloc_len;
    return len > 0 && start >= fs->sb.alloc_start &&
           start < alloc_end && len <= alloc_end - start;
}

static int s64_extent_map_read_overflow(const s64_fs *fs, uint64_t overflow_block,
                                        s64_extent_rec *rec, uint16_t *count_out) {
    uint8_t blk[S64_BLOCK_DATA_SIZE];
    if (!fs || fs->fd < 0 || !rec || !count_out || overflow_block == 0) {
        errno = EINVAL;
        return -1;
    }
    if (!s64_extent_range_valid(fs, overflow_block, 1u)) {
        errno = EIO;
        return -1;
    }
    if (s64_fs_read_data_block(fs, overflow_block, blk, S64_BLOCK_DATA_SIZE) != 0) {
        return -1;
    }
    uint32_t magic = s64_le32_get(blk + 0);
    uint16_t version = s64_le16_get(blk + 4);
    uint16_t count = s64_le16_get(blk + 6);
    if (magic != S64_EXT_OVERFLOW_MAGIC ||
        version != S64_EXT_OVERFLOW_VERSION ||
        count > S64_EXT_OVERFLOW_MAX) {
        errno = EIO;
        return -1;
    }
    size_t need = 8u + (size_t)count * 16u;
    if (need > S64_BLOCK_DATA_SIZE) {
        errno = EIO;
        return -1;
    }
    for (uint16_t i = 0; i < count; ++i) {
        rec[i].start = s64_le64_get(blk + 8u + (size_t)i * 16u);
        rec[i].len = s64_le64_get(blk + 8u + (size_t)i * 16u + 8u);
        if (!s64_extent_range_valid(fs, rec[i].start, rec[i].len)) {
            errno = EIO;
            return -1;
        }
    }
    *count_out = count;
    return 0;
}

int s64_extent_map_write_overflow(const s64_fs *fs, uint64_t overflow_block,
                                  const s64_extent_rec *rec, uint16_t count) {
    if (!fs || fs->fd < 0 || overflow_block == 0 || (!rec && count != 0) ||
        count > S64_EXT_OVERFLOW_MAX) {
        errno = EINVAL;
        return -1;
    }
    if (!s64_extent_range_valid(fs, overflow_block, 1u)) {
        errno = EINVAL;
        return -1;
    }
    for (uint16_t i = 0; i < count; ++i) {
        if (!s64_extent_range_valid(fs, rec[i].start, rec[i].len)) {
            errno = EINVAL;
            return -1;
        }
    }
    uint8_t blk[S64_BLOCK_DATA_SIZE];
    size_t need = 8u + (size_t)count * 16u;
    if (need > S64_BLOCK_DATA_SIZE) {
        errno = ENOSPC;
        return -1;
    }
    memset(blk, 0, sizeof(blk));
    s64_le32_put(blk + 0, S64_EXT_OVERFLOW_MAGIC);
    s64_le16_put(blk + 4, S64_EXT_OVERFLOW_VERSION);
    s64_le16_put(blk + 6, count);
    if (count > 0) {
        for (uint16_t i = 0; i < count; ++i) {
            s64_le64_put(blk + 8u + (size_t)i * 16u, rec[i].start);
            s64_le64_put(blk + 8u + (size_t)i * 16u + 8u, rec[i].len);
        }
    }
    return s64_fs_write_data_block(fs, overflow_block, blk, need);
}

int s64_extent_map_decode(const s64_fs *fs, const s64_disk_inode *din,
                          s64_extent_rec *rec, uint16_t *count_out,
                          uint64_t *overflow_block_out) {
    if (!din || !rec || !count_out || !overflow_block_out || !fs || fs->fd < 0) {
        errno = EINVAL;
        return -1;
    }
    memset(rec, 0, sizeof(s64_extent_rec) * S64_EXT_TOTAL_MAX);
    *count_out = 0;
    *overflow_block_out = 0;
    const uint8_t *map = din->reserved;
    uint32_t magic = s64_le32_get(map + 0);
    uint16_t version = s64_le16_get(map + 4);
    uint16_t inline_count = s64_le16_get(map + 6);
    uint64_t overflow_block = s64_le64_get(map + 8);
    if (magic != S64_EXT_INLINE_MAGIC || version != S64_EXT_INLINE_VERSION ||
        inline_count > S64_EXT_INLINE_MAX) {
        if (din->first_block == 0 || din->size == 0) {
            *count_out = 0;
            return 0;
        }
        uint64_t nblocks = s64_data_blocks_for_size(din->size);
        if (!s64_extent_range_valid(fs, din->first_block, nblocks)) {
            errno = EIO;
            return -1;
        }
        rec[0].start = din->first_block;
        rec[0].len = nblocks;
        *count_out = 1;
        return 0;
    }
    uint16_t total = 0;
    for (uint16_t i = 0; i < inline_count; ++i) {
        rec[total].start = s64_le64_get(map + 16u + (size_t)i * 16u);
        rec[total].len = s64_le64_get(map + 16u + (size_t)i * 16u + 8u);
        if (!s64_extent_range_valid(fs, rec[total].start, rec[total].len)) {
            errno = EIO;
            return -1;
        }
        total++;
    }
    if (overflow_block != 0) {
        if (!s64_extent_range_valid(fs, overflow_block, 1u)) {
            errno = EIO;
            return -1;
        }
        s64_extent_rec extra[S64_EXT_OVERFLOW_MAX];
        uint16_t extra_count = 0;
        if (s64_extent_map_read_overflow(fs, overflow_block, extra, &extra_count) != 0) {
            return -1;
        }
        if ((uint32_t)total + (uint32_t)extra_count > S64_EXT_TOTAL_MAX) {
            errno = EIO;
            return -1;
        }
        memcpy(&rec[total], extra, (size_t)extra_count * sizeof(s64_extent_rec));
        total = (uint16_t)(total + extra_count);
        *overflow_block_out = overflow_block;
    }
    *count_out = total;
    return 0;
}

void s64_extent_map_encode(s64_disk_inode *din, const s64_extent_rec *rec,
                           uint16_t inline_count, uint64_t overflow_block) {
    memset(din->reserved, 0, sizeof(din->reserved));
    if (!rec || inline_count == 0) {
        return;
    }
    /* Clamp so the header count never exceeds what we actually write — the
     * encoder must not claim more inline extents than fit (decoder rejects
     * oversized counts, but the encoder should be honest about its output). */
    if (inline_count > S64_EXT_INLINE_MAX) inline_count = S64_EXT_INLINE_MAX;
    uint8_t map[sizeof(din->reserved)];
    memset(map, 0, sizeof(map));
    s64_le32_put(map + 0, S64_EXT_INLINE_MAGIC);
    s64_le16_put(map + 4, S64_EXT_INLINE_VERSION);
    s64_le16_put(map + 6, inline_count);
    s64_le64_put(map + 8, overflow_block);
    for (uint16_t i = 0; i < inline_count; ++i) {
        s64_le64_put(map + 16u + (size_t)i * 16u, rec[i].start);
        s64_le64_put(map + 16u + (size_t)i * 16u + 8u, rec[i].len);
    }
    memcpy(din->reserved, map, sizeof(map));
}
