// SPDX-License-Identifier: MIT
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "s64_crc32c.h"
#include "s64_disk.h"
#include "s64_dirlog.h"
#include "s64_extent_map.h"
#include "s64_fs.h"
#include "s64_vfs.h"

extern int s64_dirent_validate_record(const uint8_t *block, size_t block_size, size_t offset,
                                      uint16_t reclen, uint16_t namelen, uint8_t type);

typedef enum {
    S64CHK_CLEAN = 0,
    S64CHK_WARNING = 1,
    S64CHK_UNREACHABLE = 2,
    S64CHK_CORRUPT = 3,
    S64CHK_UNRECOVERABLE = 4,
} s64chk_severity;

typedef struct {
    s64chk_severity severity;
    uint64_t ino;
    uint64_t blkno;
    const char *code;
    char message[256];
} s64chk_finding;

typedef struct {
    s64chk_finding *items;
    size_t len;
    size_t cap;
    int tool_failure;
} s64chk_findings;

typedef struct {
    int valid;
    int slot; /* 0=A,1=B */
    uint64_t blockno;
    s64_commit commit;
} s64chk_commit_slot;

typedef enum {
    REPAIR_BITMAP_LEAK = 1,
    REPAIR_ORPHAN = 2,
    REPAIR_DIRLOG_TAIL = 3,
} repair_kind;

typedef struct {
    repair_kind kind;
    uint64_t target;
    uint64_t aux;
    uint64_t aux2;
} repair_action;

typedef struct {
    repair_action *items;
    size_t len;
    size_t cap;
} repair_plan;

static int read_exact(int fd, void *buf, size_t n) {
    size_t done = 0;
    unsigned char *p = (unsigned char *)buf;
    while (done < n) {
        ssize_t r = read(fd, p + done, n - done);
        if (r <= 0) return -1;
        done += (size_t)r;
    }
    return 0;
}

static int pread_exact(int fd, void *buf, size_t n, off_t off) {
    unsigned char *p = (unsigned char *)buf;
    size_t done = 0;
    while (done < n) {
        ssize_t r = pread(fd, p + done, n - done, off + (off_t)done);
        if (r <= 0) return -1;
        done += (size_t)r;
    }
    return 0;
}

static const char *severity_label(s64chk_severity sev) {
    switch (sev) {
        case S64CHK_CLEAN: return "CLEAN";
        case S64CHK_WARNING: return "WARNING";
        case S64CHK_UNREACHABLE: return "UNREACHABLE";
        case S64CHK_CORRUPT: return "CORRUPT";
        case S64CHK_UNRECOVERABLE: return "UNRECOVERABLE";
        default: return "UNKNOWN";
    }
}

static int findings_push(s64chk_findings *f, s64chk_severity sev, uint64_t ino,
                         uint64_t blkno, const char *code, const char *msg) {
    if (f->len == f->cap) {
        size_t next = (f->cap == 0) ? 16u : f->cap * 2u;
        s64chk_finding *grown = (s64chk_finding *)realloc(f->items, next * sizeof(*grown));
        if (!grown) {
            return -1;
        }
        f->items = grown;
        f->cap = next;
    }
    f->items[f->len].severity = sev;
    f->items[f->len].ino = ino;
    f->items[f->len].blkno = blkno;
    f->items[f->len].code = code;
    snprintf(f->items[f->len].message, sizeof(f->items[f->len].message), "%s", msg);
    f->len++;
    return 0;
}

static int findings_pushf(s64chk_findings *f, s64chk_severity sev, uint64_t ino,
                          uint64_t blkno, const char *code, const char *fmt,
                          uint64_t a, uint64_t b) {
    char msg[256];
    snprintf(msg, sizeof(msg), fmt,
             (unsigned long long)a, (unsigned long long)b);
    return findings_push(f, sev, ino, blkno, code, msg);
}

static int severity_sort_key(s64chk_severity s) {
    switch (s) {
        case S64CHK_UNRECOVERABLE: return 4;
        case S64CHK_CORRUPT: return 3;
        case S64CHK_UNREACHABLE: return 2;
        case S64CHK_WARNING: return 1;
        case S64CHK_CLEAN: return 0;
        default: return -1;
    }
}

static int finding_cmp(const void *a_, const void *b_) {
    const s64chk_finding *a = (const s64chk_finding *)a_;
    const s64chk_finding *b = (const s64chk_finding *)b_;
    int sa = severity_sort_key(a->severity);
    int sb = severity_sort_key(b->severity);
    if (sa != sb) return (sb - sa);
    if (a->ino != b->ino) return (a->ino < b->ino) ? -1 : 1;
    if (a->blkno != b->blkno) return (a->blkno < b->blkno) ? -1 : 1;
    return strcmp(a->code, b->code);
}

static void findings_free(s64chk_findings *f) {
    free(f->items);
    f->items = NULL;
    f->len = 0;
    f->cap = 0;
}

static const char *repair_kind_label(repair_kind k) {
    switch (k) {
        case REPAIR_BITMAP_LEAK: return "REPAIR_BITMAP_LEAK";
        case REPAIR_ORPHAN: return "REPAIR_ORPHAN";
        case REPAIR_DIRLOG_TAIL: return "REPAIR_DIRLOG_TAIL";
        default: return "REPAIR_UNKNOWN";
    }
}

static int repair_plan_push(repair_plan *rp, repair_kind kind, uint64_t target, uint64_t aux, uint64_t aux2) {
    if (rp->len == rp->cap) {
        size_t next = (rp->cap == 0) ? 16u : rp->cap * 2u;
        repair_action *grown = (repair_action *)realloc(rp->items, next * sizeof(*grown));
        if (!grown) return -1;
        rp->items = grown;
        rp->cap = next;
    }
    rp->items[rp->len].kind = kind;
    rp->items[rp->len].target = target;
    rp->items[rp->len].aux = aux;
    rp->items[rp->len].aux2 = aux2;
    rp->len++;
    return 0;
}

