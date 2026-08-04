// SPDX-License-Identifier: MIT
#ifndef S64_DIRLOG_H
#define S64_DIRLOG_H

#include <stddef.h>
#include <stdint.h>

#include "s64_fs.h"

#define S64_DIRLOG_MAGIC         0x533634444C474FULL
#define S64_DIROP_CREATE         1u
#define S64_DIROP_DELETE         2u
#define S64_DIROP_RENAME_FROM    3u
#define S64_DIROP_RENAME_TO      4u
#define S64_DIRLOG_BLOCK_HDR_SIZE 16u  /* next_block(8) + used(2) + pad(6) */
#define S64_DIRLOG_REC_HDR_SIZE   44u  /* magic(8)+seq(8)+parent(8)+child(8)+op(4)+namelen(2)+flags(2)+crc(4) */

_Static_assert(S64_DIRLOG_BLOCK_HDR_SIZE == 16u,
               "dirlog block header size changed — format version bump required");
_Static_assert(S64_DIRLOG_REC_HDR_SIZE == 44u,
               "dirlog record header size changed — format version bump required");

typedef struct s64_dirlog_record_view {
    uint64_t seq;
    uint64_t parent_ino;
    uint64_t child_ino;
    uint32_t op;
    uint16_t name_len;
    uint16_t flags;
    const char *name;
} s64_dirlog_record_view;

typedef int (*s64_dirlog_replay_cb)(const s64_dirlog_record_view *rec, void *user);

uint64_t s64_dirlog_head_get(const s64_disk_inode *din);
void s64_dirlog_head_set(s64_disk_inode *din, uint64_t blockno);

/* tail_cache (optional, may be NULL): caller-maintained hint holding the
 * chain's tail block number. Read as a fast path (skips the head-to-tail
 * walk), verified before use, updated on successful append. Callers must
 * reset it to 0 whenever the chain is freed (s64_dirlog_free_chain). */
int s64_dirlog_append_record(s64_fs *fs,
                             uint64_t dir_ino,
                             uint64_t seq,
                             uint64_t child_ino,
                             uint32_t op,
                             const char *name,
                             uint16_t flags,
                             uint64_t *tail_cache);

int s64_dirlog_replay_dir(const s64_fs *fs,
                          const s64_disk_inode *din,
                          uint64_t dir_ino,
                          s64_dirlog_replay_cb cb,
                          void *user,
                          uint64_t *max_seq_out);

int s64_dirlog_chain_ok(const s64_fs *fs, const s64_disk_inode *din);
int s64_dirlog_free_chain(s64_fs *fs, s64_disk_inode *din, uint64_t ino);

#endif
