// SPDX-License-Identifier: MIT
/* DEPRECATED SHIM (not built in V6.2):
 * Use slim64fs_fsck for repair/dry-run and slim64fs_check for read-only diagnostics.
 * This source is intentionally kept in-tree for compatibility reference only.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

#include "s64_crc32c.h"
#include "s64_disk.h"
#include "s64_fs.h"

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

int main(int argc, char **argv) {
    fprintf(stderr, "slim64_fsck is deprecated; use slim64fs_check\n");
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <image_file>\n", argv[0]);
        return 2;
    }

    const char *path = argv[1];
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        perror("open");
        return 1;
    }

    /* ── Superblock ── */
    uint8_t sb_disk[S64_DISK_SUPER_SIZE];
    if (read_exact(fd, sb_disk, sizeof(sb_disk)) != 0) {
        perror("read superblock");
        close(fd);
        return 1;
    }

    s64_super sb;
    if (s64_super_decode(&sb, sb_disk) != 0) {
        fprintf(stderr, "fsck: superblock decode error\n");
        close(fd);
        return 1;
    }

    if (sb.magic != S64_SUPER_MAGIC) {
        fprintf(stderr, "fsck: invalid magic 0x%016llx\n", (unsigned long long)sb.magic);
        close(fd);
        return 1;
    }
    if (sb.version != S64_SUPER_VERSION) {
        fprintf(stderr, "fsck: unsupported version 0x%08x\n", (unsigned)sb.version);
        close(fd);
        return 1;
    }
    if (sb.block_size != S64_BLOCK_SIZE) {
        fprintf(stderr, "fsck: block_size mismatch\n");
        close(fd);
        return 1;
    }
    if (sb.total_blocks == 0) {
        fprintf(stderr, "fsck: total_blocks == 0\n");
        close(fd);
        return 1;
    }
    if (sb.root_ino == 0 || sb.root_ino > sb.inode_count) {
        fprintf(stderr, "fsck: invalid root_ino %llu (inode_count=%llu)\n",
                (unsigned long long)sb.root_ino,
                (unsigned long long)sb.inode_count);
        close(fd);
        return 1;
    }

    /* reserved_end = first byte past all shadow metadata */
    uint64_t reserved_end = sb.shadow_inode_start + sb.inode_table_blocks;
    if (sb.alloc_start < reserved_end) {
        fprintf(stderr, "fsck: alloc_start overlaps reserved region\n");
        close(fd);
        return 1;
    }
    if (sb.alloc_start + sb.alloc_len > sb.total_blocks) {
        fprintf(stderr, "fsck: alloc extends beyond total_blocks\n");
        close(fd);
        return 1;
    }

    /* Superblock CRC: re-encode with crc field zeroed, then compare. */
    {
        uint32_t stored_crc = sb.sb_crc32c;
        sb.sb_crc32c = 0;
        uint8_t tmp[S64_DISK_SUPER_SIZE];
        s64_super_encode(tmp, &sb);
        uint32_t calc_crc = s64_crc32c(0, tmp, S64_DISK_SUPER_SIZE);
        sb.sb_crc32c = stored_crc;
        if (stored_crc != calc_crc) {
            fprintf(stderr, "fsck: SUPERBLOCK CRC MISMATCH stored=0x%08x computed=0x%08x\n",
                    stored_crc, calc_crc);
            close(fd);
            return 1;
        }
    }

    /* ── Commit block ──
     * Location: (shadow_bitmap_start - 1) * block_size
     * This matches s64_commit_blockno() in s64_fs.c. */
    if (sb.shadow_bitmap_start == 0) {
        fprintf(stderr, "fsck: shadow_bitmap_start == 0, cannot locate commit block\n");
        close(fd);
        return 1;
    }
    uint64_t commit_blockno = sb.shadow_bitmap_start - 1u;
    off_t commit_offset = (off_t)(commit_blockno * (uint64_t)S64_BLOCK_SIZE);

    uint8_t commit_raw[S64_BLOCK_SIZE];
    if (pread_exact(fd, commit_raw, S64_BLOCK_SIZE, commit_offset) != 0) {
        perror("read commit block");
        close(fd);
        return 1;
    }

    s64_commit commit;
    if (s64_commit_decode(&commit, commit_raw) != 0) {
        fprintf(stderr, "fsck: commit block decode error\n");
        close(fd);
        return 1;
    }

    /* A zeroed commit block means no checkpoint yet — not an error on a
     * freshly formatted image. */
    if (commit.magic == 0) {
        printf("[OK] No commit block present (freshly formatted image).\n");
        goto print_summary;
    }

    if (commit.magic != S64_COMMIT_MAGIC || commit.version != S64_SUPER_VERSION) {
        fprintf(stderr, "fsck: invalid commit block magic/version\n");
        close(fd);
        return 1;
    }

    /* Commit block self-CRC. */
    {
        s64_commit tmp_c = commit;
        tmp_c.commit_crc32c = 0;
        uint8_t tmp_raw[S64_DISK_COMMIT_SIZE];
        s64_commit_encode(tmp_raw, &tmp_c);
        uint32_t calc = s64_crc32c(0, tmp_raw, S64_DISK_COMMIT_SIZE);
        if (calc != commit.commit_crc32c) {
            fprintf(stderr, "fsck: commit block CRC mismatch\n");
            close(fd);
            return 1;
        }
    }

    if (commit.generation != sb.generation) {
        fprintf(stderr, "fsck: generation mismatch sb=%u commit=%u\n",
                (unsigned)sb.generation, (unsigned)commit.generation);
        close(fd);
        return 1;
    }

    /* ── Bitmap CRC ── */
    {
        size_t bitmap_len = (size_t)sb.bitmap_blocks * S64_BLOCK_SIZE;
        uint8_t *bitmap = (uint8_t *)malloc(bitmap_len);
        if (!bitmap) {
            fprintf(stderr, "fsck: out of memory reading bitmap\n");
            close(fd);
            return 1;
        }
        off_t bm_off = (off_t)(sb.bitmap_start * (uint64_t)S64_BLOCK_SIZE);
        if (pread_exact(fd, bitmap, bitmap_len, bm_off) != 0) {
            perror("read bitmap");
            free(bitmap);
            close(fd);
            return 1;
        }
        uint32_t calc = s64_crc32c(0, bitmap, bitmap_len);
        free(bitmap);
        if (calc != commit.bitmap_crc32c) {
            fprintf(stderr, "fsck: BITMAP CRC MISMATCH stored=0x%08x computed=0x%08x\n",
                    commit.bitmap_crc32c, calc);
            close(fd);
            return 1;
        }
    }

    /* ── Inode table CRC ── */
    {
        size_t it_len = (size_t)sb.inode_table_blocks * S64_BLOCK_SIZE;
        uint8_t *it = (uint8_t *)malloc(it_len);
        if (!it) {
            fprintf(stderr, "fsck: out of memory reading inode table\n");
            close(fd);
            return 1;
        }
        off_t it_off = (off_t)(sb.inode_table_start * (uint64_t)S64_BLOCK_SIZE);
        if (pread_exact(fd, it, it_len, it_off) != 0) {
            perror("read inode table");
            free(it);
            close(fd);
            return 1;
        }
        uint32_t calc = s64_crc32c(0, it, it_len);
        free(it);
        if (calc != commit.inode_crc32c) {
            fprintf(stderr, "fsck: INODE TABLE CRC MISMATCH stored=0x%08x computed=0x%08x\n",
                    commit.inode_crc32c, calc);
            close(fd);
            return 1;
        }
    }

print_summary:
    printf("[OK] Slim64 filesystem looks valid.\n");
    printf("  total_blocks=%llu  root_ino=%llu\n",
           (unsigned long long)sb.total_blocks,
           (unsigned long long)sb.root_ino);
    printf("  alloc_start=%llu  alloc_len=%llu\n",
           (unsigned long long)sb.alloc_start,
           (unsigned long long)sb.alloc_len);
    printf("  generation=%u\n", (unsigned)sb.generation);
    if (commit.magic != 0) {
        printf("  commit bitmap_crc=0x%08x  inode_crc=0x%08x\n",
               (unsigned)commit.bitmap_crc32c,
               (unsigned)commit.inode_crc32c);
    }
    close(fd);
    return 0;
}