static void repair_plan_free(repair_plan *rp) {
    free(rp->items);
    rp->items = NULL;
    rp->len = 0;
    rp->cap = 0;
}

static int repair_plan_reorder_by_kind_stable(repair_plan *rp) {
    if (rp->len == 0) return 0;
    repair_action *tmp = (repair_action *)malloc(rp->len * sizeof(*tmp));
    if (!tmp) return -1;
    size_t out = 0;
    for (size_t i = 0; i < rp->len; ++i) if (rp->items[i].kind == REPAIR_BITMAP_LEAK) tmp[out++] = rp->items[i];
    for (size_t i = 0; i < rp->len; ++i) if (rp->items[i].kind == REPAIR_ORPHAN) tmp[out++] = rp->items[i];
    for (size_t i = 0; i < rp->len; ++i) if (rp->items[i].kind == REPAIR_DIRLOG_TAIL) tmp[out++] = rp->items[i];
    memcpy(rp->items, tmp, rp->len * sizeof(*tmp));
    free(tmp);
    return 0;
}

static uint64_t sb_commit_block_a(const s64_super *sb) {
    return sb->inode_table_start + sb->inode_table_blocks;
}

static uint64_t sb_commit_block_b(const s64_super *sb) {
    return s64_le64_get(sb->reserved + 0);
}

static uint8_t sb_active_commit_slot_hint(const s64_super *sb) {
    return (uint8_t)(sb->reserved[8] & 1u);
}

static uint32_t commit_crc_calc(const s64_commit *in) {
    s64_commit tmp = *in;
    tmp.commit_crc32c = 0;
    return s64_crc32c(0, &tmp, sizeof(tmp));
}

static int read_super_from_fd(int fd, s64_super *sb, s64chk_findings *f) {
    uint8_t sb_disk[S64_DISK_SUPER_SIZE];
    if (lseek(fd, 0, SEEK_SET) < 0 || read_exact(fd, sb_disk, sizeof(sb_disk)) != 0) {
        perror("fsck: read superblock");
        f->tool_failure = 1;
        return -1;
    }
    if (s64_super_decode(sb, sb_disk) != 0) {
        (void)findings_push(f, S64CHK_CORRUPT, 0, 0, "BAD_SUPER_DECODE", "superblock decode error");
        return 0;
    }

    if (sb->magic != S64_SUPER_MAGIC) {
        (void)findings_pushf(f, S64CHK_CORRUPT, 0, 0, "BAD_SUPER_MAGIC",
                             "superblock magic mismatch: 0x%llx", sb->magic, 0);
    }
    if (sb->version != S64_SUPER_VERSION) {
        (void)findings_pushf(f, S64CHK_CORRUPT, 0, 0, "BAD_SUPER_VERSION",
                             "superblock version mismatch: 0x%llx", sb->version, 0);
    }
    if (sb->block_size != S64_BLOCK_SIZE) {
        (void)findings_pushf(f, S64CHK_CORRUPT, 0, 0, "BAD_SUPER_BLOCK_SIZE",
                             "superblock block_size mismatch: %llu", sb->block_size, 0);
    }
    if (sb->total_blocks == 0) {
        (void)findings_push(f, S64CHK_CORRUPT, 0, 0, "BAD_SUPER_TOTAL_BLOCKS", "superblock total_blocks is zero");
    }
    if (sb->root_ino == 0 || sb->root_ino > sb->inode_count) {
        (void)findings_pushf(f, S64CHK_CORRUPT, 0, 0, "BAD_SUPER_ROOT_INO",
                             "invalid root_ino=%llu", sb->root_ino, 0);
    }

    {
        uint64_t reserved_end = sb->shadow_inode_start + sb->inode_table_blocks;
        if (sb->alloc_start < reserved_end) {
            (void)findings_push(f, S64CHK_CORRUPT, 0, 0, "BAD_LAYOUT_OVERLAP", "alloc_start overlaps reserved region");
        }
        if (sb->alloc_start + sb->alloc_len > sb->total_blocks) {
            (void)findings_push(f, S64CHK_CORRUPT, 0, 0, "BAD_LAYOUT_RANGE", "alloc range exceeds total_blocks");
        }
    }

    {
        uint32_t stored_crc = sb->sb_crc32c;
        s64_super tmp = *sb;
        tmp.sb_crc32c = 0;
        uint8_t tmp_disk[S64_DISK_SUPER_SIZE];
        s64_super_encode(tmp_disk, &tmp);
        uint32_t calc_crc = s64_crc32c(0, tmp_disk, S64_DISK_SUPER_SIZE);
        if (stored_crc != calc_crc) {
            char msg[256];
            snprintf(msg, sizeof(msg),
                     "superblock CRC mismatch (stored=0x%08x calc=0x%08x)",
                     stored_crc, calc_crc);
            (void)findings_push(f, S64CHK_CORRUPT, 0, 0, "BAD_SUPER_CRC", msg);
        }
    }
    return 0;
}

