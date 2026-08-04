// SPDX-License-Identifier: MIT
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "s64_crc32c.h"
#include "s64_dirlog.h"
#include "s64_disk.h"
#include "s64_extent_map.h"
#include "s64_fs.h"
#include "s64_txn.h"

#define S64_DIRLOG_BLOCK_HDR_SIZE 16u
#define S64_DIRLOG_REC_HDR_SIZE 44u

typedef struct {
    int superblock;
    int commits;
    int txn;
    int inode_one;
    uint64_t inode_no;
    int inodes;
    int extents;
    uint64_t extents_ino;
    int dirlog;
    uint64_t dirlog_ino;
    int block;
    uint64_t block_no;
    int bitmap;
    int bitmap_full;
    int all;
    const char *image;
} dump_opts;

static int s64_pread_all(int fd, void *buf, size_t len, off_t off) {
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

static void usage(const char *argv0) {
    fprintf(stderr,
            "Usage: %s [--superblock] [--commits] [--txn] [--inode N]\n"
            "              [--inodes] [--extents N] [--dirlog N]\n"
            "              [--block N] [--bitmap] [--bitmap-full] [--all] <image>\n",
            argv0);
}

static int parse_u64(const char *s, uint64_t *out) {
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || !end || *end != '\0') return -1;
    *out = (uint64_t)v;
    return 0;
}

static int parse_args(int argc, char **argv, dump_opts *o) {
    memset(o, 0, sizeof(*o));
    int i = 1;
    while (i < argc) {
        const char *a = argv[i];
        if (strcmp(a, "--superblock") == 0) {
            o->superblock = 1;
        } else if (strcmp(a, "--commits") == 0) {
            o->commits = 1;
        } else if (strcmp(a, "--txn") == 0) {
            o->txn = 1;
        } else if (strcmp(a, "--inodes") == 0) {
            o->inodes = 1;
        } else if (strcmp(a, "--bitmap") == 0) {
            o->bitmap = 1;
        } else if (strcmp(a, "--bitmap-full") == 0) {
            o->bitmap_full = 1;
        } else if (strcmp(a, "--all") == 0) {
            o->all = 1;
        } else if (strcmp(a, "--inode") == 0 || strcmp(a, "--extents") == 0 ||
                   strcmp(a, "--dirlog") == 0 || strcmp(a, "--block") == 0) {
            if (i + 1 >= argc) return -1;
            uint64_t v = 0;
            if (parse_u64(argv[i + 1], &v) != 0) return -1;
            if (strcmp(a, "--inode") == 0) {
                o->inode_one = 1;
                o->inode_no = v;
            } else if (strcmp(a, "--extents") == 0) {
                o->extents = 1;
                o->extents_ino = v;
            } else if (strcmp(a, "--dirlog") == 0) {
                o->dirlog = 1;
                o->dirlog_ino = v;
            } else {
                o->block = 1;
                o->block_no = v;
            }
            i++;
        } else if (a[0] == '-') {
            return -1;
        } else {
            if (o->image != NULL) return -1;
            o->image = a;
        }
        i++;
    }

    if (!o->image) return -1;
    if (!o->superblock && !o->commits && !o->txn && !o->inode_one && !o->inodes &&
        !o->extents && !o->dirlog && !o->block && !o->bitmap && !o->bitmap_full && !o->all) {
        o->all = 1;
    }
    return 0;
}

static const char *inode_type_str(uint16_t mode) {
    if (S_ISDIR(mode)) return "directory";
    if (S_ISREG(mode)) return "regular";
    if (S_ISLNK(mode)) return "symlink";
    return "unknown";
}

static uint64_t sb_commit_block_a(const s64_super *sb) {
    return sb->inode_table_start + sb->inode_table_blocks;
}

static uint64_t sb_commit_block_b(const s64_super *sb) {
    return s64_le64_get(sb->reserved + 0);
}

static uint64_t sb_txn_block(const s64_super *sb) {
    uint64_t b = sb_commit_block_b(sb);
    return (b == 0) ? 0 : (b + 1u);
}

static uint32_t commit_crc_calc(const s64_commit *in) {
    s64_commit tmp = *in;
    tmp.commit_crc32c = 0;
    return s64_crc32c(0, &tmp, sizeof(tmp));
}

