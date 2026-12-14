// SPDX-License-Identifier: MIT
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "s64_dirlog.h"
#include "s64_disk.h"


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

static uint32_t s64_dirlog_record_crc(const uint8_t *hdr40, const char *name, uint16_t name_len) {
    uint8_t tmp[S64_DIRLOG_REC_HDR_SIZE];
    memcpy(tmp, hdr40, S64_DIRLOG_REC_HDR_SIZE);
    s64_le32_put(tmp + 40, 0);
    uint32_t crc = s64_crc32c(0, tmp, S64_DIRLOG_REC_HDR_SIZE);
    if (name_len > 0) {
        crc = s64_crc32c(crc, name, name_len);
    }
    return crc;
}

uint64_t s64_dirlog_head_get(const s64_disk_inode *din) {
    if (!din) return 0;
    return s64_u64_le_get(din->reserved + 0);
}

void s64_dirlog_head_set(s64_disk_inode *din, uint64_t blockno) {
    assert(din != NULL);
    assert(S_ISDIR(din->mode));
    s64_u64_le_put(din->reserved + 0, blockno);
}

static int s64_dirlog_block_read(const s64_fs *fs, uint64_t blockno, uint8_t blk[S64_BLOCK_DATA_SIZE]) {
    return s64_fs_read_data_block(fs, blockno, blk, S64_BLOCK_DATA_SIZE);
}

static int s64_dirlog_block_write(const s64_fs *fs, uint64_t blockno, const uint8_t blk[S64_BLOCK_DATA_SIZE], size_t len) {
    return s64_fs_write_data_block(fs, blockno, blk, len);
}

static uint64_t s64_dirlog_blk_next(const uint8_t blk[S64_BLOCK_DATA_SIZE]) {
    return s64_le64_get(blk + 0);
}

static void s64_dirlog_blk_set_next(uint8_t blk[S64_BLOCK_DATA_SIZE], uint64_t next) {
    s64_le64_put(blk + 0, next);
}

static uint16_t s64_dirlog_blk_used(const uint8_t blk[S64_BLOCK_DATA_SIZE]) {
    return s64_le16_get(blk + 8);
}

static void s64_dirlog_blk_set_used(uint8_t blk[S64_BLOCK_DATA_SIZE], uint16_t used) {
    s64_le16_put(blk + 8, used);
}

static int s64_dirlog_record_encode(uint8_t *out, size_t out_cap,
                                    uint64_t seq, uint64_t parent_ino, uint64_t child_ino,
                                    uint32_t op, uint16_t flags,
                                    const char *name, uint16_t name_len,
                                    size_t *written) {
    if (!out || !written || (!name && name_len != 0)) {
        errno = EINVAL;
        return -1;
    }
    if (name_len > S64_NAME_MAX) {
        errno = ENAMETOOLONG;
        return -1;
    }
    size_t need = S64_DIRLOG_REC_HDR_SIZE + (size_t)name_len;
    if (need > out_cap) {
        errno = ENOSPC;
        return -1;
    }
    memset(out, 0, need);
    s64_le64_put(out + 0, S64_DIRLOG_MAGIC);
    s64_le64_put(out + 8, seq);
    s64_le64_put(out + 16, parent_ino);
    s64_le64_put(out + 24, child_ino);
    s64_le32_put(out + 32, op);
    s64_le16_put(out + 36, name_len);
    s64_le16_put(out + 38, flags);
    if (name_len > 0) {
        memcpy(out + S64_DIRLOG_REC_HDR_SIZE, name, name_len);
    }
    s64_le32_put(out + 40, s64_dirlog_record_crc(out, name, name_len));
    *written = need;
    return 0;
}

/* Cheap structural sanity check used to validate a cached tail block before
 * trusting it: header must fit and, if records are present, the first one
 * must carry the dirlog magic. Mirrors the per-block checks in chain_ok. */
