// SPDX-License-Identifier: MIT
/* slim64fs_info -- read-only one-line status utility.
 * MUST NOT call s64_fs_open(), checkpoint, fsync, or any write path.
 * Health classification is verify-scope only (no full inode/dir/payload traversal).
 * For deep health, run slim64fs_check. This tool summarizes; it does not scan.
 * Exit 3 (corrupt+unreachable) is structurally unreachable from this tool.
 *
 * NOTE: verify-scope checks here are intentionally parallel to slim64fs_check --verify.
 * Do not prematurely factor into shared src/ API. Reuse pattern unclear until V6.1. */
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "s64_crc32c.h"
#include "s64_disk.h"
#include "s64_fs.h"
#include "s64_txn.h"

typedef enum {
    INFO_HEALTH_CLEAN = 0,
    INFO_HEALTH_WARNINGS = 1,
    INFO_HEALTH_CORRUPT = 2,
    INFO_HEALTH_ERROR = 3,
} info_health;

typedef struct {
    int valid;
    int empty;
    int decode_error;
    int header_invalid;
    int crc_bad;
    s64_commit c;
} info_commit_slot;

typedef struct {
    info_health health;
    int warnings;
    int corrupt;
    int runtime_error;
    uint32_t gen;
    uint64_t free_bytes;
    uint64_t total_bytes;
    const char *txn_name;
    s64_txn_class txn_class;
    int dirty;
} info_state;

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

static uint8_t sb_active_commit_slot_hint(const s64_super *sb) {
    return (uint8_t)(sb->reserved[8] & 1u);
}

static uint32_t commit_crc_calc(const s64_commit *in) {
    s64_commit tmp = *in;
    tmp.commit_crc32c = 0;
    return s64_crc32c(0, &tmp, sizeof(tmp));
}

static void usage(const char *argv0, FILE *out) {
    fprintf(out, "Usage: %s <image>\n", argv0);
}

static void format_bytes_u64(uint64_t bytes, char out[32]) {
    const uint64_t gib = 1024ull * 1024ull * 1024ull;
    const uint64_t mib = 1024ull * 1024ull;
    const uint64_t kib = 1024ull;

    if (bytes >= gib) {
        double v = (double)bytes / (double)gib;
        snprintf(out, 32, "%.1fG", v);
    } else if (bytes >= mib) {
        double v = (double)bytes / (double)mib;
        snprintf(out, 32, "%.1fM", v);
    } else if (bytes >= kib) {
        double v = (double)bytes / (double)kib;
        snprintf(out, 32, "%.1fK", v);
    } else {
        snprintf(out, 32, "%" PRIu64, bytes);
    }
}

static const char *health_name(info_health h) {
    switch (h) {
        case INFO_HEALTH_CLEAN: return "CLEAN";
        case INFO_HEALTH_WARNINGS: return "WARNINGS";
        case INFO_HEALTH_CORRUPT: return "CORRUPT";
        default: return "ERROR";
    }
}

static const char *txn_name_from_class(s64_txn_class c) {
    switch (c) {
        case S64_TXN_CLASS_ZERO: return "ZERO";
        case S64_TXN_CLASS_PENDING: return "PENDING";
        case S64_TXN_CLASS_COMMITTED: return "COMMITTED";
        default: return "INVALID";
    }
}

static int read_super_from_fd(int fd, s64_super *sb) {
    uint8_t sb_disk[S64_DISK_SUPER_SIZE];
    if (s64_pread_all(fd, sb_disk, sizeof(sb_disk), 0) != 0) return -1;
    return s64_super_decode(sb, sb_disk);
}

static int load_commit_slot(int fd, uint32_t version, uint64_t blockno, info_commit_slot *out) {
    uint8_t raw[S64_BLOCK_SIZE];
    memset(out, 0, sizeof(*out));

    if (s64_pread_all(fd, raw, sizeof(raw), (off_t)(blockno * (uint64_t)S64_BLOCK_SIZE)) != 0) {
        return -1;
    }

    if (s64_commit_decode(&out->c, raw) != 0) {
        out->decode_error = 1;
        return 0;
    }
    if (out->c.magic == 0) {
        out->empty = 1;
        return 0;
    }
    if (out->c.magic != S64_COMMIT_MAGIC || out->c.version != version) {
        out->header_invalid = 1;
        return 0;
    }
    if (commit_crc_calc(&out->c) != out->c.commit_crc32c) {
        out->crc_bad = 1;
        return 0;
    }
    out->valid = 1;
    return 0;
}