static void dump_superblock(const s64_fs *fs) {
    const s64_super *sb = &fs->sb;
    printf("[superblock]\n");
    printf("  magic=0x%016" PRIx64 " version=0x%08x block_size=%u\n",
           sb->magic, sb->version, sb->block_size);
    printf("  total_blocks=%" PRIu64 " root_ino=%" PRIu64 " generation=%u\n",
           sb->total_blocks, sb->root_ino, sb->generation);
    printf("  bitmap=%" PRIu64 "..%" PRIu64 " inode_table=%" PRIu64 "..%" PRIu64 "\n",
           sb->bitmap_start, sb->bitmap_start + sb->bitmap_blocks - 1u,
           sb->inode_table_start, sb->inode_table_start + sb->inode_table_blocks - 1u);
    printf("  commit_a=%" PRIu64 " commit_b=%" PRIu64 " txn=%" PRIu64 "\n",
           sb_commit_block_a(sb), sb_commit_block_b(sb), sb_txn_block(sb));
    printf("  alloc_start=%" PRIu64 " alloc_len=%" PRIu64 "\n", sb->alloc_start, sb->alloc_len);
    printf("  shadow_bitmap_start=%" PRIu64 " shadow_inode_start=%" PRIu64 "\n",
           sb->shadow_bitmap_start, sb->shadow_inode_start);
}

static int dump_commits(const s64_fs *fs) {
    uint64_t a = sb_commit_block_a(&fs->sb);
    uint64_t b = sb_commit_block_b(&fs->sb);
    if (b == 0) b = a;

    uint8_t raw[S64_BLOCK_SIZE];
    printf("[commits]\n");
    for (int i = 0; i < 2; ++i) {
        uint64_t blk = (i == 0) ? a : b;
        char slot = (i == 0) ? 'A' : 'B';
        if (s64_pread_all(fs->fd, raw, sizeof(raw), (off_t)(blk * (uint64_t)S64_BLOCK_SIZE)) != 0) {
            printf("  slot %c block=%" PRIu64 " read_error=%s\n", slot, blk, strerror(errno));
            continue;
        }
        s64_commit c;
        if (s64_commit_decode(&c, raw) != 0) {
            printf("  slot %c block=%" PRIu64 " decode=invalid\n", slot, blk);
            continue;
        }
        uint32_t calc = commit_crc_calc(&c);
        const char *ok = (calc == c.commit_crc32c) ? "valid" : "bad";
        printf("  slot %c block=%" PRIu64 " magic=0x%016" PRIx64 " gen=%u crc=%s\n",
               slot, blk, c.magic, c.generation, ok);
        printf("    bitmap_crc=0x%08x inode_crc=0x%08x shadow_bitmap_crc=0x%08x shadow_inode_crc=0x%08x\n",
               c.bitmap_crc32c, c.inode_crc32c, c.shadow_bitmap_crc32c, c.shadow_inode_crc32c);
    }
    return 0;
}

static int dump_txn(const s64_fs *fs) {
    uint64_t t = sb_txn_block(&fs->sb);
    printf("[txn]\n");
    if (t == 0) {
        printf("  txn block unavailable (legacy single-slot layout)\n");
        return 0;
    }
    uint8_t raw[S64_BLOCK_SIZE];
    if (s64_pread_all(fs->fd, raw, sizeof(raw), (off_t)(t * (uint64_t)S64_BLOCK_SIZE)) != 0) {
        printf("  block=%" PRIu64 " read_error=%s\n", t, strerror(errno));
        return -1;
    }
    s64_txn_header h;
    s64_txn_class c = s64_txn_classify(raw, &h);
    const char *name = "INVALID";
    if (c == S64_TXN_CLASS_ZERO) name = "ZERO";
    else if (c == S64_TXN_CLASS_PENDING) name = "PENDING";
    else if (c == S64_TXN_CLASS_COMMITTED) name = "COMMITTED";
    printf("  block=%" PRIu64 " class=%s\n", t, name);
    if (c == S64_TXN_CLASS_PENDING || c == S64_TXN_CLASS_COMMITTED) {
        printf("  txn_id=%" PRIu64 " parent_gen=%" PRIu64 " kind=%u state=%u crc=0x%08x\n",
               h.txn_id, h.parent_checkpoint_gen, h.kind, h.state, h.crc32c);
    }
    return 0;
}