static int s64_dirlog_blk_plausible(const uint8_t blk[S64_BLOCK_DATA_SIZE]) {
    uint16_t used = s64_dirlog_blk_used(blk);
    if ((size_t)S64_DIRLOG_BLOCK_HDR_SIZE + (size_t)used > S64_BLOCK_DATA_SIZE) return 0;
    if (used >= S64_DIRLOG_REC_HDR_SIZE &&
        s64_u64_le_get(blk + S64_DIRLOG_BLOCK_HDR_SIZE) != S64_DIRLOG_MAGIC) return 0;
    return 1;
}

int s64_dirlog_append_record(s64_fs *fs,
                             uint64_t dir_ino,
                             uint64_t seq,
                             uint64_t child_ino,
                             uint32_t op,
                             const char *name,
                             uint16_t flags,
                             uint64_t *tail_cache) {
    if (!fs || fs->fd < 0 || dir_ino == 0 || !name) {
        errno = EINVAL;
        return -1;
    }

    s64_disk_inode din;
    if (s64_fs_read_inode(fs, dir_ino, &din) != 0) {
        return -1;
    }
    if (!S_ISDIR(din.mode)) {
        errno = EINVAL;
        return -1;
    }

    size_t name_len_full = strlen(name);
    if (name_len_full > S64_NAME_MAX) { errno = ENAMETOOLONG; return -1; }
    uint16_t name_len = (uint16_t)name_len_full;
    uint8_t rec[S64_DIRLOG_REC_HDR_SIZE + S64_NAME_MAX];
    size_t rec_len = 0;
    if (s64_dirlog_record_encode(rec, sizeof(rec), seq, dir_ino, child_ino, op, flags, name, name_len, &rec_len) != 0) {
        return -1;
    }

    uint64_t head = s64_dirlog_head_get(&din);
    uint8_t blk[S64_BLOCK_DATA_SIZE];
    uint64_t tail_block = 0;

    if (head == 0) {
        if (s64_fs_alloc_block(fs, &head) != 0) return -1;
        memset(blk, 0, sizeof(blk));
        s64_dirlog_blk_set_next(blk, 0);
        s64_dirlog_blk_set_used(blk, 0);
        s64_dirlog_head_set(&din, head);
        if (s64_dirlog_block_write(fs, head, blk, S64_DIRLOG_BLOCK_HDR_SIZE) != 0 ||
            s64_fs_write_inode(fs, dir_ino, &din) != 0) {
            int err = errno;
            (void)s64_fs_free_block(fs, head);
            errno = err;
            return -1;
        }
        tail_block = head;
        /* blk already holds the fresh empty tail — no re-read needed. */
    } else {
        /* Fast path: the caller-maintained tail cache makes append O(1)
         * instead of an O(chain) head-to-tail walk per namespace op. The
         * cached block is trusted only if it reads back as a plausible
         * dirlog tail (next == 0); otherwise fall back to the full walk. */
        tail_block = 0;
        if (tail_cache && *tail_cache != 0 &&
            s64_dirlog_block_read(fs, *tail_cache, blk) == 0 &&
            s64_dirlog_blk_next(blk) == 0 &&
            s64_dirlog_blk_plausible(blk)) {
            tail_block = *tail_cache;
        }
        if (tail_block == 0) {
            tail_block = head;
            int depth = 0;
            for (;;) {
                /* Depth cap guards against a cyclic in-range next chain in a
                 * malformed image (out-of-range links are already rejected by the
                 * block-read layer). Mirrors s64_dirlog_chain_ok. */
                if (++depth > 4096) { errno = EIO; return -1; }
                if (s64_dirlog_block_read(fs, tail_block, blk) != 0) return -1;
                uint64_t next = s64_dirlog_blk_next(blk);
                if (next == 0) break;
                tail_block = next;
            }
        }
    }

    uint16_t used = s64_dirlog_blk_used(blk);
    if ((size_t)S64_DIRLOG_BLOCK_HDR_SIZE + used + rec_len > S64_BLOCK_DATA_SIZE) {
        /* Initialise the new block before linking it, so the chain never
         * points at an unwritten block. */
        uint64_t next = 0;
        uint8_t fresh[S64_BLOCK_DATA_SIZE];
        memset(fresh, 0, sizeof(fresh));
        if (s64_fs_alloc_block(fs, &next) != 0) return -1;
        s64_dirlog_blk_set_next(blk, next);
        if (s64_dirlog_block_write(fs, next, fresh, S64_DIRLOG_BLOCK_HDR_SIZE) != 0 ||
            s64_dirlog_block_write(fs, tail_block, blk, S64_DIRLOG_BLOCK_HDR_SIZE + (size_t)used) != 0) {
            int err = errno;
            (void)s64_fs_free_block(fs, next);
            errno = err;
            return -1;
        }

        memset(blk, 0, sizeof(blk));
        tail_block = next;
        used = 0;
    }

    memcpy(blk + S64_DIRLOG_BLOCK_HDR_SIZE + used, rec, rec_len);
    used = (uint16_t)(used + rec_len);
    s64_dirlog_blk_set_used(blk, used);
    if (s64_dirlog_block_write(fs, tail_block, blk, S64_DIRLOG_BLOCK_HDR_SIZE + (size_t)used) != 0) return -1;

    if (tail_cache) *tail_cache = tail_block;
    return 0;
}

