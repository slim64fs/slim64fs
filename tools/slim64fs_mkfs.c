// SPDX-License-Identifier: MIT
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/fs.h>
#endif

#include "s64_disk.h"
#include "s64_fs.h"

typedef struct {
    uint64_t blocks;
    int size_set;
    const char *label;
    int dry_run;
    int force;
    const char *target;
    int help;
} mkfs_opts;

/* mkfs exit codes -- NOT the same ABI as slim64fs_check (0..4).
 * Do not conflate.
 *   0: success
 *   1: bad args / invalid flag values / inaccessible path
 *   2: I/O or format/write error
 *   3: overwrite refused (wet run only, --force not set)
 */

enum {
    MKFS_OK = 0,
    MKFS_BAD_ARGS = 1,
    MKFS_IO_ERR = 2,
    MKFS_REFUSED = 3,
};

static void usage(FILE *out, const char *argv0) {
    fprintf(out,
            "Usage: %s [--size N[M|G]] [--label <name>] [--dry-run] [--force] [--help] <target>\n",
            argv0);
}

static int parse_size_blocks(const char *s, uint64_t *blocks_out) {
    if (!s || !*s) return -1;
    errno = 0;
    char *end = NULL;
    unsigned long long n = strtoull(s, &end, 10);
    if (errno != 0 || !end || end == s || n == 0) return -1;

    uint64_t mul = 0;
    if (*end == 'M' || *end == 'm') {
        mul = 1024ull * 1024ull;
        end++;
    } else if (*end == 'G' || *end == 'g') {
        mul = 1024ull * 1024ull * 1024ull;
        end++;
    } else {
        return -1;
    }
    if (*end != '\0') return -1;

    __uint128_t bytes = ((__uint128_t)n) * ((__uint128_t)mul);
    __uint128_t blk = (bytes + (S64_BLOCK_SIZE - 1u)) / S64_BLOCK_SIZE;
    if (blk == 0 || blk > UINT64_MAX) return -1;
    *blocks_out = (uint64_t)blk;
    return 0;
}

static int parse_args(int argc, char **argv, mkfs_opts *o) {
    memset(o, 0, sizeof(*o));
    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        if (strcmp(a, "--help") == 0) {
            o->help = 1;
        } else if (strcmp(a, "--dry-run") == 0) {
            o->dry_run = 1;
        } else if (strcmp(a, "--force") == 0) {
            o->force = 1;
        } else if (strcmp(a, "--size") == 0) {
            if (i + 1 >= argc) return -1;
            if (parse_size_blocks(argv[i + 1], &o->blocks) != 0) return -1;
            o->size_set = 1;
            i++;
        } else if (strcmp(a, "--label") == 0) {
            if (i + 1 >= argc) return -1;
            o->label = argv[i + 1];
            i++;
        } else if (a[0] == '-') {
            return -1;
        } else {
            if (o->target) return -1;
            o->target = a;
        }
    }
    if (!o->help && !o->target) return -1;
    return 0;
}

static int infer_parent_writable(const char *path) {
    char tmp[4096];
    size_t n = strlen(path);
    if (n == 0 || n >= sizeof(tmp)) return -1;
    memcpy(tmp, path, n + 1);
    char *slash = strrchr(tmp, '/');
    if (!slash) {
        return access(".", W_OK) == 0 ? 0 : -1;
    }
    if (slash == tmp) {
        return access("/", W_OK) == 0 ? 0 : -1;
    }
    *slash = '\0';
    return access(tmp, W_OK) == 0 ? 0 : -1;
}

static int infer_device_blocks(const char *target, uint64_t *blocks_out) {
#ifdef __linux__
    int fd = open(target, O_RDONLY);
    if (fd < 0) return -1;
    unsigned long long bytes = 0;
    if (ioctl(fd, BLKGETSIZE64, &bytes) != 0) {
        close(fd);
        return -1;
    }
    close(fd);
    if (bytes < S64_BLOCK_SIZE) return -1;
    *blocks_out = (uint64_t)(bytes / S64_BLOCK_SIZE);
    return (*blocks_out > 0) ? 0 : -1;
#else
    (void)target;
    (void)blocks_out;
    return -1;
#endif
}

static int s64_block_add_dirent(uint8_t *block, size_t *offset,
                                uint64_t ino, uint8_t type,
                                const char *name) {
    size_t namelen = strlen(name);
    size_t reclen = S64_DIRENT_HDR_SIZE + namelen + 1u;

    if (*offset + reclen > S64_BLOCK_DATA_SIZE) return -1;
    size_t written = 0;
    if (s64_dirent_pack(block + *offset, S64_BLOCK_DATA_SIZE - *offset,
                        ino, type, name, &written) != 0) {
        return -1;
    }
    *offset += written;
    return 0;
}

