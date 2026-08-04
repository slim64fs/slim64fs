// SPDX-License-Identifier: MIT
/* slim64fs_debug — deterministic single-image corruption injector.
 * THIS UTILITY WRITES TO AND CORRUPTS THE TARGET IMAGE.
 * NOT safe for production images. Fixture and corpus generation only.
 *
 * Requires --yes flag to perform any mutation. No --yes = no writes.
 * Burnin/crash simulation is explicitly out of scope for this utility.
 * That belongs in slim64fs_burnin (future V6.2).
 *
 * Design contract:
 *   - Every injection is deterministic and produces one action line.
 *   - Single-image mutator only. Corpus = external script loop.
 *   - Multiple flags allowed in one run, executed left to right.
 *   - --yes is required. Missing --yes with mutation flags = exit 1. */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "s64_dirlog.h"
#include "s64_disk.h"
#include "s64_extent_map.h"
#include "s64_fs.h"
#include "s64_txn.h"

typedef enum {
    OP_FLIP_CRC = 0,
    OP_INVALIDATE_SLOT,
    OP_INJECT_ORPHAN,
    OP_TEAR_DIRLOG,
    OP_TORN_TXN,
} op_kind;

typedef struct {
    op_kind kind;
    uint64_t num;
    char slot;
} op_item;

typedef struct {
    int yes;
    int help;
    const char *image;
    op_item ops[64];
    size_t op_count;
} opts_t;