int s64_dirlog_replay_dir(const s64_fs *fs,
                          const s64_disk_inode *din,
                          uint64_t dir_ino,
                          s64_dirlog_replay_cb cb,
                          void *user,
                          uint64_t *max_seq_out) {
    if (!fs || fs->fd < 0 || !din || !cb) {
        errno = EINVAL;
        return -1;
    }
    if (max_seq_out) *max_seq_out = 0;
    if (!S_ISDIR(din->mode)) return 0;

    uint64_t blockno = s64_dirlog_head_get(din);
    uint64_t max_seq = 0;
    uint8_t blk[S64_BLOCK_DATA_SIZE];
    int depth = 0;

    while (blockno != 0) {
        /* Depth cap guards against a cyclic in-range next chain in a
         * malformed image — without it a cycle of CRC-valid blocks with
         * used=0 loops forever. Mirrors s64_dirlog_chain_ok and the
         * append-path tail walk. Treat as end-of-log (stale chain). */
        if (++depth > 4096) goto done;
        if (s64_dirlog_block_read(fs, blockno, blk) != 0) return -1;
        uint16_t used = s64_dirlog_blk_used(blk);
        if ((size_t)S64_DIRLOG_BLOCK_HDR_SIZE + used > S64_BLOCK_DATA_SIZE) break;
        size_t off = S64_DIRLOG_BLOCK_HDR_SIZE;
        size_t lim = S64_DIRLOG_BLOCK_HDR_SIZE + used;
        while (off < lim) {
            if (lim - off < S64_DIRLOG_REC_HDR_SIZE) {
                goto done;
            }
            const uint8_t *rec = blk + off;
            uint64_t magic = s64_le64_get(rec + 0);
            uint64_t seq = s64_le64_get(rec + 8);
            uint64_t parent_ino = s64_le64_get(rec + 16);
            uint64_t child_ino = s64_le64_get(rec + 24);
            uint32_t op = s64_le32_get(rec + 32);
            uint16_t name_len = s64_le16_get(rec + 36);
            uint16_t flags = s64_le16_get(rec + 38);
            uint32_t crc = s64_le32_get(rec + 40);
            if (magic != S64_DIRLOG_MAGIC || name_len > S64_NAME_MAX) {
                goto done;
            }
            size_t rec_len = S64_DIRLOG_REC_HDR_SIZE + (size_t)name_len;
            if (off + rec_len > lim) {
                goto done;
            }
            if (op < S64_DIROP_CREATE || op > S64_DIROP_RENAME_TO) {
                goto done;
            }
            if (parent_ino != dir_ino || child_ino == 0) {
                goto done;
            }
            const char *name = (const char *)(rec + S64_DIRLOG_REC_HDR_SIZE);
            if (crc != s64_dirlog_record_crc(rec, name, name_len)) {
                goto done;
            }
            /* Hostile-name guard: legitimate namespace ops never log ".",
             * "..", or names containing '/'/NUL — such a record is crafted
             * or corrupt. Treat as end-of-log rather than replaying it into
             * the directory (a replayed ".." would hijack path resolution). */
            if (!s64_dirent_name_valid(name, name_len) ||
                (name_len == 1 && name[0] == '.') ||
                (name_len == 2 && name[0] == '.' && name[1] == '.')) {
                goto done;
            }
            s64_dirlog_record_view view;
            view.seq = seq;
            view.parent_ino = parent_ino;
            view.child_ino = child_ino;
            view.op = op;
            view.name_len = name_len;
            view.flags = flags;
            view.name = name;
            if (cb(&view, user) != 0) {
                return -1;
            }
            if (seq > max_seq) max_seq = seq;
            off += rec_len;
        }
        blockno = s64_dirlog_blk_next(blk);
    }

done:
    if (max_seq_out) *max_seq_out = max_seq;
    return 0;
}