static void mark_corrupt(info_state *s) {
    s->corrupt = 1;
    s->health = INFO_HEALTH_CORRUPT;
}

static void mark_warning(info_state *s) {
    s->warnings = 1;
    if (!s->corrupt && s->health != INFO_HEALTH_ERROR) s->health = INFO_HEALTH_WARNINGS;
}

static int verify_scope_status(int fd, info_state *st) {
    s64_super sb;
    memset(&sb, 0, sizeof(sb));

    if (read_super_from_fd(fd, &sb) != 0) {
        st->runtime_error = 1;
        st->health = INFO_HEALTH_ERROR;
        return -1;
    }

    st->gen = sb.generation;
    st->total_bytes = sb.total_blocks * (uint64_t)S64_BLOCK_DATA_SIZE;

    if (sb.magic != S64_SUPER_MAGIC ||
        !s64_version_supported(sb.version) ||
        sb.block_size != S64_BLOCK_SIZE ||
        sb.total_blocks == 0 ||
        sb.root_ino == 0 ||
        sb.root_ino > sb.inode_count) {
        mark_corrupt(st);
    }

    {
        uint64_t reserved_end = sb.shadow_inode_start + sb.inode_table_blocks;
        if (sb.alloc_start < reserved_end) mark_corrupt(st);
        if (sb.alloc_start + sb.alloc_len > sb.total_blocks) mark_corrupt(st);
    }

    {
        uint32_t stored_crc = sb.sb_crc32c;
        s64_super tmp = sb;
        tmp.sb_crc32c = 0;
        uint8_t tmp_disk[S64_DISK_SUPER_SIZE];
        s64_super_encode(tmp_disk, &tmp);
        if (stored_crc != s64_crc32c(0, tmp_disk, S64_DISK_SUPER_SIZE)) mark_corrupt(st);
    }

    {
        uint64_t block_a = sb_commit_block_a(&sb);
        uint64_t block_b = sb_commit_block_b(&sb);
        if (block_b == 0) {
            block_b = block_a;
            mark_warning(st);
        }

        info_commit_slot slot_a;
        info_commit_slot slot_b;
        if (load_commit_slot(fd, sb.version, block_a, &slot_a) != 0 ||
            load_commit_slot(fd, sb.version, block_b, &slot_b) != 0) {
            st->runtime_error = 1;
            st->health = INFO_HEALTH_ERROR;
            return -1;
        }
        if (slot_a.decode_error || slot_a.header_invalid || slot_a.crc_bad) mark_corrupt(st);
        if (slot_b.decode_error || slot_b.header_invalid || slot_b.crc_bad) mark_corrupt(st);
        if (slot_a.empty || slot_b.empty) mark_warning(st);

        info_commit_slot *chosen = NULL;
        if (slot_a.valid && slot_b.valid) {
            if (slot_a.c.generation > slot_b.c.generation) chosen = &slot_a;
            else if (slot_b.c.generation > slot_a.c.generation) chosen = &slot_b;
            else {
                uint8_t hint = sb_active_commit_slot_hint(&sb);
                chosen = (hint == 1u) ? &slot_b : &slot_a;
            }
        } else if (slot_a.valid) {
            chosen = &slot_a;
            mark_warning(st);
        } else if (slot_b.valid) {
            chosen = &slot_b;
            mark_warning(st);
        } else {
            mark_corrupt(st);
        }

        if (chosen) {
            /* superblock generation is advisory (V14.2); commits are authoritative */

            size_t bitmap_len = (size_t)sb.bitmap_blocks * S64_BLOCK_SIZE;
            size_t inode_len = (size_t)sb.inode_table_blocks * S64_BLOCK_SIZE;
            uint8_t *bitmap = (uint8_t *)malloc(bitmap_len);
            uint8_t *inode_tbl = (uint8_t *)malloc(inode_len);
            if (!bitmap || !inode_tbl) {
                free(bitmap);
                free(inode_tbl);
                st->runtime_error = 1;
                st->health = INFO_HEALTH_ERROR;
                return -1;
            }

            if (s64_pread_all(fd, bitmap, bitmap_len,
                              (off_t)(sb.bitmap_start * (uint64_t)S64_BLOCK_SIZE)) != 0 ||
                s64_pread_all(fd, inode_tbl, inode_len,
                              (off_t)(sb.inode_table_start * (uint64_t)S64_BLOCK_SIZE)) != 0) {
                free(bitmap);
                free(inode_tbl);
                st->runtime_error = 1;
                st->health = INFO_HEALTH_ERROR;
                return -1;
            }

            {
                uint32_t bitmap_crc = s64_crc32c(0, bitmap, bitmap_len);
                uint32_t inode_crc = s64_crc32c(0, inode_tbl, inode_len);
                if (bitmap_crc != chosen->c.bitmap_crc32c) mark_corrupt(st);
                if (inode_crc != chosen->c.inode_crc32c) mark_corrupt(st);
            }

            {
                uint64_t alloc_start = sb.alloc_start;
                uint64_t alloc_end = sb.alloc_start + sb.alloc_len;
                if (alloc_end > sb.total_blocks) alloc_end = sb.total_blocks;
                if (alloc_end < alloc_start) alloc_end = alloc_start;

                uint64_t used = 0;
                for (uint64_t b = alloc_start; b < alloc_end; ++b) {
                    if ((bitmap[b / 8u] & (uint8_t)(1u << (b % 8u))) != 0u) used++;
                }
                st->free_bytes = (alloc_end - alloc_start - used) * (uint64_t)S64_BLOCK_DATA_SIZE;
            }

            free(bitmap);
            free(inode_tbl);
        }
    }

    {
        uint64_t t = sb_txn_block(&sb);
        if (t == 0) {
            st->txn_class = S64_TXN_CLASS_ZERO;
        } else {
            uint8_t txn_raw[S64_BLOCK_SIZE];
            if (s64_pread_all(fd, txn_raw, sizeof(txn_raw), (off_t)(t * (uint64_t)S64_BLOCK_SIZE)) != 0) {
                st->runtime_error = 1;
                st->health = INFO_HEALTH_ERROR;
                return -1;
            }
            st->txn_class = s64_txn_classify(txn_raw, NULL);
            if (st->txn_class == S64_TXN_CLASS_INVALID) mark_corrupt(st);
        }
    }

    st->txn_name = txn_name_from_class(st->txn_class);
    st->dirty = (st->txn_class == S64_TXN_CLASS_PENDING || st->txn_class == S64_TXN_CLASS_COMMITTED) ? 1 : 0;

    if (!st->corrupt && !st->warnings && st->health != INFO_HEALTH_ERROR) st->health = INFO_HEALTH_CLEAN;
    return 0;
}