static int initialize_root_and_checkpoint(const char *img) {
    s64_fs fs;
    if (s64_fs_open(&fs, img) != 0) return -1;

    uint64_t root_block = 0;
    if (s64_fs_find_run(&fs, 1, &root_block) != 0) {
        s64_fs_close(&fs);
        return -1;
    }

    uint8_t root_blk[S64_BLOCK_DATA_SIZE];
    memset(root_blk, 0, sizeof(root_blk));
    size_t root_off = 0;
    if (s64_block_add_dirent(root_blk, &root_off, 1, 2, ".") != 0 ||
        s64_block_add_dirent(root_blk, &root_off, 1, 2, "..") != 0) {
        s64_fs_close(&fs);
        errno = EIO;
        return -1;
    }

    if (s64_fs_write_data_block(&fs, root_block, root_blk, root_off) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    if (s64_fs_mark_run(&fs, root_block, 1) != 0) {
        s64_fs_close(&fs);
        return -1;
    }

    s64_disk_inode din_root;
    memset(&din_root, 0, sizeof(din_root));
    din_root.mode = (uint16_t)(S_IFDIR | 0755);
    din_root.links = 2;
    /* Root owned by the formatting user: the FUSE mount runs with
     * default_permissions, so a root-dir owner of uid 0 would lock the
     * mounting user out of their own volume. */
    din_root.uid = (uint32_t)getuid();
    din_root.gid = (uint32_t)getgid();
    din_root.size = (uint64_t)root_off;
    din_root.first_block = root_block;
    s64_inode_stamp(&din_root, S64_CREATE);

    if (s64_fs_write_inode(&fs, 1, &din_root) != 0) {
        s64_fs_close(&fs);
        return -1;
    }

    if (s64_fs_checkpoint(&fs) != 0) {
        s64_fs_close(&fs);
        return -1;
    }

    s64_fs_close(&fs);
    return 0;
}

static void print_layout(const char *target, int dry_run, int would_refuse, const s64_format_layout *l) {
    if (dry_run) {
        printf("formatted: (dry-run: not written) %s\n", target);
    } else {
        printf("formatted: %s\n", target);
    }
    printf("total blocks:    %" PRIu64 "\n", l->total_blocks);
    printf("inode count:     %" PRIu64 "\n", l->inode_count);
    printf("alloc start:     block %" PRIu64 "\n", l->alloc_start);
    printf("commit slots:    blocks %" PRIu64 ", %" PRIu64 "\n", l->commit_block_a, l->commit_block_b);
    printf("txn block:       block %" PRIu64 "\n", l->txn_block);
    printf("shadow region:   blocks %" PRIu64 "..%" PRIu64 "\n",
           l->shadow_bitmap_start, l->alloc_start - 1u);
    if (dry_run && would_refuse) {
        printf("would_refuse_without_force=yes\n");
    }
    if (dry_run) {
        printf("dry-run: no files written\n");
    }
}

int main(int argc, char **argv) {
    mkfs_opts o;
    if (parse_args(argc, argv, &o) != 0) {
        usage(stderr, argv[0]);
        return MKFS_BAD_ARGS;
    }
    if (o.help) {
        usage(stdout, argv[0]);
        return MKFS_OK;
    }

    if (o.label) {
        /* --label accepted for CLI contract compliance.
         * Label persistence deferred to V6.1 -- no on-disk label field exists.
         * Do not alter s64_super or any on-disk encoding. */
        fprintf(stderr, "warning: --label accepted but label persistence is deferred to V6.1 (not written to disk)\n");
    }

    struct stat st;
    int target_exists = (stat(o.target, &st) == 0);
    int is_block = target_exists && S_ISBLK(st.st_mode);
    int is_regular = target_exists && S_ISREG(st.st_mode);
    int would_refuse = 0;

    uint64_t blocks = o.blocks;
    if (!o.size_set) {
        if (!target_exists) {
            return MKFS_BAD_ARGS;
        }
        if (is_block) {
            if (infer_device_blocks(o.target, &blocks) != 0) {
                return MKFS_BAD_ARGS;
            }
        } else if (is_regular) {
            blocks = (uint64_t)(st.st_size / (off_t)S64_BLOCK_SIZE);
            if (blocks == 0) return MKFS_BAD_ARGS;
        } else {
            return MKFS_BAD_ARGS;
        }
    }

    if (!target_exists && infer_parent_writable(o.target) != 0) {
        return MKFS_BAD_ARGS;
    }

    if (target_exists) {
        if (is_block) {
            if (!o.force) would_refuse = 1;
        } else if (is_regular) {
            if (st.st_size > 0 && !o.force) would_refuse = 1;
        } else {
            return MKFS_BAD_ARGS;
        }
    }

    /* --dry-run is a planning tool, not an attempted operation.
     * It must not exit non-zero for overwrite conditions.
     * would_refuse_without_force is reported informationally only. */
    s64_format_layout layout;
    if (s64_fs_compute_layout(blocks, &layout) != 0) {
        return MKFS_BAD_ARGS;
    }

    if (o.dry_run) {
        print_layout(o.target, 1, would_refuse, &layout);
        return MKFS_OK;
    }

    if (would_refuse) {
        return MKFS_REFUSED;
    }

    if (is_block) {
        fprintf(stderr, "warning: formatting block device %s -- all data will be destroyed\n", o.target);
    }

    /* --force is the only path allowed to overwrite an existing valid
     * filesystem; the plain library call refuses with EEXIST. */
    if ((o.force ? s64_fs_format_force(o.target, blocks)
                 : s64_fs_format(o.target, blocks)) != 0) {
        perror("s64_fs_format");
        return o.force ? MKFS_IO_ERR : (errno == EEXIST ? MKFS_REFUSED : MKFS_IO_ERR);
    }
    if (initialize_root_and_checkpoint(o.target) != 0) {
        perror("mkfs root init");
        return MKFS_IO_ERR;
    }

    print_layout(o.target, 0, 0, &layout);
    return MKFS_OK;
}
