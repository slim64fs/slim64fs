// SPDX-License-Identifier: MIT
#ifndef S64_EXTENT_MAP_H
#define S64_EXTENT_MAP_H

#include <stdint.h>

#include "s64_fs.h"

#define S64_EXT_INLINE_MAGIC 0x53363445u /* "S64E" */
#define S64_EXT_INLINE_VERSION 2u
#define S64_EXT_INLINE_MAX 3u
#define S64_EXT_OVERFLOW_MAGIC 0x53363458u /* "S64X" */
#define S64_EXT_OVERFLOW_VERSION 1u
#define S64_EXT_OVERFLOW_MAX 255u
#define S64_EXT_TOTAL_MAX (S64_EXT_INLINE_MAX + S64_EXT_OVERFLOW_MAX)

typedef struct s64_extent_rec {
    uint64_t start;
    uint64_t len;
} s64_extent_rec;

int s64_extent_map_decode(const s64_fs *fs, const s64_disk_inode *din,
                          s64_extent_rec *rec, uint16_t *count_out,
                          uint64_t *overflow_block_out);

void s64_extent_map_encode(s64_disk_inode *din, const s64_extent_rec *rec,
                           uint16_t inline_count, uint64_t overflow_block);

int s64_extent_map_write_overflow(const s64_fs *fs, uint64_t overflow_block,
                                  const s64_extent_rec *rec, uint16_t count);

#endif