static int map_exit_code(const info_state *st) {
    if (st->health == INFO_HEALTH_ERROR || st->runtime_error) return 4;
    if (st->health == INFO_HEALTH_CLEAN) return 0;
    if (st->health == INFO_HEALTH_WARNINGS) return 1;
    return 2;
}

int main(int argc, char **argv) {
    if (argc != 2) {
        usage(argv[0], stderr);
        return 4;
    }

    const char *image = argv[1];
    s64_fs fs;
    if (s64_fs_open_readonly(&fs, image) != 0) {
        perror("slim64fs_info: open_readonly");
        return 4;
    }

    info_state st;
    memset(&st, 0, sizeof(st));
    st.health = INFO_HEALTH_CLEAN;
    st.txn_name = "INVALID";
    st.txn_class = S64_TXN_CLASS_INVALID;

    (void)verify_scope_status(fs.fd, &st);
    s64_fs_close(&fs);

    {
        char free_str[32];
        char total_str[32];
        format_bytes_u64(st.free_bytes, free_str);
        format_bytes_u64(st.total_bytes, total_str);
        printf("slim64fs  gen=%u  free=%s/%s  health=%s  txn=%s  dirty=%s\n",
               (unsigned)st.gen,
               free_str,
               total_str,
               health_name(st.health),
               st.txn_name,
               st.dirty ? "yes" : "no");
    }

    return map_exit_code(&st);
}