static int load_commit_slot(int fd, uint64_t blockno, int slot, s64chk_commit_slot *out,
                            s64chk_findings *f) {
    uint8_t raw[S64_BLOCK_SIZE];
    memset(out, 0, sizeof(*out));
    out->slot = slot;
    out->blockno = blockno;

    if (pread_exact(fd, raw, S64_BLOCK_SIZE, (off_t)(blockno * (uint64_t)S64_BLOCK_SIZE)) != 0) {
        perror("fsck: read commit slot");
        f->tool_failure = 1;
        return -1;
    }

    s64_commit c;
    if (s64_commit_decode(&c, raw) != 0) {
        char msg[256];
        snprintf(msg, sizeof(msg), "commit slot %c decode error", slot == 0 ? 'A' : 'B');
        (void)findings_push(f, S64CHK_CORRUPT, 0, blockno, "BAD_COMMIT_DECODE", msg);
        return 0;
    }

    if (c.magic == 0) {
        char msg[256];
        snprintf(msg, sizeof(msg), "commit slot %c empty", slot == 0 ? 'A' : 'B');
        (void)findings_push(f, S64CHK_WARNING, 0, blockno, "EMPTY_COMMIT_SLOT", msg);
        return 0;
    }

    if (c.magic != S64_COMMIT_MAGIC || c.version != S64_SUPER_VERSION) {
        char msg[256];
        snprintf(msg, sizeof(msg), "commit slot %c magic/version invalid", slot == 0 ? 'A' : 'B');
        (void)findings_push(f, S64CHK_CORRUPT, 0, blockno, "BAD_COMMIT_HEADER", msg);
        return 0;
    }

    {
        uint32_t calc = commit_crc_calc(&c);
        if (calc != c.commit_crc32c) {
            char msg[256];
            snprintf(msg, sizeof(msg),
                     "commit slot %c CRC mismatch (stored=0x%08x calc=0x%08x)",
                     slot == 0 ? 'A' : 'B', c.commit_crc32c, calc);
            (void)findings_push(f, S64CHK_CORRUPT, 0, blockno, "BAD_COMMIT_CRC", msg);
            return 0;
        }
    }

    out->valid = 1;
    out->commit = c;
    return 0;
}

static int select_authoritative_commit(const s64_super *sb,
                                       const s64chk_commit_slot *a,
                                       const s64chk_commit_slot *b,
                                       const s64chk_commit_slot **chosen,
                                       s64chk_findings *f) {
    *chosen = NULL;
    if (a->valid && b->valid) {
        if (a->commit.generation > b->commit.generation) {
            *chosen = a;
        } else if (b->commit.generation > a->commit.generation) {
            *chosen = b;
        } else {
            uint8_t hint = sb_active_commit_slot_hint(sb);
            *chosen = (hint == 1u) ? b : a;
            if (hint > 1u) {
                (void)findings_push(f, S64CHK_WARNING, 0, 0, "BAD_COMMIT_HINT", "active commit slot hint out of range; defaulted to slot A");
                *chosen = a;
            }
        }
        return 0;
    }
    if (a->valid) {
        *chosen = a;
        (void)findings_push(f, S64CHK_WARNING, 0, b->blockno, "COMMIT_SLOT_B_INVALID", "commit slot B unusable; using slot A");
        return 0;
    }
    if (b->valid) {
        *chosen = b;
        (void)findings_push(f, S64CHK_WARNING, 0, a->blockno, "COMMIT_SLOT_A_INVALID", "commit slot A unusable; using slot B");
        return 0;
    }
    (void)findings_push(f, S64CHK_CORRUPT, 0, 0, "NO_VALID_COMMIT", "no valid commit slot found");
    return 0;
}

static int verify_metadata_crc_coherence(int fd, const s64_super *sb,
                                         const s64chk_commit_slot *chosen,
                                         s64chk_findings *f) {
    if (!chosen) return 0;

    if (chosen->commit.generation != sb->generation) {
        char msg[256];
        snprintf(msg, sizeof(msg), "generation mismatch (super=%u commit=%u)",
                 (unsigned)sb->generation, (unsigned)chosen->commit.generation);
        (void)findings_push(f, S64CHK_CORRUPT, 0, chosen->blockno, "GEN_MISMATCH", msg);
    }

    {
        size_t bitmap_len = (size_t)sb->bitmap_blocks * S64_BLOCK_SIZE;
        uint8_t *bitmap = (uint8_t *)malloc(bitmap_len);
        if (!bitmap) {
            f->tool_failure = 1;
            return -1;
        }
        if (pread_exact(fd, bitmap, bitmap_len, (off_t)(sb->bitmap_start * (uint64_t)S64_BLOCK_SIZE)) != 0) {
            perror("fsck: read bitmap");
            free(bitmap);
            f->tool_failure = 1;
            return -1;
        }
        uint32_t calc = s64_crc32c(0, bitmap, bitmap_len);
        free(bitmap);
        if (calc != chosen->commit.bitmap_crc32c) {
            char msg[256];
            snprintf(msg, sizeof(msg), "bitmap CRC mismatch (stored=0x%08x calc=0x%08x)",
                     chosen->commit.bitmap_crc32c, calc);
            (void)findings_push(f, S64CHK_CORRUPT, 0, sb->bitmap_start, "BAD_BITMAP_CRC", msg);
        }
    }

    {
        size_t inode_len = (size_t)sb->inode_table_blocks * S64_BLOCK_SIZE;
        uint8_t *inode_tbl = (uint8_t *)malloc(inode_len);
        if (!inode_tbl) {
            f->tool_failure = 1;
            return -1;
        }
        if (pread_exact(fd, inode_tbl, inode_len,
                        (off_t)(sb->inode_table_start * (uint64_t)S64_BLOCK_SIZE)) != 0) {
            perror("fsck: read inode table");
            free(inode_tbl);
            f->tool_failure = 1;
            return -1;
        }
        uint32_t calc = s64_crc32c(0, inode_tbl, inode_len);
        free(inode_tbl);
        if (calc != chosen->commit.inode_crc32c) {
            char msg[256];
            snprintf(msg, sizeof(msg), "inode table CRC mismatch (stored=0x%08x calc=0x%08x)",
                     chosen->commit.inode_crc32c, calc);
            (void)findings_push(f, S64CHK_CORRUPT, 0, sb->inode_table_start, "BAD_INODE_TABLE_CRC", msg);
        }
    }

    return 0;
}