static void dump_inode_line(uint64_t ino, const s64_disk_inode *din) {
    printf("  ino=%" PRIu64 " type=%s mode=0%o links=%u size=%" PRIu64 " first_block=%" PRIu64 "\n",
           ino, inode_type_str(din->mode), din->mode, din->links, din->size, din->first_block);
}

static int dump_inode(const s64_fs *fs, uint64_t ino) {
    printf("[inode]\n");
    if (ino == 0 || ino > fs->sb.inode_count) {
        printf("  invalid inode: %" PRIu64 "\n", ino);
        return -1;
    }
    s64_disk_inode din;
    if (s64_fs_read_inode(fs, ino, &din) != 0) {
        printf("  read_error inode=%" PRIu64 ": %s\n", ino, strerror(errno));
        return -1;
    }
    printf("  inode: %" PRIu64 "\n", ino);
    dump_inode_line(ino, &din);
    return 0;
}

static int dump_inodes(const s64_fs *fs) {
    printf("[inodes]\n");
    for (uint64_t ino = 1; ino <= fs->sb.inode_count; ++ino) {
        s64_disk_inode din;
        if (s64_fs_read_inode(fs, ino, &din) != 0) {
            printf("  ino=%" PRIu64 " read_error=%s\n", ino, strerror(errno));
            continue;
        }
        if (din.mode == 0) continue;
        dump_inode_line(ino, &din);
    }
    return 0;
}

static int dump_extents(const s64_fs *fs, uint64_t ino) {
    printf("[extents]\n");
    if (ino == 0 || ino > fs->sb.inode_count) {
        printf("  invalid inode: %" PRIu64 "\n", ino);
        return -1;
    }
    s64_disk_inode din;
    if (s64_fs_read_inode(fs, ino, &din) != 0) {
        printf("  read_error inode=%" PRIu64 ": %s\n", ino, strerror(errno));
        return -1;
    }
    s64_extent_rec rec[S64_EXT_TOTAL_MAX];
    uint16_t count = 0;
    uint64_t overflow = 0;
    if (s64_extent_map_decode(fs, &din, rec, &count, &overflow) != 0) {
        printf("  inode=%" PRIu64 " extent decode error: %s\n", ino, strerror(errno));
        return -1;
    }
    printf("  inode=%" PRIu64 " count=%u overflow_block=%" PRIu64 "\n", ino, count, overflow);
    if (overflow != 0) {
        uint64_t steps = 0;
        uint64_t blockno = overflow;
        while (blockno != 0 && steps++ < fs->sb.inode_count) {
            printf("  overflow_step=%" PRIu64 " block=%" PRIu64 "\n", steps, blockno);
            break;
        }
        if (blockno != 0 && steps >= fs->sb.inode_count) {
            printf("  extent overflow chain exceeded safe bound -- possible cycle\n");
        }
    }
    for (uint16_t i = 0; i < count; ++i) {
        uint64_t end = rec[i].start + rec[i].len - 1u;
        printf("    [%" PRIu64 "-%" PRIu64 "]\n", rec[i].start, end);
    }
    return 0;
}

static const char *dump_dirop_name(uint32_t op) {
    switch (op) {
        case S64_DIROP_CREATE: return "CREATE";
        case S64_DIROP_DELETE: return "DELETE";
        case S64_DIROP_RENAME_FROM: return "RENAME_FROM";
        case S64_DIROP_RENAME_TO: return "RENAME_TO";
        default: return "UNKNOWN";
    }
}

