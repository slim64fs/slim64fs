// SPDX-License-Identifier: MIT
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "s64_crc32c.h"
#include "s64_disk.h"
#include "s64_fs.h"

#define S64_V8_SUPER_VERSION 0x00080002u
#define S64_V8_BITMAP_START 1u
#define S64_V8_BITMAP_BLOCKS 1u
#define S64_V8_INODE_START 2u
#define S64_V8_INODE_TABLE_BLOCKS 16u

static int pwrite_all(int fd, const void *buf, size_t len, off_t off) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = pwrite(fd, p, len, off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        p += (size_t)n;
        len -= (size_t)n;
        off += n;
    }
    return 0;
}

static int pread_all(int fd, void *buf, size_t len, off_t off) {
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        ssize_t n = pread(fd, p, len, off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        p += (size_t)n;
        len -= (size_t)n;
        off += n;
    }
    return 0;
}

static int copy_file(const char *src, const char *dst) {
    int in = open(src, O_RDONLY);
    if (in < 0) return -1;
    int out = open(dst, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (out < 0) {
        int err = errno;
        close(in);
        errno = err;
        return -1;
    }

    uint8_t buf[1 << 20];
    for (;;) {
        ssize_t n = read(in, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            int err = errno;
            close(in);
            close(out);
            errno = err;
            return -1;
        }
        if (n == 0) break;
        size_t left = (size_t)n;
        const uint8_t *p = buf;
        while (left > 0) {
            ssize_t w = write(out, p, left);
            if (w < 0) {
                if (errno == EINTR) continue;
                int err = errno;
                close(in);
                close(out);
                errno = err;
                return -1;
            }
            if (w == 0) {
                close(in);
                close(out);
                errno = EIO;
                return -1;
            }
            p += (size_t)w;
            left -= (size_t)w;
        }
    }

    if (fsync(out) != 0) {
        int err = errno;
        close(in);
        close(out);
        errno = err;
        return -1;
    }
    close(in);
    close(out);
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "Usage: %s <v8-image> <v9-image>\n", argv[0]);
        return 2;
    }
    const char *src = argv[1];
    const char *dst = argv[2];

    if (copy_file(src, dst) != 0) {
        perror("copy");
        return 1;
    }

    int fd = open(dst, O_RDWR);
    if (fd < 0) {
        perror("open(dst)");
        return 1;
    }

    uint8_t sb_disk[S64_DISK_SUPER_SIZE];
    if (pread_all(fd, sb_disk, sizeof(sb_disk), 0) != 0) {
        perror("read super");
        close(fd);
        return 1;
    }
    s64_super oldsb;
    if (s64_super_decode(&oldsb, sb_disk) != 0) {
        perror("decode super");
        close(fd);
        return 1;
    }

    if (oldsb.magic != S64_SUPER_MAGIC) {
        fprintf(stderr, "not a slim64fs image: bad magic\n");
        close(fd);
        return 1;
    }
    if (oldsb.version != S64_V8_SUPER_VERSION) {
        fprintf(stderr, "source image version is 0x%08x, expected 0x%08x\n",
                oldsb.version, S64_V8_SUPER_VERSION);
        close(fd);
        return 1;
    }
    if (oldsb.block_size != S64_BLOCK_SIZE) {
        fprintf(stderr, "unsupported block size: %u\n", oldsb.block_size);
        close(fd);
        return 1;
    }

    s64_super newsb;
    memset(&newsb, 0, sizeof(newsb));
    newsb.magic = oldsb.magic;
    newsb.version = S64_VERSION_SECONDS;
    newsb.block_size = oldsb.block_size;
    newsb.total_blocks = oldsb.total_blocks;
    newsb.root_ino = oldsb.root_ino;
    newsb.alloc_start = oldsb.alloc_start;
    newsb.alloc_len = oldsb.alloc_len;
    newsb.generation = oldsb.generation;

    newsb.bitmap_start = S64_V8_BITMAP_START;
    newsb.bitmap_blocks = S64_V8_BITMAP_BLOCKS;
    newsb.inode_table_start = S64_V8_INODE_START;
    newsb.inode_table_blocks = S64_V8_INODE_TABLE_BLOCKS;
    newsb.inode_count = (uint64_t)S64_INODES_PER_BLOCK * S64_V8_INODE_TABLE_BLOCKS;
    newsb.shadow_bitmap_start = newsb.inode_table_start + newsb.inode_table_blocks + 1u;
    newsb.shadow_inode_start = newsb.shadow_bitmap_start + newsb.bitmap_blocks;

    newsb.sb_crc32c = 0;
    uint8_t newsb_disk[S64_DISK_SUPER_SIZE];
    s64_super_encode(newsb_disk, &newsb);
    newsb.sb_crc32c = s64_crc32c(0, newsb_disk, S64_DISK_SUPER_SIZE);
    s64_super_encode(newsb_disk, &newsb);

    if (pwrite_all(fd, newsb_disk, S64_DISK_SUPER_SIZE, 0) != 0) {
        perror("write super");
        close(fd);
        return 1;
    }

    /* Clear commit block so v9 open doesn't validate stale v8 commit version. */
    uint64_t commit_block = newsb.shadow_bitmap_start - 1u;
    uint8_t zero[S64_BLOCK_SIZE];
    memset(zero, 0, sizeof(zero));
    if (pwrite_all(fd, zero, sizeof(zero), (off_t)commit_block * (off_t)S64_BLOCK_SIZE) != 0) {
        perror("clear commit");
        close(fd);
        return 1;
    }

    if (fsync(fd) != 0) {
        perror("fsync");
        close(fd);
        return 1;
    }
    close(fd);

    printf("Migrated %s -> %s (v8 0x%08x -> v9 0x%08x)\n",
           src, dst, S64_V8_SUPER_VERSION, S64_VERSION_SECONDS);
    return 0;
}