static __attribute__((unused)) int run_verify_mode(const char *path, s64chk_findings *f) {
    /*
     * --verify mode is metadata-only, read-only.
     * It MUST NOT:
     * - replay dirlog
     * - rebuild namespace
     * - restore shadow
     * - traverse file payload blocks
     * - trigger recovery classification side-effects
     */
    s64_fs fs;
    if (s64_fs_open_readonly(&fs, path) != 0) {
        perror("fsck: open");
        f->tool_failure = 1;
        return -1;
    }

    s64_super sb;
    if (read_super_from_fd(fs.fd, &sb, f) != 0) {
        s64_fs_close(&fs);
        return -1;
    }

    uint64_t block_a = sb_commit_block_a(&sb);
    uint64_t block_b = sb_commit_block_b(&sb);
    if (block_b == 0) {
        block_b = block_a;
    }

    s64chk_commit_slot slot_a;
    s64chk_commit_slot slot_b;
    if (load_commit_slot(fs.fd, block_a, 0, &slot_a, f) != 0 ||
        load_commit_slot(fs.fd, block_b, 1, &slot_b, f) != 0) {
        s64_fs_close(&fs);
        return -1;
    }

    const s64chk_commit_slot *chosen = NULL;
    (void)select_authoritative_commit(&sb, &slot_a, &slot_b, &chosen, f);

    if (verify_metadata_crc_coherence(fs.fd, &sb, chosen, f) != 0) {
        s64_fs_close(&fs);
        return -1;
    }

    s64_fs_close(&fs);
    return 0;
}

static void mark_inode_blocks_reachable(const s64_extent_rec *rec, uint16_t rec_count,
                                        uint8_t *reachable, uint64_t total_blocks) {
    for (uint16_t i = 0; i < rec_count; ++i) {
        uint64_t start = rec[i].start;
        uint64_t len = rec[i].len;
        for (uint64_t j = 0; j < len; ++j) {
            uint64_t b = start + j;
            if (b < total_blocks) reachable[b] = 1u;
        }
    }
}

static int check_dir_block(s64_fs *fs, const s64_disk_inode *din, uint64_t ino,
                           uint64_t *refs, uint64_t inode_count, s64chk_findings *f) {
    if (din->first_block >= fs->sb.total_blocks) {
        (void)findings_pushf(f, S64CHK_CORRUPT, ino, din->first_block, "BAD_DIR_BLOCK_RANGE",
                             "directory first block out of range: %llu", din->first_block, 0);
        return 0;
    }

    uint64_t blocks = (din->size + S64_BLOCK_DATA_SIZE - 1u) / S64_BLOCK_DATA_SIZE;
    if (blocks == 0) blocks = 1;
    if (din->first_block + blocks > fs->sb.total_blocks) {
        (void)findings_pushf(f, S64CHK_CORRUPT, ino, din->first_block, "BAD_DIR_RANGE",
                             "directory range out of bounds: first=%llu blocks=%llu",
                             din->first_block, blocks);
        return 0;
    }

    uint8_t blk[S64_BLOCK_DATA_SIZE];
    uint64_t remaining = din->size;
    for (uint64_t bi = 0; bi < blocks; ++bi) {
        uint64_t blkno = din->first_block + bi;
        if (s64_fs_read_data_block(fs, blkno, blk, S64_BLOCK_DATA_SIZE) != 0) {
            (void)findings_push(f, S64CHK_UNRECOVERABLE, ino, blkno,
                                "DIR_DATA_CRC_OR_IO",
                                "failed reading directory data block (CRC or I/O error)");
            continue;
        }

        size_t off = 0;
        size_t limit = remaining > S64_BLOCK_DATA_SIZE ? S64_BLOCK_DATA_SIZE : (size_t)remaining;
        while (off + S64_DIRENT_HDR_SIZE <= limit) {
            uint64_t de_ino = 0;
            uint16_t de_reclen = 0;
            uint8_t de_namelen = 0;
            uint8_t de_type = 0;
            if (s64_dirent_header_decode(blk + off, limit - off, &de_ino, &de_reclen, &de_namelen, &de_type) != 0) {
                (void)findings_pushf(f, S64CHK_CORRUPT, ino, blkno, "BAD_DIRENT_HEADER",
                                     "invalid dirent header at offset %llu", (uint64_t)off, 0);
                break;
            }
            if (s64_dirent_validate_record(blk, limit, off, de_reclen, (uint16_t)de_namelen, de_type) != 0) {
                (void)findings_pushf(f, S64CHK_CORRUPT, ino, blkno, "BAD_DIRENT_RANGE",
                                     "dirent offset out of range at %llu", (uint64_t)off, 0);
                break;
            }
            if (de_ino == 0 || de_ino > inode_count) {
                (void)findings_pushf(f, S64CHK_CORRUPT, ino, blkno, "BAD_DIRENT_INO",
                                     "dirent inode out of range: %llu", de_ino, 0);
                break;
            }

            char de_name[S64_NAME_MAX + 1u];
            memcpy(de_name, blk + off + S64_DIRENT_HDR_SIZE, de_namelen);
            de_name[de_namelen] = '\0';
            if (!(de_namelen == 1 && de_name[0] == '.') &&
                !(de_namelen == 2 && de_name[0] == '.' && de_name[1] == '.')) {
                refs[de_ino]++;
            }
            off += de_reclen;
        }

        if (off != limit) {
            (void)findings_push(f, S64CHK_CORRUPT, ino, blkno,
                                "BAD_DIRENT_TAIL", "directory block has truncated/trailing bytes");
        }
        if (remaining <= S64_BLOCK_DATA_SIZE) break;
        remaining -= S64_BLOCK_DATA_SIZE;
    }
    return 0;
}