static int dump_dirlog_iterate(const s64_fs *fs, uint64_t ino) {
    printf("[dirlog]\n");
    if (ino == 0 || ino > fs->sb.inode_count) {
        printf("  invalid inode: %" PRIu64 "\n", ino);
        return -1;
    }

    s64_disk_inode din;
    if (s64_fs_read_inode(fs, ino, &din) != 0) {
        printf("  read_error inode=%" PRIu64 ": %s\n", ino, strerror(errno));
        return -1;
    }
    if (!S_ISDIR(din.mode)) {
        printf("  inode=%" PRIu64 " is not a directory\n", ino);
        return -1;
    }

    uint64_t head = s64_le64_get(din.reserved + 0);
    if (head == 0) {
        printf("  inode=%" PRIu64 " dirlog: none\n", ino);
        return 0;
    }

    uint64_t steps = 0;
    uint64_t blockno = head;
    uint64_t max_seq = 0;
    uint64_t rec_count = 0;
    uint8_t blk[S64_BLOCK_DATA_SIZE];

    while (blockno != 0 && steps++ < fs->sb.inode_count) {
        if (s64_fs_read_data_block(fs, blockno, blk, sizeof(blk)) != 0) {
            printf("  block=%" PRIu64 " read_error=%s\n", blockno, strerror(errno));
            break;
        }
        uint64_t next = s64_le64_get(blk + 0);
        uint16_t used = s64_le16_get(blk + 8);
        if ((size_t)S64_DIRLOG_BLOCK_HDR_SIZE + (size_t)used > S64_BLOCK_DATA_SIZE) {
            printf("  block=%" PRIu64 " invalid used field=%u\n", blockno, used);
            break;
        }

        size_t off = S64_DIRLOG_BLOCK_HDR_SIZE;
        size_t lim = S64_DIRLOG_BLOCK_HDR_SIZE + (size_t)used;
        while (off < lim) {
            size_t remaining = lim - off;

            if (remaining < 8u) {
                printf("  block=%" PRIu64 " offset=%zu short magic prefix\n", blockno, off);
                break;
            }
            uint64_t magic = s64_le64_get(blk + off + 0);
            if (magic != S64_DIRLOG_MAGIC) {
                printf("  block=%" PRIu64 " offset=%zu bad record magic\n", blockno, off);
                break;
            }

            if (remaining < S64_DIRLOG_REC_HDR_SIZE) {
                printf("  block=%" PRIu64 " offset=%zu short record header\n", blockno, off);
                break;
            }

            uint16_t name_len = s64_le16_get(blk + off + 36);
            if (name_len > S64_NAME_MAX) {
                printf("  block=%" PRIu64 " offset=%zu invalid name_len=%u\n", blockno, off, name_len);
                break;
            }

            size_t rec_len = S64_DIRLOG_REC_HDR_SIZE + (size_t)name_len;
            if (remaining < rec_len) {
                printf("  block=%" PRIu64 " offset=%zu truncated record need=%zu have=%zu\n",
                       blockno, off, rec_len, remaining);
                break;
            }

            uint64_t seq = s64_le64_get(blk + off + 8);
            uint64_t parent_ino = s64_le64_get(blk + off + 16);
            uint64_t child_ino = s64_le64_get(blk + off + 24);
            uint32_t op = s64_le32_get(blk + off + 32);
            uint16_t flags = s64_le16_get(blk + off + 38);
            uint32_t crc = s64_le32_get(blk + off + 40);
            const char *name = (const char *)(blk + off + S64_DIRLOG_REC_HDR_SIZE);

            printf("  rec seq=%" PRIu64 " parent=%" PRIu64 " child=%" PRIu64
                   " op=%s flags=0x%04x name_len=%u crc=0x%08x name=\"",
                   seq, parent_ino, child_ino, dump_dirop_name(op), flags, name_len, crc);
            for (uint16_t i = 0; i < name_len; ++i) {
                unsigned char ch = (unsigned char)name[i];
                putchar(isprint(ch) ? (int)ch : '.');
            }
            printf("\"\n");

            if (seq > max_seq) max_seq = seq;
            rec_count++;
            off += rec_len;
        }

        blockno = next;
    }

    if (blockno != 0) {
        printf("  dirlog chain exceeded safe bound -- possible cycle\n");
    }
    printf("  records=%" PRIu64 " max_seq=%" PRIu64 "\n", rec_count, max_seq);
    return 0;
}

/* dump_block — treats target block as untrusted raw bytes.
 * CRC/magic/type decoding is best-effort and bounds-checked before access.
 * Never dereference structure fields without first validating block length.
 * A corrupted image MUST NOT crash this function. */
static int dump_block(const s64_fs *fs, uint64_t blockno) {
    printf("[block]\n");
    uint8_t raw[S64_BLOCK_SIZE];
    if (s64_pread_all(fs->fd, raw, sizeof(raw), (off_t)(blockno * (uint64_t)S64_BLOCK_SIZE)) != 0) {
        printf("  block=%" PRIu64 " read_error=%s\n", blockno, strerror(errno));
        return -1;
    }
    uint32_t crc = s64_crc32c(0, raw, sizeof(raw));
    printf("  block=%" PRIu64 " raw_crc32c=0x%08x\n", blockno, crc);

    size_t n = 64u;
    for (size_t i = 0; i < n; i += 16u) {
        printf("  %04zx  ", i);
        for (size_t j = 0; j < 16u; ++j) {
            printf("%02x ", raw[i + j]);
        }
        printf(" ");
        for (size_t j = 0; j < 16u; ++j) {
            unsigned char ch = raw[i + j];
            putchar(isprint(ch) ? (int)ch : '.');
        }
        printf("\n");
    }
    return 0;
}