static int pread_all(int fd, void *buf, size_t len, off_t off) {
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(fd, p + done, len - done, off + (off_t)done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

static int pwrite_all(int fd, const void *buf, size_t len, off_t off) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = pwrite(fd, p + done, len - done, off + (off_t)done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

static void usage(const char *argv0, FILE *out) {
    fprintf(out,
            "Usage: %s --yes [--flip-crc <block>] [--invalidate-slot <A|B>]\n"
            "              [--inject-orphan] [--tear-dirlog <ino>] [--torn-txn]\n"
            "              [--help] <image>\n"
            "Mutators execute in argv order, left to right.\n",
            argv0);
}

static int push_op(opts_t *o, const op_item *it) {
    if (o->op_count >= sizeof(o->ops) / sizeof(o->ops[0])) return -1;
    o->ops[o->op_count++] = *it;
    return 0;
}

static int parse_u64(const char *s, uint64_t *out) {
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || !end || *end != '\0') return -1;
    *out = (uint64_t)v;
    return 0;
}

static int parse_args(int argc, char **argv, opts_t *o, const char **err) {
    memset(o, 0, sizeof(*o));
    int i = 1;
    while (i < argc) {
        const char *a = argv[i];
        if (strcmp(a, "--yes") == 0) {
            o->yes = 1;
        } else if (strcmp(a, "--help") == 0) {
            o->help = 1;
        } else if (strcmp(a, "--burnin") == 0 || strcmp(a, "--random-crash-after") == 0) {
            *err = "error: --burnin/--random-crash-after deferred to slim64fs_burnin (V6.2)";
            return -1;
        } else if (strcmp(a, "--flip-crc") == 0) {
            op_item it;
            memset(&it, 0, sizeof(it));
            it.kind = OP_FLIP_CRC;
            if (i + 1 >= argc || parse_u64(argv[i + 1], &it.num) != 0) {
                *err = "error: --flip-crc requires <block>";
                return -1;
            }
            if (push_op(o, &it) != 0) {
                *err = "error: too many operations";
                return -1;
            }
            i++;
        } else if (strcmp(a, "--invalidate-slot") == 0) {
            op_item it;
            memset(&it, 0, sizeof(it));
            it.kind = OP_INVALIDATE_SLOT;
            if (i + 1 >= argc) {
                *err = "error: --invalidate-slot requires <A|B>";
                return -1;
            }
            it.slot = argv[i + 1][0];
            if ((it.slot != 'A' && it.slot != 'B') || argv[i + 1][1] != '\0') {
                *err = "error: --invalidate-slot requires A or B";
                return -1;
            }
            if (push_op(o, &it) != 0) {
                *err = "error: too many operations";
                return -1;
            }
            i++;
        } else if (strcmp(a, "--inject-orphan") == 0) {
            op_item it;
            memset(&it, 0, sizeof(it));
            it.kind = OP_INJECT_ORPHAN;
            if (push_op(o, &it) != 0) {
                *err = "error: too many operations";
                return -1;
            }
        } else if (strcmp(a, "--tear-dirlog") == 0) {
            op_item it;
            memset(&it, 0, sizeof(it));
            it.kind = OP_TEAR_DIRLOG;
            if (i + 1 >= argc || parse_u64(argv[i + 1], &it.num) != 0) {
                *err = "error: --tear-dirlog requires <ino>";
                return -1;
            }
            if (push_op(o, &it) != 0) {
                *err = "error: too many operations";
                return -1;
            }
            i++;
        } else if (strcmp(a, "--torn-txn") == 0) {
            op_item it;
            memset(&it, 0, sizeof(it));
            it.kind = OP_TORN_TXN;
            if (push_op(o, &it) != 0) {
                *err = "error: too many operations";
                return -1;
            }
        } else if (a[0] == '-') {
            *err = "error: unknown option";
            return -1;
        } else {
            if (o->image != NULL) {
                *err = "error: multiple images provided";
                return -1;
            }
            o->image = a;
        }
        i++;
    }

    return 0;
}

static uint64_t commit_block_a(const s64_super *sb) {
    return sb->inode_table_start + sb->inode_table_blocks;
}

static uint64_t commit_block_b(const s64_super *sb) {
    return s64_le64_get(sb->reserved + 0);
}

static uint64_t txn_blockno(const s64_super *sb) {
    uint64_t b = commit_block_b(sb);
    return (b == 0) ? 0 : (b + 1u);
}

static int op_flip_crc(s64_fs *fs, uint64_t blockno) {
    uint8_t raw[S64_BLOCK_SIZE];
    if (pread_all(fs->fd, raw, sizeof(raw), (off_t)(blockno * (uint64_t)S64_BLOCK_SIZE)) != 0) {
        return -1;
    }

    size_t off = 0;
    if (blockno == 0) {
        off = 52u; /* superblock sb_crc32c */
    } else if (blockno == commit_block_a(&fs->sb) || blockno == commit_block_b(&fs->sb)) {
        off = 32u; /* commit_crc32c */
    } else if (blockno == txn_blockno(&fs->sb) && txn_blockno(&fs->sb) != 0) {
        off = 32u; /* txn crc32c */
    } else {
        off = 0u;
    }

    raw[off] ^= 0x1u;
    if (pwrite_all(fs->fd, raw, sizeof(raw), (off_t)(blockno * (uint64_t)S64_BLOCK_SIZE)) != 0) {
        return -1;
    }

    printf("applied: flip-crc block=%" PRIu64 " byte=%zu bit=0\n", blockno, off);
    return 0;
}

static int op_invalidate_slot(s64_fs *fs, char slot) {
    uint64_t blk = (slot == 'A') ? commit_block_a(&fs->sb) : commit_block_b(&fs->sb);
    if (slot == 'B' && blk == 0) {
        errno = EINVAL;
        return -1;
    }

    uint8_t raw[S64_BLOCK_SIZE];
    if (pread_all(fs->fd, raw, sizeof(raw), (off_t)(blk * (uint64_t)S64_BLOCK_SIZE)) != 0) {
        return -1;
    }
    uint32_t cur = s64_le32_get(raw + 32u);
    s64_le32_put(raw + 32u, cur ^ 0xFFFFFFFFu);
    if (pwrite_all(fs->fd, raw, sizeof(raw), (off_t)(blk * (uint64_t)S64_BLOCK_SIZE)) != 0) {
        return -1;
    }
    printf("applied: invalidate-slot slot=%c crc_corrupted=yes\n", slot);
    return 0;
}

static int op_inject_orphan(s64_fs *fs) {
    uint64_t orphan_ino = 0;
    for (uint64_t ino = 1; ino <= fs->sb.inode_count; ++ino) {
        if (ino == fs->sb.root_ino) continue;
        s64_disk_inode din;
        if (s64_fs_read_inode(fs, ino, &din) != 0) return -1;
        if (din.mode == 0) {
            orphan_ino = ino;
            break;
        }
    }
    if (orphan_ino == 0) {
        errno = ENOSPC;
        return -1;
    }

    uint64_t blk = 0;
    if (s64_fs_alloc_block(fs, &blk) != 0) return -1;

    /* Bitmap IS marked for the orphan's data block.
     * The orphan condition is: inode allocated, block allocated,
     * but no directory entry references this inode.
     * This is UNREACHABLE, not CORRUPT.
     * Do not confuse with referenced-but-free (bitmap inconsistency). */
    uint8_t pattern[512];
    for (size_t i = 0; i < sizeof(pattern); ++i) {
        pattern[i] = (uint8_t)("S64_DEBUG_ORPHAN"[i % 16]);
    }
    if (s64_fs_write_data_block(fs, blk, pattern, sizeof(pattern)) != 0) return -1;

    s64_disk_inode din;
    memset(&din, 0, sizeof(din));
    din.mode = (uint16_t)(S_IFREG | 0644);
    din.links = 0;
    din.size = 512;
    din.first_block = blk;
    s64_extent_rec rec[1];
    rec[0].start = blk;
    rec[0].len = 1;
    s64_extent_map_encode(&din, rec, 1, 0);
    if (s64_fs_write_inode(fs, orphan_ino, &din) != 0) return -1;
    if (s64_fs_checkpoint(fs) != 0) return -1;

    printf("applied: inject-orphan ino=%" PRIu64 " blk=%" PRIu64 "\n", orphan_ino, blk);
    return 0;
}

static int op_tear_dirlog(s64_fs *fs, uint64_t ino) {
    s64_disk_inode din;
    if (s64_fs_read_inode(fs, ino, &din) != 0) return -1;
    if (!S_ISDIR(din.mode)) {
        errno = EINVAL;
        return -1;
    }

    uint64_t head = s64_dirlog_head_get(&din);
    if (head == 0) {
        errno = ENOENT;
        return -1;
    }

    uint64_t tail = head;
    uint8_t blk[S64_BLOCK_DATA_SIZE];
    uint64_t steps = 0;
    while (steps++ < fs->sb.inode_count) {
        if (s64_fs_read_data_block(fs, tail, blk, sizeof(blk)) != 0) return -1;
        uint64_t next = s64_le64_get(blk + 0);
        if (next == 0) break;
        tail = next;
    }
    if (steps > fs->sb.inode_count) {
        errno = ELOOP;
        return -1;
    }

    if (s64_fs_read_data_block(fs, tail, blk, sizeof(blk)) != 0) return -1;
    uint16_t used = s64_le16_get(blk + 8);
    if ((size_t)S64_DIRLOG_BLOCK_HDR_SIZE + (size_t)used > S64_BLOCK_DATA_SIZE) {
        errno = EIO;
        return -1;
    }

    size_t off = S64_DIRLOG_BLOCK_HDR_SIZE;
    size_t lim = S64_DIRLOG_BLOCK_HDR_SIZE + (size_t)used;
    size_t last_off = 0;
    size_t last_len = 0;
    while (off < lim) {
        size_t rem = lim - off;
        if (rem < S64_DIRLOG_REC_HDR_SIZE) {
            errno = EIO;
            return -1;
        }
        if (s64_le64_get(blk + off + 0) != S64_DIRLOG_MAGIC) {
            errno = EIO;
            return -1;
        }
        uint16_t name_len = s64_le16_get(blk + off + 36);
        size_t rec_len = S64_DIRLOG_REC_HDR_SIZE + (size_t)name_len;
        if (name_len > S64_NAME_MAX || rem < rec_len) {
            errno = EIO;
            return -1;
        }
        last_off = off;
        last_len = rec_len;
        off += rec_len;
    }
    if (last_len < 4u) {
        errno = EIO;
        return -1;
    }

    memset(blk + last_off + last_len - 4u, 0, 4u);
    if (s64_fs_write_data_block(fs, tail, blk, S64_BLOCK_DATA_SIZE) != 0) return -1;

    printf("applied: tear-dirlog ino=%" PRIu64 " tail_block=%" PRIu64 " torn_bytes=4\n", ino, tail);
    return 0;
}

static int op_torn_txn(s64_fs *fs) {
    uint64_t t = txn_blockno(&fs->sb);
    if (t == 0) {
        errno = EINVAL;
        return -1;
    }

    s64_txn_header h;
    memset(&h, 0, sizeof(h));
    h.magic = S64_TXN_MAGIC;
    h.txn_id = (uint64_t)fs->sb.generation + 1u;
    h.parent_checkpoint_gen = fs->sb.generation;
    h.kind = S64_TXN_KIND_EXTEND;
    h.state = S64_TXN_STATE_PENDING;
    h.crc32c = s64_txn_crc(&h);

    uint8_t block[S64_BLOCK_SIZE];
    s64_txn_encode_block(block, &h);
    if (pwrite_all(fs->fd, block, sizeof(block), (off_t)(t * (uint64_t)S64_BLOCK_SIZE)) != 0) {
        return -1;
    }

    printf("applied: torn-txn txn_block=%" PRIu64 " state=PENDING\n", t);
    return 0;
}

int main(int argc, char **argv) {
    opts_t o;
    const char *err = NULL;
    if (parse_args(argc, argv, &o, &err) != 0) {
        if (err) fprintf(stderr, "%s\n", err);
        usage(argv[0], stderr);
        return 1;
    }
    if (o.help) {
        usage(argv[0], stdout);
        return 0;
    }
    if (!o.image) {
        usage(argv[0], stderr);
        return 1;
    }
    if (o.op_count == 0) {
        usage(argv[0], stderr);
        return 1;
    }
    if (!o.yes) {
        fprintf(stderr, "error: slim64fs_debug requires --yes to confirm destructive intent\n");
        usage(argv[0], stderr);
        return 1;
    }

    s64_fs fs;
    if (s64_fs_open(&fs, o.image) != 0) {
        perror("slim64fs_debug: open");
        return 1;
    }

    size_t applied = 0;
    size_t failed = 0;
    for (size_t i = 0; i < o.op_count; ++i) {
        int rc = -1;
        const op_item *it = &o.ops[i];
        errno = 0;
        switch (it->kind) {
            case OP_FLIP_CRC:
                rc = op_flip_crc(&fs, it->num);
                if (rc != 0) fprintf(stdout, "failed:  flip-crc reason=%s\n", strerror(errno));
                break;
            case OP_INVALIDATE_SLOT:
                rc = op_invalidate_slot(&fs, it->slot);
                if (rc != 0) fprintf(stdout, "failed:  invalidate-slot reason=%s\n", strerror(errno));
                break;
            case OP_INJECT_ORPHAN:
                rc = op_inject_orphan(&fs);
                if (rc != 0) fprintf(stdout, "failed:  inject-orphan reason=%s\n", strerror(errno));
                break;
            case OP_TEAR_DIRLOG:
                rc = op_tear_dirlog(&fs, it->num);
                if (rc != 0) fprintf(stdout, "failed:  tear-dirlog reason=%s\n", strerror(errno));
                break;
            case OP_TORN_TXN:
                rc = op_torn_txn(&fs);
                if (rc != 0) fprintf(stdout, "failed:  torn-txn reason=%s\n", strerror(errno));
                break;
        }
        if (rc == 0) applied++;
        else failed++;
    }

    (void)fsync(fs.fd);
    s64_fs_close(&fs);

    printf("slim64fs_debug: %s\n", o.image);
    printf("applied: %zu  failed: %zu\n", applied, failed);
    return (failed == 0) ? 0 : 1;
}
