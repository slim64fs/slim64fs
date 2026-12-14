// SPDX-License-Identifier: MIT
#ifndef S64_FS_H
#define S64_FS_H

#include <stddef.h>
#include <stdint.h>

#include "s64_crc32c.h"

#define S64_BLOCK_SIZE     4096u
#define S64_BLOCK_HDR_SIZE    8u
#define S64_BLOCK_DATA_SIZE  (S64_BLOCK_SIZE - S64_BLOCK_HDR_SIZE)
#define S64_COMMIT_MAGIC 0x533634434D543100ULL
#define S64_SUPER_MAGIC 0x534C363446533100ULL
#define S64_VERSION_SECONDS 0x00090002u
#define S64_SUPER_VERSION   0x00090003u

static inline int s64_version_supported(uint32_t version) {
    return version == S64_VERSION_SECONDS || version == S64_SUPER_VERSION;
}

#define S64_INODE_SIZE 128u
#define S64_INODES_PER_BLOCK (S64_BLOCK_SIZE / S64_INODE_SIZE)
#define S64_NAME_MAX 255u
/* Writer-side directory depth cap (root children = depth 1). Slim64FS never
 * creates deeper trees; readers tolerate deeper foreign images (Postel). */
#define S64_DIR_DEPTH_MAX 16u
#define S64_DIR_FLUSH_BATCH 64u

static inline uint64_t s64_data_blocks_for_size(uint64_t size) {
    return size / (uint64_t)S64_BLOCK_DATA_SIZE +
           (uint64_t)((size % (uint64_t)S64_BLOCK_DATA_SIZE) != 0u);
}

typedef struct s64_super {
    uint64_t magic;
    uint32_t version;
    uint32_t block_size;
    uint64_t total_blocks;
    uint64_t root_ino;
    uint64_t alloc_start;
    uint64_t alloc_len;
    uint32_t generation;
    uint32_t sb_crc32c;
    uint64_t bitmap_start;
    uint64_t bitmap_blocks;
    uint64_t inode_table_start;
    uint64_t inode_table_blocks;
    uint64_t inode_count;
    uint64_t shadow_bitmap_start;
    uint64_t shadow_inode_start;
    /*
     * reserved layout (v5):
     *   [0..7]  : uint64_t commit_block_b (LE), 0 means legacy single-slot image
     *   [8]     : advisory active commit slot hint (0=A, 1=B), tie-break only
     *   [9..15] : reserved for future use
     */
    uint8_t reserved[16];
} s64_super;

typedef struct s64_commit {
    uint64_t magic;
    uint32_t version;
    uint32_t generation;
    uint32_t bitmap_crc32c;
    uint32_t inode_crc32c;
    uint32_t shadow_bitmap_crc32c;
    uint32_t shadow_inode_crc32c;
    uint32_t commit_crc32c;
    uint8_t reserved[64];
} s64_commit;

typedef struct s64_fs {
    int fd;
    int readonly;
    s64_super sb;
    uint8_t *bitmap_cache;
    size_t bitmap_cache_len;
    int bitmap_cache_valid;
    /* Per-bitmap-block dirty flags (one byte per bitmap block). A flush writes
     * only the blocks touched since the last flush instead of the whole bitmap,
     * eliminating the O(bitmap_size) write amplification on every allocation. */
    uint8_t *bitmap_dirty;
    size_t bitmap_dirty_len;
    int bitmap_dirty_any;
    uint64_t used_inodes_cache;
    int used_inodes_cache_valid;
    /* Free-block count, adjusted incrementally on every bitmap set/clear
     * transition instead of a full popcount rescan on every statfs. */
    uint64_t free_blocks_cache;
    int free_blocks_cache_valid;
    /* Blocks freed since the last checkpoint (one bit per block, parallel to
     * bitmap_cache). The committed state may still reference them, so the
     * allocator treats them as busy until the next checkpoint publishes;
     * reusing them earlier lets a crash restore an inode that points at
     * another file's data. Not counted in free_blocks_cache until released. */
    uint8_t *pending_free;
    uint64_t pending_free_count;
    uint8_t inode_blk_cache[S64_BLOCK_SIZE];
    uint64_t inode_blk_cache_no;
    int inode_blk_cache_valid;
    int inode_blk_cache_dirty;
    /* In-memory allocation cursor: next search starts here, not from alloc_start.
     * Initialized to alloc_start on open/format; not persisted. */
    uint64_t alloc_cursor;
} s64_fs;