static int run_full_scan_mode(const char *path, s64chk_findings *f) {
    s64_fs fs;
    if (s64_fs_open_readonly(&fs, path) != 0) {
        perror("fsck: open");
        f->tool_failure = 1;
        return -1;
    }

    (void)s64_fs_validate(&fs);

    {
        s64_super sb;
        if (read_super_from_fd(fs.fd, &sb, f) != 0) {
            s64_fs_close(&fs);
            return -1;
        }
        uint64_t block_a = sb_commit_block_a(&sb);
        uint64_t block_b = sb_commit_block_b(&sb);
        if (block_b == 0) {
            (void)findings_push(f, S64CHK_WARNING, 0, block_a,
                                "LEGACY_SINGLE_COMMIT_SLOT",
                                "superblock has no commit slot B; treating slot A as authoritative");
            block_b = block_a;
        }
        s64chk_commit_slot slot_a;
        s64chk_commit_slot slot_b;
        if (load_commit_slot(fs.fd, block_a, 0, &slot_a, f) != 0 ||
            load_commit_slot(fs.fd, block_b, 1, &slot_b, f) != 0) {
            s64_fs_close(&fs);
            return -1;
        }
        {
            const s64chk_commit_slot *chosen = NULL;
            (void)select_authoritative_commit(&sb, &slot_a, &slot_b, &chosen, f);
            if (verify_metadata_crc_coherence(fs.fd, &sb, chosen, f) != 0) {
                s64_fs_close(&fs);
                return -1;
            }
        }
    }

    uint64_t inode_count = fs.sb.inode_count;
    uint64_t total_blocks = fs.sb.total_blocks;

    uint64_t *refs = (uint64_t *)calloc((size_t)inode_count + 1u, sizeof(uint64_t));
    uint8_t *reachable = (uint8_t *)calloc((size_t)total_blocks, 1u);
    uint8_t *allocated = (uint8_t *)calloc((size_t)total_blocks, 1u);
    if (!refs || !reachable || !allocated) {
        perror("fsck: alloc");
        f->tool_failure = 1;
        free(refs);
        free(reachable);
        free(allocated);
        s64_fs_close(&fs);
        return -1;
    }
    refs[fs.sb.root_ino] = 0;

    for (uint64_t ino = 1; ino <= inode_count; ++ino) {
        s64_disk_inode din;
        if (s64_fs_read_inode(&fs, ino, &din) != 0) {
            (void)findings_pushf(f, S64CHK_UNRECOVERABLE, ino, 0, "INODE_READ_FAIL",
                                 "failed reading inode %llu", ino, 0);
            continue;
        }
        if (din.mode == 0) continue;

        if (!S_ISDIR(din.mode) && !S_ISREG(din.mode) && !S_ISLNK(din.mode)) {
            (void)findings_pushf(f, S64CHK_CORRUPT, ino, 0, "BAD_INODE_MODE",
                                 "unsupported inode mode 0%llo", (uint64_t)din.mode, 0);
            continue;
        }

        s64_extent_rec rec[S64_EXT_TOTAL_MAX];
        uint16_t rec_count = 0;
        uint64_t overflow_block = 0;
        if (s64_extent_map_decode(&fs, &din, rec, &rec_count, &overflow_block) != 0) {
            (void)findings_push(f, S64CHK_CORRUPT, ino, din.first_block,
                                "BAD_EXTENT_MAP", "failed to decode inode extent map");
            continue;
        }
        if (overflow_block != 0 && overflow_block < total_blocks) {
            allocated[overflow_block] = 1u;
            reachable[overflow_block] = 1u;
        }

        for (uint16_t ri = 0; ri < rec_count; ++ri) {
            if (rec[ri].len == 0) {
                (void)findings_push(f, S64CHK_CORRUPT, ino, rec[ri].start,
                                    "BAD_EXTENT_LEN", "zero-length extent in map");
                continue;
            }
            if (rec[ri].start >= total_blocks || rec[ri].start + rec[ri].len > total_blocks) {
                (void)findings_pushf(f, S64CHK_CORRUPT, ino, rec[ri].start, "BAD_EXTENT_RANGE",
                                     "extent out of range start=%llu len=%llu",
                                     rec[ri].start, rec[ri].len);
                continue;
            }
            for (uint64_t j = 0; j < rec[ri].len; ++j) {
                uint64_t b = rec[ri].start + j;
                allocated[b] = 1u;
            }
        }

        if (S_ISDIR(din.mode)) {
            (void)check_dir_block(&fs, &din, ino, refs, inode_count, f);
        } else {
            uint8_t tmp[S64_BLOCK_DATA_SIZE];
            for (uint16_t ri = 0; ri < rec_count; ++ri) {
                if (rec[ri].start >= total_blocks || rec[ri].len == 0 ||
                    rec[ri].start + rec[ri].len > total_blocks) {
                    continue;
                }
                for (uint64_t j = 0; j < rec[ri].len; ++j) {
                    uint64_t b = rec[ri].start + j;
                    if (s64_fs_read_data_block(&fs, b, tmp, sizeof(tmp)) != 0) {
                        (void)findings_push(f, S64CHK_UNRECOVERABLE, ino, b,
                                            "DATA_CRC_OR_IO",
                                            "failed reading file data block (CRC or I/O error)");
                    }
                }
            }
        }

        mark_inode_blocks_reachable(rec, rec_count, reachable, total_blocks);
    }

    for (uint64_t ino = 1; ino <= inode_count; ++ino) {
        s64_disk_inode din;
        if (s64_fs_read_inode(&fs, ino, &din) != 0) {
            continue;
        }
        if (din.mode != 0 && refs[ino] == 0 && ino != fs.sb.root_ino) {
            (void)findings_push(f, S64CHK_UNREACHABLE, ino, din.first_block,
                                "ORPHAN_INODE", "inode allocated, not reachable from root");
        }
        if (din.mode == 0 && refs[ino] != 0) {
            (void)findings_push(f, S64CHK_CORRUPT, ino, 0,
                                "DIRENT_TO_FREE_INODE", "directory references free inode");
        }
    }

    {
        size_t bitmap_len = (size_t)fs.sb.bitmap_blocks * S64_BLOCK_SIZE;
        uint8_t *bitmap = (uint8_t *)malloc(bitmap_len);
        if (!bitmap) {
            f->tool_failure = 1;
            free(refs);
            free(reachable);
            free(allocated);
            s64_fs_close(&fs);
            return -1;
        }
        if (pread_exact(fs.fd, bitmap, bitmap_len,
                        (off_t)(fs.sb.bitmap_start * (uint64_t)S64_BLOCK_SIZE)) != 0) {
            perror("fsck: read bitmap");
            f->tool_failure = 1;
            free(bitmap);
            free(refs);
            free(reachable);
            free(allocated);
            s64_fs_close(&fs);
            return -1;
        }

        uint64_t alloc_start = fs.sb.alloc_start;
        uint64_t alloc_end = fs.sb.alloc_start + fs.sb.alloc_len;
        if (alloc_end > total_blocks) alloc_end = total_blocks;
        for (uint64_t b = alloc_start; b < alloc_end; ++b) {
            int bm_set = (bitmap[b / 8u] & (uint8_t)(1u << (b % 8u))) != 0;
            if (bm_set && !reachable[b] && !allocated[b]) {
                (void)findings_push(f, S64CHK_UNREACHABLE, 0, b,
                                    "UNREACHABLE_BLOCK", "allocated bitmap block not reachable");
            }
        }
        free(bitmap);
    }

    free(refs);
    free(reachable);
    free(allocated);
    s64_fs_close(&fs);
    return 0;
}