int s64_dirlog_chain_ok(const s64_fs *fs, const s64_disk_inode *din) {
    if (!fs || !din || !S_ISDIR(din->mode)) return 1;
    uint64_t blockno = s64_dirlog_head_get(din);
    if (blockno == 0) return 1;

    uint8_t blk[S64_BLOCK_DATA_SIZE];
    int depth = 0;
    while (blockno != 0) {
        if (++depth > 4096) return 0;
        if (blockno >= fs->sb.total_blocks) return 0;
        if (s64_dirlog_block_read(fs, blockno, blk) != 0) return 0;
        uint64_t next = s64_dirlog_blk_next(blk);
        uint16_t used = s64_dirlog_blk_used(blk);
        if (next != 0 && next >= fs->sb.total_blocks) return 0;
        if ((size_t)S64_DIRLOG_BLOCK_HDR_SIZE + (size_t)used > S64_BLOCK_DATA_SIZE) return 0;
        if (used >= S64_DIRLOG_REC_HDR_SIZE) {
            uint64_t rec_magic = s64_u64_le_get(blk + S64_DIRLOG_BLOCK_HDR_SIZE);
            if (rec_magic != S64_DIRLOG_MAGIC) return 0;
        }
        blockno = next;
    }
    return 1;
}

int s64_dirlog_free_chain(s64_fs *fs, s64_disk_inode *din, uint64_t ino) {
    if (!fs || fs->fd < 0 || !din) {
        errno = EINVAL;
        return -1;
    }
    if (!S_ISDIR(din->mode)) {
        errno = EINVAL;
        return -1;
    }

    uint64_t blockno = s64_dirlog_head_get(din);
    uint8_t blk[S64_BLOCK_DATA_SIZE];
    int depth = 0;

    /* Detach the chain once before returning any block to the allocator. */
    if (blockno != 0) {
        s64_dirlog_head_set(din, 0);
        if (s64_fs_write_inode(fs, ino, din) != 0) return -1;
    }

    while (blockno != 0) {
        /* Depth cap guards against a cyclic in-range next chain in a malformed
         * image — s64_fs_free_block is idempotent on already-free blocks, so a
         * cycle would otherwise loop forever. Mirrors the other chain walkers. */
        if (++depth > 4096) { errno = EIO; return -1; }
        if (s64_dirlog_block_read(fs, blockno, blk) != 0) return -1;
        uint64_t next = s64_dirlog_blk_next(blk);
        if (s64_fs_free_block(fs, blockno) != 0) return -1;
        blockno = next;
    }

    return 0;
}
