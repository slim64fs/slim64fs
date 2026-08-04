#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "s64_disk.h"
#include "s64_extent_map.h"
#include "s64_fs.h"
#include "s64_vfs.h"

static int fail(const char *msg) {
    fprintf(stderr, "%s (errno=%d)\n", msg, errno);
    return 1;
}

static int write_super(int fd, s64_super *sb) {
    uint8_t disk[S64_DISK_SUPER_SIZE];
    sb->sb_crc32c = 0;
    s64_super_encode(disk, sb);
    sb->sb_crc32c = s64_crc32c(0, disk, sizeof(disk));
    s64_super_encode(disk, sb);
    return pwrite(fd, disk, sizeof(disk), 0) == (ssize_t)sizeof(disk) ? 0 : -1;
}

static int copy_block(int fd, uint64_t from, uint64_t to) {
    uint8_t block[S64_BLOCK_SIZE];
    off_t from_off = (off_t)(from * (uint64_t)S64_BLOCK_SIZE);
    off_t to_off = (off_t)(to * (uint64_t)S64_BLOCK_SIZE);
    return pread(fd, block, sizeof(block), from_off) == (ssize_t)sizeof(block) &&
           pwrite(fd, block, sizeof(block), to_off) == (ssize_t)sizeof(block) ? 0 : -1;
}

static int expect_open_eio(const char *path) {
    s64_fs fs;
    errno = 0;
    if (s64_fs_open(&fs, path) == 0) {
        s64_fs_close(&fs);
        return -1;
    }
    return errno == EIO ? 0 : -1;
}

static int test_geometry_rejection(void) {
    char img[160];
    snprintf(img, sizeof(img), "/tmp/slim64fs_integrity_geometry_%lu.img",
             (unsigned long)getpid());
    unlink(img);

    if (s64_fs_format(img, 1024) != 0) return -1;
    int fd = open(img, O_RDWR);
    if (fd < 0) return -1;
    uint8_t disk[S64_DISK_SUPER_SIZE];
    s64_super sb;
    if (pread(fd, disk, sizeof(disk), 0) != (ssize_t)sizeof(disk) ||
        s64_super_decode(&sb, disk) != 0) {
        close(fd);
        return -1;
    }
    sb.bitmap_blocks++;
    if (write_super(fd, &sb) != 0 || close(fd) != 0 ||
        expect_open_eio(img) != 0) {
        unlink(img);
        return -1;
    }

    /* Deliberate in-place reformats over a valid filesystem: use the force
     * variant (the plain call now refuses with EEXIST by design). */
    if (s64_fs_format_force(img, 1024) != 0 ||
        truncate(img, (off_t)(1023u * (uint64_t)S64_BLOCK_SIZE)) != 0 ||
        expect_open_eio(img) != 0) {
        unlink(img);
        return -1;
    }

    if (s64_fs_format_force(img, 1024) != 0) {
        unlink(img);
        return -1;
    }
    fd = open(img, O_RDWR);
    if (fd < 0 ||
        pread(fd, disk, sizeof(disk), 0) != (ssize_t)sizeof(disk) ||
        s64_super_decode(&sb, disk) != 0) {
        if (fd >= 0) close(fd);
        unlink(img);
        return -1;
    }
    uint64_t commit_a = sb.inode_table_start + sb.inode_table_blocks;
    uint64_t compact_shadow_bitmap = commit_a + 1u;
    uint64_t compact_shadow_inode = compact_shadow_bitmap + sb.bitmap_blocks;
    for (uint64_t i = 0; i < sb.bitmap_blocks; ++i) {
        if (copy_block(fd, sb.shadow_bitmap_start + i, compact_shadow_bitmap + i) != 0) {
            close(fd);
            unlink(img);
            return -1;
        }
    }
    for (uint64_t i = 0; i < sb.inode_table_blocks; ++i) {
        if (copy_block(fd, sb.shadow_inode_start + i, compact_shadow_inode + i) != 0) {
            close(fd);
            unlink(img);
            return -1;
        }
    }
    memset(sb.reserved, 0, sizeof(sb.reserved));
    sb.shadow_bitmap_start = compact_shadow_bitmap;
    sb.shadow_inode_start = compact_shadow_inode;
    sb.alloc_start = compact_shadow_inode + sb.inode_table_blocks;
    sb.alloc_len = sb.total_blocks - sb.alloc_start;
    if (write_super(fd, &sb) != 0 || close(fd) != 0) {
        unlink(img);
        return -1;
    }
    s64_fs fs;
    if (s64_fs_open(&fs, img) != 0) {
        unlink(img);
        return -1;
    }
    s64_fs_close(&fs);

    unlink(img);
    return 0;
}

static int setup_loaded(const char *img, s64_fs *fs, s64_vfs *vfs) {
    if (s64_fs_format(img, 1024) != 0 || s64_fs_open(fs, img) != 0) return -1;

    s64_disk_inode root;
    memset(&root, 0, sizeof(root));
    root.mode = (uint16_t)(S_IFDIR | 0755);
    root.links = 2;
    if (s64_fs_write_inode(fs, 1, &root) != 0 || s64_fs_checkpoint(fs) != 0) {
        s64_fs_close(fs);
        return -1;
    }
    s64_fs_close(fs);

    if (s64_fs_open(fs, img) != 0 || s64_vfs_init(vfs) != 0) {
        s64_fs_close(fs);
        return -1;
    }
    if (s64_vfs_load_from_fs(vfs, fs) != 0) {
        s64_vfs_destroy(vfs);
        s64_fs_close(fs);
        return -1;
    }
    return 0;
}