static int derive_exit_code(const s64chk_findings *f) {
    if (f->tool_failure) return 4;

    int has_warning = 0;
    int has_unreachable = 0;
    int has_corrupt = 0;

    for (size_t i = 0; i < f->len; ++i) {
        if (f->items[i].severity == S64CHK_WARNING) has_warning = 1;
        if (f->items[i].severity == S64CHK_UNREACHABLE) has_unreachable = 1;
        if (f->items[i].severity == S64CHK_CORRUPT ||
            f->items[i].severity == S64CHK_UNRECOVERABLE) {
            has_corrupt = 1;
        }
    }

    if (!has_warning && !has_unreachable && !has_corrupt) return 0;
    if (!has_corrupt && !has_unreachable && has_warning) return 1;
    if (has_corrupt && has_unreachable) return 3;
    return 2;
}

static const char *health_label(const s64chk_findings *f) {
    int has_warning = 0;
    int has_unreachable = 0;
    int has_corrupt = 0;

    for (size_t i = 0; i < f->len; ++i) {
        if (f->items[i].severity == S64CHK_WARNING) has_warning = 1;
        if (f->items[i].severity == S64CHK_UNREACHABLE) has_unreachable = 1;
        if (f->items[i].severity == S64CHK_CORRUPT ||
            f->items[i].severity == S64CHK_UNRECOVERABLE) {
            has_corrupt = 1;
        }
    }

    if (!has_warning && !has_unreachable && !has_corrupt) return "CLEAN";
    if (!has_corrupt && !has_unreachable && has_warning) return "WARNINGS";
    if (has_corrupt && has_unreachable) return "CORRUPT+UNREACHABLE";
    if (has_unreachable && !has_corrupt) return "UNREACHABLE DATA";
    return "CORRUPT";
}

static void print_report(const char *image, s64chk_findings *f) {
    size_t warnings = 0;
    size_t unreachable = 0;
    size_t corrupt = 0;

    if (f->len > 0) {
        qsort(f->items, f->len, sizeof(f->items[0]), finding_cmp);
    }

    for (size_t i = 0; i < f->len; ++i) {
        if (f->items[i].severity == S64CHK_WARNING) warnings++;
        if (f->items[i].severity == S64CHK_UNREACHABLE) unreachable++;
        if (f->items[i].severity == S64CHK_CORRUPT ||
            f->items[i].severity == S64CHK_UNRECOVERABLE) {
            corrupt++;
        }
    }

    printf("slim64fs_fsck: %s\n", image);
    printf("health: %s\n", health_label(f));
    printf("findings: %zu corrupt, %zu unreachable, %zu warnings\n", corrupt, unreachable, warnings);

    for (size_t i = 0; i < f->len; ++i) {
        printf("  [%-12s] ino=%" PRIu64 " blk=%" PRIu64 "  %-20s %s\n",
               severity_label(f->items[i].severity),
               f->items[i].ino,
               f->items[i].blkno,
               f->items[i].code,
               f->items[i].message);
    }
}

typedef struct {
    int do_dry_run;
    int do_repair;
    int do_force;
    const char *image;
} fsck_opts;

static void print_usage(const char *argv0) {
    fprintf(stderr, "Usage: %s <image> [--dry-run] [--repair] [--force]\n", argv0);
}