#pragma pack(push, 1)
typedef struct s64_disk_inode {
    uint16_t mode;
    uint16_t links;
    uint32_t uid;
    uint32_t gid;
    uint64_t size;
    uint64_t first_block;
    uint64_t atime_sec;
    uint64_t mtime_sec;
    uint64_t ctime_sec;
    /*
     * reserved[] ownership:
     * - regular file inodes: extent-map encoder/decoder owns this region
     * - directory inodes: reserved[0..7] stores dirlog_head_block (LE)
     */
    uint8_t reserved[64];
    uint32_t atime_nsec;
    uint32_t mtime_nsec;
    uint32_t ctime_nsec;
} s64_disk_inode;
#pragma pack(pop)

_Static_assert(offsetof(s64_disk_inode, atime_nsec) == 116, "inode timestamp offset");

enum s64_stamp { S64_CHANGE, S64_MODIFY, S64_CREATE };
void s64_inode_stamp(s64_disk_inode *din, enum s64_stamp kind);

typedef struct s64_disk_dirent {
    uint64_t ino;
    uint16_t reclen;
    uint8_t namelen;
    uint8_t type;
    char name[];
} s64_disk_dirent;

_Static_assert(sizeof(s64_disk_inode) == S64_INODE_SIZE,
               "s64_disk_inode size mismatch — on-disk format has diverged");
_Static_assert(S64_INODE_SIZE == 128u,
               "inode wire size changed — format version bump required");
_Static_assert(S64_BLOCK_DATA_SIZE == 4088u,
               "block data size mismatch — layout arithmetic error");

typedef struct s64_format_layout {
    uint64_t total_blocks;
    uint64_t inode_count;
    uint64_t bitmap_start;
    uint64_t bitmap_blocks;
    uint64_t inode_table_start;
    uint64_t inode_table_blocks;
    uint64_t commit_block_a;
    uint64_t commit_block_b;
    uint64_t txn_block;
    uint64_t shadow_bitmap_start;
    uint64_t shadow_inode_start;
    uint64_t alloc_start;
    uint64_t alloc_len;
} s64_format_layout;

int s64_fs_compute_layout(uint64_t total_blocks, s64_format_layout *out);
int s64_fs_inode_read_all(const s64_fs *fs, const s64_disk_inode *din, void *buf_out, size_t len);
int s64_fs_inode_read_at(const s64_fs *fs, const s64_disk_inode *din, uint64_t off, void *buf_out, size_t len);
int s64_fs_write_data_run(const s64_fs *fs, uint64_t first_block, uint64_t block_count, const void *data, size_t data_len);
int s64_fs_inode_free_blocks(s64_fs *fs, const s64_disk_inode *din);
int s64_fs_format(const char *path, uint64_t total_blocks);
int s64_fs_format_force(const char *path, uint64_t total_blocks);
int s64_fs_open(s64_fs *fs, const char *path);
int s64_fs_open_readonly(s64_fs *fs, const char *path);
void s64_fs_close(s64_fs *fs);
int s64_fs_checkpoint(s64_fs *fs);
int s64_fs_validate(s64_fs *fs);
int s64_fs_count_free_blocks(const s64_fs *fs, uint64_t *free_out);
int s64_fs_count_used_inodes(s64_fs *fs, uint64_t *used_out);
int s64_fs_read_block(const s64_fs *fs, uint64_t blockno, void *buf);
int s64_fs_write_block(const s64_fs *fs, uint64_t blockno, const void *buf);
int s64_fs_alloc_block(s64_fs *fs, uint64_t *blockno_out);
int s64_fs_free_block(s64_fs *fs, uint64_t blockno);
int s64_fs_reconcile_bitmap(s64_fs *fs);
int s64_fs_alloc_run(s64_fs *fs, uint64_t count, uint64_t *first_block_out);
int s64_fs_find_run(s64_fs *fs, uint64_t count, uint64_t *first_out);
int s64_fs_mark_run(s64_fs *fs, uint64_t first, uint64_t count);
int s64_fs_write_data_block(const s64_fs *fs, uint64_t blockno, const void *data, size_t data_len);
int s64_fs_read_data_block(const s64_fs *fs, uint64_t blockno, void *data_out, size_t data_cap);
int s64_fs_write_file_simple(s64_fs *fs, uint64_t ino, const void *buf, size_t len);
int s64_fs_extend_file(s64_fs *fs, uint64_t ino, const void *append_buf, size_t append_len);
int s64_fs_write_file_inplace(s64_fs *fs, uint64_t ino, const void *buf, size_t len, size_t off);
int s64_fs_read_inode(const s64_fs *fs, uint64_t ino, s64_disk_inode *out);
int s64_fs_write_inode(const s64_fs *fs, uint64_t ino, const s64_disk_inode *in);
int s64_fs_write_inode_dsync(const s64_fs *fs, uint64_t ino, const s64_disk_inode *in);
int s64_fs_select_active_commit(int fd, const s64_super *sb, s64_commit *out);

#endif