static int test_extent_and_arithmetic_guards(s64_fs *fs) {
    s64_extent_rec out[S64_EXT_TOTAL_MAX];
    uint16_t count = 0;
    uint64_t overflow = 0;
    s64_disk_inode din;

    if (s64_data_blocks_for_size(UINT64_MAX) !=
        UINT64_MAX / (uint64_t)S64_BLOCK_DATA_SIZE + 1u) {
        return -1;
    }

    memset(&din, 0, sizeof(din));
    din.mode = (uint16_t)(S_IFREG | 0644);
    din.size = 1;
    din.first_block = fs->sb.total_blocks;
    errno = 0;
    if (s64_extent_map_decode(fs, &din, out, &count, &overflow) == 0 || errno != EIO) {
        return -1;
    }

    s64_extent_rec bad = {fs->sb.total_blocks - 1u, 2u};
    din.first_block = bad.start;
    s64_extent_map_encode(&din, &bad, 1, 0);
    errno = 0;
    if (s64_extent_map_decode(fs, &din, out, &count, &overflow) == 0 || errno != EIO) {
        return -1;
    }

    s64_extent_rec good = {fs->sb.alloc_start, 1u};
    din.first_block = good.start;
    s64_extent_map_encode(&din, &good, 1, fs->sb.total_blocks);
    errno = 0;
    if (s64_extent_map_decode(fs, &din, out, &count, &overflow) == 0 || errno != EIO) {
        return -1;
    }

    errno = 0;
    if (s64_fs_mark_run(fs, fs->sb.total_blocks, 1) == 0 || errno != EINVAL) {
        return -1;
    }

    memset(&din, 0, sizeof(din));
    din.mode = (uint16_t)(S_IFREG | 0644);
    din.links = 1;
    din.size = 1;
    din.first_block = bad.start;
    s64_extent_map_encode(&din, &bad, 1, 0);
    if (s64_fs_write_inode(fs, 2, &din) != 0) return -1;
    errno = 0;
    if (s64_fs_reconcile_bitmap(fs) == 0 || errno != EIO) return -1;
    memset(&din, 0, sizeof(din));
    if (s64_fs_write_inode(fs, 2, &din) != 0) return -1;

    if (SIZE_MAX == UINT64_MAX) {
        errno = 0;
        if (s64_fs_write_file_simple(fs, 2, "x", SIZE_MAX) == 0 || errno != EFBIG) {
            return -1;
        }
    }
    return 0;
}

static int test_vfs_allocation_rollbacks(s64_vfs *vfs, s64_fs *fs) {
    errno = 0;
    if (s64_vfs_write_file_disk(vfs, fs, "/null", NULL, 1) == 0 ||
        errno != EINVAL || s64_vfs_exists(vfs, "/null") != 0) {
        return -1;
    }

    s64_vfs_test_fail_next_payload_alloc();
    errno = 0;
    if (s64_vfs_write_file_disk(vfs, fs, "/payload", "x", 1) == 0 ||
        errno != ENOMEM || s64_vfs_exists(vfs, "/payload") != 0) {
        return -1;
    }

    s64_vfs_test_fail_next_inode_table_add();
    errno = 0;
    if (s64_vfs_write_file_disk(vfs, fs, "/table", "x", 1) == 0 ||
        errno != ENOMEM || s64_vfs_exists(vfs, "/table") != 0) {
        return -1;
    }

    s64_vfs_test_fail_next_inode_table_add();
    errno = 0;
    if (s64_vfs_mkdir_disk(vfs, fs, "/dir") == 0 ||
        errno != ENOMEM || s64_vfs_exists(vfs, "/dir") != 0) {
        return -1;
    }

    return s64_vfs_write_file_disk(vfs, fs, "/ok", "ok", 2);
}

int main(void) {
    if (test_geometry_rejection() != 0) return fail("geometry rejection");

    char img[160];
    snprintf(img, sizeof(img), "/tmp/slim64fs_integrity_%lu.img",
             (unsigned long)getpid());
    unlink(img);

    s64_fs fs;
    s64_vfs vfs;
    if (setup_loaded(img, &fs, &vfs) != 0) {
        unlink(img);
        return fail("setup");
    }
    if (test_extent_and_arithmetic_guards(&fs) != 0) {
        s64_vfs_destroy(&vfs);
        s64_fs_close(&fs);
        unlink(img);
        return fail("extent/arithmetic guards");
    }
    if (test_vfs_allocation_rollbacks(&vfs, &fs) != 0) {
        s64_vfs_destroy(&vfs);
        s64_fs_close(&fs);
        unlink(img);
        return fail("VFS allocation rollback");
    }

    s64_vfs_destroy(&vfs);
    s64_fs_close(&fs);
    unlink(img);
    printf("slim64fs_integrity_test: ok\n");
    return 0;
}