static int parse_opts(int argc, char **argv, fsck_opts *o) {
    memset(o, 0, sizeof(*o));
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--dry-run") == 0) {
            o->do_dry_run = 1;
        } else if (strcmp(argv[i], "--repair") == 0) {
            o->do_repair = 1;
        } else if (strcmp(argv[i], "--force") == 0) {
            o->do_force = 1;
        } else if (strcmp(argv[i], "--help") == 0) {
            return 1;
        } else if (argv[i][0] == '-') {
            return -1;
        } else if (!o->image) {
            o->image = argv[i];
        } else {
            return -1;
        }
    }
    if (!o->image) return -1;
    if (!o->do_dry_run && !o->do_repair) o->do_dry_run = 1;
    return 0;
}

static int finding_is_out_of_scope_corruption(const s64chk_finding *x) {
    if (x->severity != S64CHK_CORRUPT && x->severity != S64CHK_UNRECOVERABLE) return 0;
    if (strcmp(x->code, "BAD_BITMAP_CRC") == 0) return 0;
    if (strcmp(x->code, "UNREACHABLE_BLOCK") == 0) return 0;
    if (strcmp(x->code, "ORPHAN_INODE") == 0) return 0;
    return 1;
}

static int build_plan_from_findings(const s64chk_findings *f, repair_plan *rp, int *has_oos_corruption) {
    *has_oos_corruption = 0;
    for (size_t i = 0; i < f->len; ++i) {
        const s64chk_finding *x = &f->items[i];
        if (strcmp(x->code, "UNREACHABLE_BLOCK") == 0) {
            if (repair_plan_push(rp, REPAIR_BITMAP_LEAK, x->blkno, 0, 0) != 0) return -1;
        } else if (strcmp(x->code, "ORPHAN_INODE") == 0) {
            if (repair_plan_push(rp, REPAIR_ORPHAN, x->ino, 0, 0) != 0) return -1;
        } else if (finding_is_out_of_scope_corruption(x)) {
            *has_oos_corruption = 1;
        }
    }
    return 0;
}

static int scan_dirlog_torn_tails(const char *image, repair_plan *rp, s64chk_findings *f) {
    s64_fs fs;
    if (s64_fs_open_readonly(&fs, image) != 0) {
        perror("fsck: open_readonly");
        f->tool_failure = 1;
        return -1;
    }
    for (uint64_t ino = 1; ino <= fs.sb.inode_count; ++ino) {
        s64_disk_inode din;
        if (s64_fs_read_inode(&fs, ino, &din) != 0) continue;
        if (!S_ISDIR(din.mode)) continue;
        uint64_t blkno = s64_dirlog_head_get(&din);
        if (blkno == 0 || blkno >= fs.sb.total_blocks) continue;
        uint64_t steps = 0;

        while (blkno != 0 && blkno < fs.sb.total_blocks) {
            if (steps++ >= fs.sb.total_blocks) {
                (void)findings_push(f, S64CHK_WARNING, ino, blkno,
                                    "DIRLOG_CHAIN_CYCLE_GUARD",
                                    "dirlog traversal bounded by total_blocks; possible cycle");
                break;
            }
            uint8_t blk[S64_BLOCK_DATA_SIZE];
            if (s64_fs_read_data_block(&fs, blkno, blk, sizeof(blk)) != 0) break;
            uint64_t next = s64_le64_get(blk + 0);
            uint16_t used = s64_le16_get(blk + 8);
            if (used > (uint16_t)(S64_BLOCK_DATA_SIZE - 16u)) break;

            size_t off = 16u;
            size_t safe_used = 0;
            int torn = 0;
            while (off + 44u <= 16u + (size_t)used) {
                const uint8_t *rec = blk + off;
                uint64_t magic = s64_le64_get(rec + 0);
                uint16_t name_len = s64_le16_get(rec + 36);
                size_t reclen = 44u + (size_t)name_len;
                if (magic != S64_DIRLOG_MAGIC || off + reclen > 16u + (size_t)used) {
                    torn = 1;
                    break;
                }
                safe_used = off + reclen - 16u;
                off += reclen;
            }

            if (next == 0 && torn) {
                if (repair_plan_push(rp, REPAIR_DIRLOG_TAIL, ino, blkno, safe_used) != 0) {
                    s64_fs_close(&fs);
                    return -1;
                }
            }
            if (next == 0) break;
            blkno = next;
        }
    }
    s64_fs_close(&fs);
    return 0;
}

static void print_repair_plan(const repair_plan *rp) {
    size_t n1 = 0, n2 = 0, n3 = 0;
    for (size_t i = 0; i < rp->len; ++i) {
        const repair_action *a = &rp->items[i];
        if (a->kind == REPAIR_BITMAP_LEAK) n1++;
        if (a->kind == REPAIR_ORPHAN) n2++;
        if (a->kind == REPAIR_DIRLOG_TAIL) n3++;
        printf("repair[%zu] kind=%s target=%" PRIu64 " aux=%" PRIu64 " aux2=%" PRIu64 "\n",
               i, repair_kind_label(a->kind), a->target, a->aux, a->aux2);
    }
    printf("repair_counts: bitmap=%zu orphan=%zu dirlog_tail=%zu total=%zu\n", n1, n2, n3, rp->len);
}

static int safe_checkpoint(s64_fs *fs, s64_vfs *vfs, uint32_t *seq, repair_kind kind, size_t actions) {
    if (s64_vfs_flush_all_dirty_dirs(vfs, fs) != 0) return -1;
    if (s64_fs_checkpoint(fs) != 0) return -1;
    *seq += 1u;
    printf("checkpoint seq=%u committed [kind=%s actions=%zu]\n", *seq, repair_kind_label(kind), actions);
    return 0;
}