static int dump_bitmap(const s64_fs *fs, int full) {
    printf(full ? "[bitmap-full]\n" : "[bitmap]\n");
    size_t len = (size_t)fs->sb.bitmap_blocks * S64_BLOCK_SIZE;
    uint8_t *bm = (uint8_t *)malloc(len);
    if (!bm) {
        printf("  alloc_error\n");
        return -1;
    }
    if (s64_pread_all(fs->fd, bm, len, (off_t)(fs->sb.bitmap_start * (uint64_t)S64_BLOCK_SIZE)) != 0) {
        printf("  read_error=%s\n", strerror(errno));
        free(bm);
        return -1;
    }

    uint64_t start = fs->sb.alloc_start;
    uint64_t end = fs->sb.alloc_start + fs->sb.alloc_len;
    if (end > fs->sb.total_blocks) end = fs->sb.total_blocks;

    uint64_t used = 0;
    for (uint64_t b = start; b < end; ++b) {
        int set = (bm[b / 8u] & (uint8_t)(1u << (b % 8u))) != 0;
        if (set) used++;
    }
    printf("  alloc_range=[%" PRIu64 ",%" PRIu64 ") used=%" PRIu64 " free=%" PRIu64 "\n",
           start, end, used, (end - start) - used);

    uint64_t run_start = UINT64_MAX;
    for (uint64_t b = start; b < end; ++b) {
        int set = (bm[b / 8u] & (uint8_t)(1u << (b % 8u))) != 0;
        if (set && run_start == UINT64_MAX) run_start = b;
        if ((!set || b + 1u == end) && run_start != UINT64_MAX) {
            uint64_t run_end = set && (b + 1u == end) ? b : (b - 1u);
            printf("  used_range=[%" PRIu64 "-%" PRIu64 "]\n", run_start, run_end);
            run_start = UINT64_MAX;
        }
    }

    if (full) {
        for (uint64_t b = start; b < end; ++b) {
            int set = (bm[b / 8u] & (uint8_t)(1u << (b % 8u))) != 0;
            printf("  block=%" PRIu64 " used=%d\n", b, set);
        }
    }

    free(bm);
    return 0;
}

int main(int argc, char **argv) {
    dump_opts o;
    if (parse_args(argc, argv, &o) != 0) {
        usage(argv[0]);
        return 2;
    }

    s64_fs fs;
    if (s64_fs_open_readonly(&fs, o.image) != 0) {
        perror("dump: open_readonly");
        return 2;
    }

    printf("slim64fs_dump: %s\n", o.image);

    if (o.all) {
        /* --all is operator overview, not forensic dump.
         * Hard exclusions:
         *   - no --bitmap-full (unbounded)
         *   - no payload data block reads
         *   - no dirlog chain walk longer than inode_count steps
         *   - hex output capped at 64 bytes per block
         * If the operator needs exhaustive output, they pass flags explicitly. */
        (void)dump_superblock(&fs);
        (void)dump_commits(&fs);
        (void)dump_txn(&fs);
        (void)dump_inodes(&fs);
        (void)dump_bitmap(&fs, 0);
    }

    if (o.superblock) (void)dump_superblock(&fs);
    if (o.commits) (void)dump_commits(&fs);
    if (o.txn) (void)dump_txn(&fs);
    if (o.inode_one) (void)dump_inode(&fs, o.inode_no);
    if (o.inodes) (void)dump_inodes(&fs);
    if (o.extents) (void)dump_extents(&fs, o.extents_ino);
    if (o.dirlog) (void)dump_dirlog_iterate(&fs, o.dirlog_ino);
    if (o.block) (void)dump_block(&fs, o.block_no);
    if (o.bitmap) (void)dump_bitmap(&fs, 0);
    if (o.bitmap_full) (void)dump_bitmap(&fs, 1);

    s64_fs_close(&fs);
    return 0;
}