static int do_repair_bitmap(s64_fs *fs, const repair_plan *rp, size_t *n_done) {
    *n_done = 0;
    for (size_t i = 0; i < rp->len; ++i) {
        const repair_action *a = &rp->items[i];
        if (a->kind != REPAIR_BITMAP_LEAK) continue;
        if (s64_fs_free_block(fs, a->target) != 0) return -1;
        (*n_done)++;
    }
    return 0;
}

static int do_repair_orphan(s64_fs *fs, const repair_plan *rp, size_t *n_done) {
    *n_done = 0;
    for (size_t i = 0; i < rp->len; ++i) {
        const repair_action *a = &rp->items[i];
        s64_disk_inode din;
        uint64_t first_block = 0;
        uint64_t size = 0;
        if (a->kind != REPAIR_ORPHAN) continue;
        if (s64_fs_read_inode(fs, a->target, &din) == 0) {
            first_block = din.first_block;
            size = din.size;
        }
        /* Honest V6.2 semantics: without an inode relink primitive, do not fabricate files. */
        printf("orphan_manifest: ino=%" PRIu64 " first_block=%" PRIu64
               " size=%" PRIu64 " status=deferred reason=no_relink_primitive\n",
               a->target, first_block, size);
    }
    return 0;
}

static int do_repair_dirlog_tail(s64_fs *fs, const repair_plan *rp, size_t *n_done) {
    *n_done = 0;
    for (size_t i = 0; i < rp->len; ++i) {
        const repair_action *a = &rp->items[i];
        if (a->kind != REPAIR_DIRLOG_TAIL) continue;
        if (a->aux >= fs->sb.total_blocks) return -1;
        if (a->aux2 > (uint64_t)(S64_BLOCK_DATA_SIZE - 16u)) return -1;
        uint8_t blk[S64_BLOCK_DATA_SIZE];
        if (s64_fs_read_data_block(fs, a->aux, blk, sizeof(blk)) != 0) return -1;
        uint16_t used = (uint16_t)a->aux2;
        if ((size_t)used + 16u < S64_BLOCK_DATA_SIZE) {
            memset(blk + 16u + used, 0, S64_BLOCK_DATA_SIZE - (16u + (size_t)used));
        }
        s64_le16_put(blk + 8, used);
        if (s64_fs_write_data_block(fs, a->aux, blk, sizeof(blk)) != 0) return -1;
        (*n_done)++;
    }
    return 0;
}

int main(int argc, char **argv) {
    fsck_opts opts;
    int prc = parse_opts(argc, argv, &opts);
    if (prc == 1) {
        print_usage(argv[0]);
        return 0;
    }
    if (prc != 0) {
        print_usage(argv[0]);
        return 4;
    }

    s64chk_findings findings;
    repair_plan plan;
    int has_oos_corruption = 0;
    memset(&findings, 0, sizeof(findings));
    memset(&plan, 0, sizeof(plan));

    (void)run_full_scan_mode(opts.image, &findings);
    if (build_plan_from_findings(&findings, &plan, &has_oos_corruption) != 0 ||
        scan_dirlog_torn_tails(opts.image, &plan, &findings) != 0 ||
        repair_plan_reorder_by_kind_stable(&plan) != 0) {
        findings.tool_failure = 1;
    }

    print_report(opts.image, &findings);
    print_repair_plan(&plan);
    int scan_rc = derive_exit_code(&findings);
    if (scan_rc == 4) {
        repair_plan_free(&plan);
        findings_free(&findings);
        return 4;
    }
    if (opts.do_dry_run && !opts.do_repair) {
        repair_plan_free(&plan);
        findings_free(&findings);
        return scan_rc;
    }

    if (plan.len == 0) {
        repair_plan_free(&plan);
        findings_free(&findings);
        return 0;
    }

    if (has_oos_corruption && !opts.do_force) {
        fprintf(stderr, "fsck: refusing mutation due to out-of-scope corruption (use --force)\n");
        repair_plan_free(&plan);
        findings_free(&findings);
        return 4;
    }

    s64_fs fs;
    s64_vfs vfs;
    uint32_t seq = 0;
    memset(&fs, 0, sizeof(fs));
    memset(&vfs, 0, sizeof(vfs));
    if (s64_fs_open(&fs, opts.image) != 0 || s64_vfs_init(&vfs) != 0 || s64_vfs_load_from_fs(&vfs, &fs) != 0) {
        fprintf(stderr, "fsck: failed to open writable filesystem context\n");
        if (fs.fd > 0) s64_fs_close(&fs);
        repair_plan_free(&plan);
        findings_free(&findings);
        return 4;
    }

    size_t done = 0;
    if (do_repair_bitmap(&fs, &plan, &done) != 0 ||
        (done > 0 && safe_checkpoint(&fs, &vfs, &seq, REPAIR_BITMAP_LEAK, done) != 0)) {
        s64_vfs_destroy(&vfs);
        s64_fs_close(&fs);
        repair_plan_free(&plan);
        findings_free(&findings);
        return 4;
    }
    if (do_repair_orphan(&fs, &plan, &done) != 0) {
        s64_vfs_destroy(&vfs);
        s64_fs_close(&fs);
        repair_plan_free(&plan);
        findings_free(&findings);
        return 4;
    }
    if (do_repair_dirlog_tail(&fs, &plan, &done) != 0 ||
        (done > 0 && safe_checkpoint(&fs, &vfs, &seq, REPAIR_DIRLOG_TAIL, done) != 0)) {
        s64_vfs_destroy(&vfs);
        s64_fs_close(&fs);
        repair_plan_free(&plan);
        findings_free(&findings);
        return 4;
    }

    s64_vfs_destroy(&vfs);
    s64_fs_close(&fs);
    repair_plan_free(&plan);
    findings_free(&findings);
    return 0;
}
