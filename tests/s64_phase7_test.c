#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <ctype.h>
#include <fcntl.h>

#include "s64_vfs.h"
#include "s64_disk.h"
#include "s64_extent_map.h"
#include "s64_txn.h"
#include "s64_dirlog.h"

static int fail(const char *msg) {
    perror(msg);
    return 1;
}

static int open_loaded(s64_fs *fs, s64_vfs *vfs, const char *img) {
    if (s64_fs_open(fs, img) != 0) return -1;
    if (s64_vfs_init(vfs) != 0) {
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

static void close_loaded(s64_fs *fs, s64_vfs *vfs) {
    s64_vfs_destroy(vfs);
    s64_fs_close(fs);
}

static int expect_read(s64_vfs *vfs, const char *path, const char *want) {
    char buf[256];
    ssize_t n = s64_vfs_read_file(vfs, path, buf, sizeof(buf));
    if (n < 0) return -1;
    if ((size_t)n != strlen(want)) return -1;
    return memcmp(buf, want, (size_t)n) == 0 ? 0 : -1;
}

static int expect_bytes(s64_vfs *vfs, const char *path, const char *want, size_t len) {
    char buf[256];
    ssize_t n = s64_vfs_read_file(vfs, path, buf, sizeof(buf));
    if (n < 0 || (size_t)n != len) return -1;
    return memcmp(buf, want, len) == 0 ? 0 : -1;
}

static int expect_read_at(s64_vfs *vfs, const char *path, off_t offset, const char *want) {
    char buf[256];
    ssize_t n = s64_vfs_read_file_at(vfs, path, buf, sizeof(buf), offset);
    if (n < 0) return -1;
    if ((size_t)n != strlen(want)) return -1;
    return memcmp(buf, want, (size_t)n) == 0 ? 0 : -1;
}

static int expect_read_at_clipped(s64_vfs *vfs, const char *path, size_t maxlen,
                                  off_t offset, const char *want) {
    char buf[256];
    ssize_t n = s64_vfs_read_file_at(vfs, path, buf, maxlen, offset);
    if (n < 0) return -1;
    if ((size_t)n != strlen(want)) return -1;
    return memcmp(buf, want, (size_t)n) == 0 ? 0 : -1;
}

static int expect_getattr_file(s64_vfs *vfs, const char *path, off_t size) {
    struct stat st;
    if (s64_vfs_getattr(vfs, path, &st) != 0) return -1;
    if (!S_ISREG(st.st_mode)) return -1;
    if (st.st_size != size) return -1;
    return 0;
}

static int expect_getattr_dir(s64_vfs *vfs, const char *path) {
    struct stat st;
    if (s64_vfs_getattr(vfs, path, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) return -1;
    return 0;
}

static int expect_validator_eio(const uint8_t *blk, size_t blk_size, size_t off,
                                uint16_t reclen, uint16_t namelen, uint8_t type) {
    errno = 0;
    if (s64_dirent_validate_record(blk, blk_size, off, reclen, namelen, type) == 0) {
        return -1;
    }
    return errno == EIO ? 0 : -1;
}

static int run_dirent_corruption_checks(void) {
    uint8_t blk[64];
    memset(blk, 0, sizeof(blk));

    if (expect_validator_eio(blk, sizeof(blk), 0, (uint16_t)(S64_DIRENT_HDR_SIZE - 1u), 1, (uint8_t)S64_INODE_FILE) != 0) return -1;
    if (expect_validator_eio(blk, sizeof(blk), 0, 80, 1, (uint8_t)S64_INODE_FILE) != 0) return -1;
    if (expect_validator_eio(blk, sizeof(blk), 0, (uint16_t)S64_DIRENT_HDR_SIZE, (uint16_t)(S64_DIRENT_HDR_SIZE + 1u), (uint8_t)S64_INODE_FILE) != 0) return -1;
    if (expect_validator_eio(blk, sizeof(blk), 0, 32, (uint16_t)(S64_NAME_MAX + 1u), (uint8_t)S64_INODE_FILE) != 0) return -1;
    if (expect_validator_eio(blk, sizeof(blk), 63, 4, 1, (uint8_t)S64_INODE_FILE) != 0) return -1;
    if (expect_validator_eio(blk, sizeof(blk), 60, 8, 1, (uint8_t)S64_INODE_FILE) != 0) return -1;
    if (expect_validator_eio(blk, sizeof(blk), 0, 0, 1, (uint8_t)S64_INODE_FILE) != 0) return -1;
    if (expect_validator_eio(blk, sizeof(blk), 0, 16, 0, (uint8_t)S64_INODE_FILE) != 0) return -1;
    if (expect_validator_eio(blk, sizeof(blk), 0, 16, 3, 99) != 0) return -1;

    return 0;
}

typedef struct readdir_collect {
    const char *names[64];
    size_t count;
} readdir_collect;

static int readdir_collect_cb(const char *name, const struct stat *st, void *user) {
    (void)st;
    readdir_collect *c = (readdir_collect *)user;
    if (c->count >= 64) return -1;
    c->names[c->count++] = name;
    return 0;
}

static int has_name(const readdir_collect *c, const char *name) {
    for (size_t i = 0; i < c->count; ++i) {
        if (strcmp(c->names[i], name) == 0) return 1;
    }
    return 0;
}

static int poison_old_mapping_for_postcommit_free_failure(s64_fs *fs, uint64_t ino) {
    s64_disk_inode din;
    if (s64_fs_read_inode(fs, ino, &din) != 0) return -1;

    uint64_t bad_overflow = 0;
    if (s64_fs_alloc_block(fs, &bad_overflow) != 0) return -1;

    uint8_t bad_blk[S64_BLOCK_SIZE];
    memset(bad_blk, 0, sizeof(bad_blk));
    if (s64_fs_write_block(fs, bad_overflow, bad_blk) != 0) return -1;

    if (din.first_block == 0) din.first_block = bad_overflow;
    if (din.size == 0) din.size = 1;
    memset(din.reserved, 0, sizeof(din.reserved));
    s64_le32_put(din.reserved + 0, S64_EXT_INLINE_MAGIC);
    s64_le16_put(din.reserved + 4, S64_EXT_INLINE_VERSION);
    s64_le16_put(din.reserved + 6, 0);
    s64_le64_put(din.reserved + 8, bad_overflow);
    return s64_fs_write_inode(fs, ino, &din);
}

static int poison_old_mapping_with_invalid_fallback(s64_fs *fs, uint64_t ino) {
    s64_disk_inode din;
    if (s64_fs_read_inode(fs, ino, &din) != 0) return -1;
    din.first_block = fs->sb.total_blocks + 1u;
    din.size = 1;
    memset(din.reserved, 0, sizeof(din.reserved));
    return s64_fs_write_inode(fs, ino, &din);
}

static int run_getattr_inode_io_failure_test(void) {
    char img[160];
    snprintf(img, sizeof(img), "/tmp/slim64_phase7_getattr_%lu.img", (unsigned long)getuid());
    unlink(img);
    if (s64_fs_format(img, 512) != 0) return -1;

    s64_fs fs;
    if (s64_fs_open(&fs, img) != 0) return -1;
    uint64_t root_block = 0;
    if (s64_fs_alloc_block(&fs, &root_block) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    uint8_t root[S64_BLOCK_DATA_SIZE];
    memset(root, 0, sizeof(root));
    size_t off = 0;
    size_t written = 0;
    if (s64_dirent_pack(root + off, sizeof(root) - off, 1, 2, ".", &written) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    off += written;
    if (s64_dirent_pack(root + off, sizeof(root) - off, 1, 2, "..", &written) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    off += written;
    s64_disk_inode root_ino;
    memset(&root_ino, 0, sizeof(root_ino));
    root_ino.mode = (uint16_t)(S_IFDIR | 0755);
    root_ino.links = 2;
    root_ino.size = off;
    root_ino.first_block = root_block;
    /* flush dirty dirs before checkpoint — required by durability contract */
    if (s64_fs_write_data_block(&fs, root_block, root, off) != 0 ||
        s64_fs_write_inode(&fs, 1, &root_ino) != 0 ||
        s64_fs_checkpoint(&fs) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    s64_fs_close(&fs);

    s64_vfs vfs;
    if (open_loaded(&fs, &vfs, img) != 0) return -1;
    if (s64_vfs_mkdir_disk(&vfs, &fs, "/d") != 0 ||
        s64_vfs_write_file_disk(&vfs, &fs, "/d/a", "x", 1) != 0) {
        close_loaded(&fs, &vfs);
        return -1;
    }
    s64_inode *a = s64_vfs_resolve_path(&vfs, "/d/a");
    if (!a) {
        close_loaded(&fs, &vfs);
        return -1;
    }
    if (ftruncate(fs.fd, 0) != 0) {
        close_loaded(&fs, &vfs);
        return -1;
    }
    fs.inode_blk_cache_valid = 0;
    errno = 0;
    struct stat st;
    int rc = s64_vfs_getattr(&vfs, "/d/a", &st);
    int saved_errno = errno;
    close_loaded(&fs, &vfs);
    unlink(img);
    return (rc < 0 && saved_errno == EIO) ? 0 : -1;
}

static int copy_file(const char *src, const char *dst) {
    int in = open(src, O_RDONLY);
    if (in < 0) return -1;
    int out = open(dst, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (out < 0) {
        close(in);
        return -1;
    }
    uint8_t buf[8192];
    for (;;) {
        ssize_t n = read(in, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            close(in);
            close(out);
            return -1;
        }
        if (n == 0) break;
        size_t off = 0;
        while (off < (size_t)n) {
            ssize_t w = write(out, buf + off, (size_t)n - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                close(in);
                close(out);
                return -1;
            }
            off += (size_t)w;
        }
    }
    if (close(in) != 0 || close(out) != 0) return -1;
    return 0;
}

static int poison_block_byte(const char *img, uint64_t blockno) {
    int fd = open(img, O_RDWR);
    if (fd < 0) return -1;
    off_t off = (off_t)(blockno * (uint64_t)S64_BLOCK_SIZE);
    uint8_t x = 0xffu;
    if (pwrite(fd, &x, 1, off) != 1) {
        close(fd);
        return -1;
    }
    int rc = close(fd);
    return rc == 0 ? 0 : -1;
}

static int read_commit_generation(const char *img, uint64_t blockno, uint32_t *gen_out) {
    int fd = open(img, O_RDONLY);
    if (fd < 0) return -1;
    uint8_t raw[S64_BLOCK_SIZE];
    if (pread(fd, raw, sizeof(raw), (off_t)(blockno * (uint64_t)S64_BLOCK_SIZE)) != (ssize_t)sizeof(raw)) {
        close(fd);
        return -1;
    }
    if (close(fd) != 0) return -1;
    s64_commit c;
    if (s64_commit_decode(&c, raw) != 0) return -1;
    *gen_out = c.generation;
    return 0;
}

static int copy_block(const char *img, uint64_t src_blockno, uint64_t dst_blockno) {
    int fd = open(img, O_RDWR);
    if (fd < 0) return -1;
    uint8_t blk[S64_BLOCK_SIZE];
    off_t src_off = (off_t)(src_blockno * (uint64_t)S64_BLOCK_SIZE);
    off_t dst_off = (off_t)(dst_blockno * (uint64_t)S64_BLOCK_SIZE);
    if (pread(fd, blk, sizeof(blk), src_off) != (ssize_t)sizeof(blk)) {
        close(fd);
        return -1;
    }
    if (pwrite(fd, blk, sizeof(blk), dst_off) != (ssize_t)sizeof(blk)) {
        close(fd);
        return -1;
    }
    if (fsync(fd) != 0) {
        close(fd);
        return -1;
    }
    return close(fd) == 0 ? 0 : -1;
}

static int set_active_commit_slot_hint(const char *img, uint8_t hint) {
    int fd = open(img, O_RDWR);
    if (fd < 0) return -1;
    uint8_t sb_disk[S64_DISK_SUPER_SIZE];
    if (pread(fd, sb_disk, sizeof(sb_disk), 0) != (ssize_t)sizeof(sb_disk)) {
        close(fd);
        return -1;
    }
    s64_super sb;
    if (s64_super_decode(&sb, sb_disk) != 0) {
        close(fd);
        return -1;
    }
    sb.reserved[8] = (uint8_t)(hint & 1u);
    sb.sb_crc32c = 0;
    sb.sb_crc32c = s64_crc32c(0, &sb, sizeof(sb));
    s64_super_encode(sb_disk, &sb);
    if (pwrite(fd, sb_disk, sizeof(sb_disk), 0) != (ssize_t)sizeof(sb_disk)) {
        close(fd);
        return -1;
    }
    if (fsync(fd) != 0) {
        close(fd);
        return -1;
    }
    return close(fd) == 0 ? 0 : -1;
}

static int txn_block_from_image(const char *img, uint64_t *txn_block_out) {
    int fd;
    uint8_t sb_disk[S64_DISK_SUPER_SIZE];
    s64_super sb;
    uint64_t commit_b;
    if (!img || !txn_block_out) {
        errno = EINVAL;
        return -1;
    }
    fd = open(img, O_RDONLY);
    if (fd < 0) return -1;
    if (pread(fd, sb_disk, sizeof(sb_disk), 0) != (ssize_t)sizeof(sb_disk)) {
        close(fd);
        return -1;
    }
    if (close(fd) != 0) return -1;
    if (s64_super_decode(&sb, sb_disk) != 0) return -1;
    commit_b = s64_le64_get(sb.reserved + 0);
    if (commit_b == 0) {
        errno = EIO;
        return -1;
    }
    *txn_block_out = commit_b + 1u;
    return 0;
}

static int write_txn_block_raw(const char *img, const uint8_t *block) {
    int fd;
    uint64_t txn_block = 0;
    if (txn_block_from_image(img, &txn_block) != 0) return -1;
    fd = open(img, O_RDWR);
    if (fd < 0) return -1;
    if (pwrite(fd, block, S64_BLOCK_SIZE, (off_t)(txn_block * (uint64_t)S64_BLOCK_SIZE))
        != (ssize_t)S64_BLOCK_SIZE) {
        close(fd);
        return -1;
    }
    if (fsync(fd) != 0) {
        close(fd);
        return -1;
    }
    return close(fd) == 0 ? 0 : -1;
}

static int write_txn_block_header(const char *img, uint32_t state, int bad_crc) {
    s64_txn_header tx;
    uint8_t block[S64_BLOCK_SIZE];
    memset(&tx, 0, sizeof(tx));
    tx.magic = S64_TXN_MAGIC;
    tx.txn_id = 77u;
    tx.parent_checkpoint_gen = 11u;
    tx.kind = S64_TXN_KIND_EXTEND;
    tx.state = state;
    tx.crc32c = s64_txn_crc(&tx);
    if (bad_crc) tx.crc32c ^= 0x1u;
    s64_txn_encode_block(block, &tx);
    return write_txn_block_raw(img, block);
}

static int run_killshot2_txn_classifier_test(void) {
    char img[160];
    char img_zero[180];
    char img_pending[180];
    char img_committed[180];
    char img_invalid[180];
    char img_stale_pending[200];
    uint8_t block[S64_BLOCK_SIZE];
    s64_fs fs;

    snprintf(img, sizeof(img), "/tmp/slim64_phase7_k2_%lu.img", (unsigned long)getuid());
    snprintf(img_zero, sizeof(img_zero), "%s.zero", img);
    snprintf(img_pending, sizeof(img_pending), "%s.pending", img);
    snprintf(img_committed, sizeof(img_committed), "%s.committed", img);
    snprintf(img_invalid, sizeof(img_invalid), "%s.invalid", img);
    snprintf(img_stale_pending, sizeof(img_stale_pending), "%s.stale", img);
    unlink(img);
    unlink(img_zero);
    unlink(img_pending);
    unlink(img_committed);
    unlink(img_invalid);
    unlink(img_stale_pending);

    if (s64_fs_format(img, 2048) != 0) return -1;
    if (s64_fs_open(&fs, img) != 0) return -1;
    {
        uint64_t root_block = 0;
        uint8_t root[S64_BLOCK_DATA_SIZE];
        size_t roff = 0;
        size_t rw = 0;
        s64_disk_inode root_ino;

        if (s64_fs_alloc_block(&fs, &root_block) != 0) {
            s64_fs_close(&fs);
            return -1;
        }
        memset(root, 0, sizeof(root));
        if (s64_dirent_pack(root + roff, sizeof(root) - roff, 1, 2, ".", &rw) != 0) {
            s64_fs_close(&fs);
            return -1;
        }
        roff += rw;
        if (s64_dirent_pack(root + roff, sizeof(root) - roff, 1, 2, "..", &rw) != 0) {
            s64_fs_close(&fs);
            return -1;
        }
        roff += rw;
        memset(&root_ino, 0, sizeof(root_ino));
        root_ino.mode = (uint16_t)(S_IFDIR | 0755);
        root_ino.links = 2;
        root_ino.size = roff;
        root_ino.first_block = root_block;
        if (s64_fs_write_data_block(&fs, root_block, root, roff) != 0 ||
            s64_fs_write_inode(&fs, 1, &root_ino) != 0) {
            s64_fs_close(&fs);
            return -1;
        }
    }
    /* flush dirty dirs before checkpoint — required by durability contract */
    if (s64_fs_checkpoint(&fs) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    s64_fs_close(&fs);

    if (copy_file(img, img_zero) != 0) return -1;
    memset(block, 0, sizeof(block));
    if (write_txn_block_raw(img_zero, block) != 0) return -1;
    if (s64_fs_open(&fs, img_zero) != 0) return -1;
    if (s64_fs_validate(&fs) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    s64_fs_close(&fs);

    if (copy_file(img, img_pending) != 0) return -1;
    if (write_txn_block_header(img_pending, S64_TXN_STATE_PENDING, 0) != 0) return -1;
    if (s64_fs_open(&fs, img_pending) != 0) return -1;
    if (s64_fs_validate(&fs) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    s64_fs_close(&fs);

    if (copy_file(img, img_committed) != 0) return -1;
    if (write_txn_block_header(img_committed, S64_TXN_STATE_COMMITTED, 0) != 0) return -1;
    if (s64_fs_open(&fs, img_committed) != 0) return -1;
    if (s64_fs_validate(&fs) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    s64_fs_close(&fs);

    if (copy_file(img, img_invalid) != 0) return -1;
    if (write_txn_block_header(img_invalid, S64_TXN_STATE_PENDING, 1) != 0) return -1;
    if (s64_fs_open(&fs, img_invalid) != 0) return -1;
    if (s64_fs_validate(&fs) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    s64_fs_close(&fs);

    if (copy_file(img, img_stale_pending) != 0) return -1;
    if (write_txn_block_header(img_stale_pending, S64_TXN_STATE_PENDING, 0) != 0) return -1;
    if (s64_fs_open(&fs, img_stale_pending) != 0) return -1;
    /* flush dirty dirs before checkpoint — required by durability contract */
    if (s64_fs_checkpoint(&fs) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    s64_fs_close(&fs);
    memset(block, 0xff, sizeof(block));
    {
        int fd;
        uint64_t txn_block = 0;
        if (txn_block_from_image(img_stale_pending, &txn_block) != 0) return -1;
        fd = open(img_stale_pending, O_RDONLY);
        if (fd < 0) return -1;
        if (pread(fd, block, sizeof(block), (off_t)(txn_block * (uint64_t)S64_BLOCK_SIZE))
            != (ssize_t)sizeof(block)) {
            close(fd);
            return -1;
        }
        if (close(fd) != 0) return -1;
    }
    if (!s64_txn_block_is_zero(block)) return -1;

    unlink(img);
    unlink(img_zero);
    unlink(img_pending);
    unlink(img_committed);
    unlink(img_invalid);
    unlink(img_stale_pending);
    return 0;
}

static int run_killshot1_dual_commit_selection_test(void) {
    char img[160];
    char img_a_bad[180];
    char img_both_bad[180];
    char img_tie[180];
    snprintf(img, sizeof(img), "/tmp/slim64_phase7_k1_%lu.img", (unsigned long)getuid());
    snprintf(img_a_bad, sizeof(img_a_bad), "%s.a_bad", img);
    snprintf(img_both_bad, sizeof(img_both_bad), "%s.both_bad", img);
    snprintf(img_tie, sizeof(img_tie), "%s.tie", img);
    unlink(img);
    unlink(img_a_bad);
    unlink(img_both_bad);
    unlink(img_tie);
    if (s64_fs_format(img, 2048) != 0) return -1;

    s64_fs fs;
    if (s64_fs_open(&fs, img) != 0) return -1;
    uint64_t root_block = 0;
    if (s64_fs_alloc_block(&fs, &root_block) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    uint8_t root[S64_BLOCK_DATA_SIZE];
    memset(root, 0, sizeof(root));
    size_t roff = 0, rw = 0;
    if (s64_dirent_pack(root + roff, sizeof(root) - roff, 1, 2, ".", &rw) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    roff += rw;
    if (s64_dirent_pack(root + roff, sizeof(root) - roff, 1, 2, "..", &rw) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    roff += rw;
    s64_disk_inode root_ino;
    memset(&root_ino, 0, sizeof(root_ino));
    root_ino.mode = (uint16_t)(S_IFDIR | 0755);
    root_ino.links = 2;
    root_ino.size = roff;
    root_ino.first_block = root_block;
    /* flush dirty dirs before checkpoint — required by durability contract */
    if (s64_fs_write_data_block(&fs, root_block, root, roff) != 0 ||
        s64_fs_write_inode(&fs, 1, &root_ino) != 0 ||
        s64_fs_checkpoint(&fs) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    s64_fs_close(&fs);

    s64_vfs vfs;
    if (open_loaded(&fs, &vfs, img) != 0) return -1;
    /* flush dirty dirs before checkpoint — required by durability contract */
    if (s64_vfs_mkdir_disk(&vfs, &fs, "/k1") != 0 ||
        s64_vfs_write_file_disk(&vfs, &fs, "/k1/p", "old", 3) != 0 ||
        s64_vfs_flush_all_dirty_dirs(&vfs, &fs) != 0 ||
        s64_fs_checkpoint(&fs) != 0 ||
        s64_vfs_write_file_disk(&vfs, &fs, "/k1/p", "new", 3) != 0 ||
        s64_vfs_flush_all_dirty_dirs(&vfs, &fs) != 0 ||
        s64_fs_checkpoint(&fs) != 0) {
        close_loaded(&fs, &vfs);
        return -1;
    }
    uint64_t commit_a = fs.sb.inode_table_start + fs.sb.inode_table_blocks;
    uint64_t commit_b = s64_le64_get(fs.sb.reserved + 0);
    close_loaded(&fs, &vfs);

    uint32_t gen_a = 0;
    uint32_t gen_b = 0;
    if (read_commit_generation(img, commit_a, &gen_a) != 0 ||
        read_commit_generation(img, commit_b, &gen_b) != 0) {
        return -1;
    }
    uint64_t commit_newer = (gen_b > gen_a) ? commit_b : commit_a;
    uint64_t commit_older = (commit_newer == commit_a) ? commit_b : commit_a;

    if (copy_file(img, img_tie) != 0) return -1;
    if (copy_block(img_tie, commit_newer, commit_older) != 0) return -1; /* equal generation, both valid */
    if (set_active_commit_slot_hint(img_tie, 0) != 0) return -1;
    if (s64_fs_open(&fs, img_tie) != 0) return -1;
    if (s64_fs_validate(&fs) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    s64_fs_close(&fs);
    if (set_active_commit_slot_hint(img_tie, 1) != 0) return -1;
    if (s64_fs_open(&fs, img_tie) != 0) return -1;
    if (s64_fs_validate(&fs) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    s64_fs_close(&fs);

    if (copy_file(img, img_a_bad) != 0) return -1;
    if (poison_block_byte(img_a_bad, commit_older) != 0) return -1;
    if (open_loaded(&fs, &vfs, img_a_bad) != 0) return -1;
    if (expect_read(&vfs, "/k1/p", "new") != 0) {
        close_loaded(&fs, &vfs);
        return -1;
    }
    close_loaded(&fs, &vfs);

    if (copy_file(img, img_both_bad) != 0) return -1;
    if (poison_block_byte(img_both_bad, commit_a) != 0 ||
        poison_block_byte(img_both_bad, commit_b) != 0) {
        return -1;
    }
    errno = 0;
    if (s64_fs_open(&fs, img_both_bad) == 0 || errno != EIO) {
        if (fs.fd >= 0) s64_fs_close(&fs);
        return -1;
    }

    unlink(img);
    unlink(img_a_bad);
    unlink(img_both_bad);
    unlink(img_tie);
    return 0;
}

static int run_killshot3_append_growth_test(void) {
    const char *step = "create /k3/f";
    char img[160];
    snprintf(img, sizeof(img), "/tmp/slim64_phase7_k3_%lu.img", (unsigned long)getuid());
    unlink(img);
    if (s64_fs_format(img, 4096) != 0) return -1;

    s64_fs fs;
    s64_vfs vfs;
    if (s64_fs_open(&fs, img) != 0) return -1;
    uint64_t root_block = 0;
    if (s64_fs_alloc_block(&fs, &root_block) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    uint8_t root[S64_BLOCK_DATA_SIZE];
    memset(root, 0, sizeof(root));
    size_t roff = 0, rw = 0;
    if (s64_dirent_pack(root + roff, sizeof(root) - roff, 1, 2, ".", &rw) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    roff += rw;
    if (s64_dirent_pack(root + roff, sizeof(root) - roff, 1, 2, "..", &rw) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    roff += rw;
    s64_disk_inode root_ino;
    memset(&root_ino, 0, sizeof(root_ino));
    root_ino.mode = (uint16_t)(S_IFDIR | 0755);
    root_ino.links = 2;
    root_ino.size = roff;
    root_ino.first_block = root_block;
    /* flush dirty dirs before checkpoint — required by durability contract */
    if (s64_fs_write_data_block(&fs, root_block, root, roff) != 0 ||
        s64_fs_write_inode(&fs, 1, &root_ino) != 0 ||
        s64_fs_checkpoint(&fs) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    s64_fs_close(&fs);

    if (open_loaded(&fs, &vfs, img) != 0) {
        fprintf(stderr, "[k3] open_loaded failed errno=%d\n", errno);
        return -1;
    }

    if (s64_vfs_mkdir_disk(&vfs, &fs, "/k3") != 0) goto fail;
    if (s64_vfs_write_file_disk(&vfs, &fs, "/k3/f", "", 0) != 0) goto fail;

    size_t exp_cap = 64u * 1024u;
    uint8_t *expected = (uint8_t *)malloc(exp_cap);
    uint8_t *got = (uint8_t *)malloc(exp_cap);
    if (!expected || !got) goto fail_buf;
    size_t exp_len = 0;
    s64_inode *f = s64_vfs_resolve_path(&vfs, "/k3/f");
    if (!f) goto fail_buf;
    s64_disk_inode din;
    if (s64_fs_read_inode(&fs, f->ino, &din) != 0) goto fail_buf;

    uint64_t free_prev = 0;
    step = "count free 0";
    if (s64_fs_count_free_blocks(&fs, &free_prev) != 0) goto fail_buf;

    uint8_t a[100];
    memset(a, 'A', sizeof(a));
    step = "append A";
    s64_extent_rec before[S64_EXT_TOTAL_MAX], after[S64_EXT_TOTAL_MAX];
    uint16_t before_count = 0, after_count = 0;
    uint64_t before_overflow = 0, after_overflow = 0;
    memset(before, 0, sizeof(before));
    memset(after, 0, sizeof(after));
    if (s64_extent_map_decode(&fs, &din, before, &before_count, &before_overflow) != 0) goto fail_buf;
    if (s64_vfs_write_file_at_disk(&vfs, &fs, "/k3/f", a, sizeof(a), 0) != 0) goto fail_buf;
    if (s64_fs_read_inode(&fs, f->ino, &din) != 0) goto fail_buf;
    if (s64_extent_map_decode(&fs, &din, after, &after_count, &after_overflow) != 0) goto fail_buf;
    if (after_count < before_count) goto fail_buf;
    for (uint16_t i = 0; i < before_count; ++i) {
        if (after[i].start != before[i].start) goto fail_buf;
        if (i + 1u < before_count) {
            if (after[i].len != before[i].len) goto fail_buf;
        } else {
            if (after[i].len < before[i].len) goto fail_buf;
        }
    }
    memcpy(expected + exp_len, a, sizeof(a));
    exp_len += sizeof(a);
    uint64_t free_after = 0;
    step = "count free A";
    if (s64_fs_count_free_blocks(&fs, &free_after) != 0) goto fail_buf;
    if (free_after > free_prev) goto fail_buf;
    free_prev = free_after;

    uint8_t b[50];
    memset(b, 'B', sizeof(b));
    step = "append B";
    memset(before, 0, sizeof(before));
    memset(after, 0, sizeof(after));
    if (s64_fs_read_inode(&fs, f->ino, &din) != 0) goto fail_buf;
    if (s64_extent_map_decode(&fs, &din, before, &before_count, &before_overflow) != 0) goto fail_buf;
    if (s64_vfs_write_file_at_disk(&vfs, &fs, "/k3/f", b, sizeof(b), (off_t)exp_len) != 0) goto fail_buf;
    if (s64_fs_read_inode(&fs, f->ino, &din) != 0) goto fail_buf;
    if (s64_extent_map_decode(&fs, &din, after, &after_count, &after_overflow) != 0) goto fail_buf;
    if (after_count < before_count) goto fail_buf;
    for (uint16_t i = 0; i < before_count; ++i) {
        if (after[i].start != before[i].start) goto fail_buf;
        if (i + 1u < before_count) {
            if (after[i].len != before[i].len) goto fail_buf;
        } else {
            if (after[i].len < before[i].len) goto fail_buf;
        }
    }
    memcpy(expected + exp_len, b, sizeof(b));
    exp_len += sizeof(b);
    step = "count free B";
    if (s64_fs_count_free_blocks(&fs, &free_after) != 0) goto fail_buf;
    if (free_after > free_prev) goto fail_buf;
    free_prev = free_after;

    for (int i = 0; i < 5; ++i) {
        uint8_t chunk[S64_BLOCK_DATA_SIZE];
        memset(chunk, (uint8_t)('0' + i), sizeof(chunk));
        step = "append chunk";
        memset(before, 0, sizeof(before));
        memset(after, 0, sizeof(after));
        if (s64_fs_read_inode(&fs, f->ino, &din) != 0) goto fail_buf;
        if (s64_extent_map_decode(&fs, &din, before, &before_count, &before_overflow) != 0) goto fail_buf;
        if (s64_vfs_write_file_at_disk(&vfs, &fs, "/k3/f", chunk, sizeof(chunk), (off_t)exp_len) != 0) {
            goto fail_buf;
        }
        if (s64_fs_read_inode(&fs, f->ino, &din) != 0) goto fail_buf;
        if (s64_extent_map_decode(&fs, &din, after, &after_count, &after_overflow) != 0) goto fail_buf;
        if (after_count < before_count) goto fail_buf;
        for (uint16_t j = 0; j < before_count; ++j) {
            if (after[j].start != before[j].start) goto fail_buf;
            if (j + 1u < before_count) {
                if (after[j].len != before[j].len) goto fail_buf;
            } else {
                if (after[j].len < before[j].len) goto fail_buf;
            }
        }
        memcpy(expected + exp_len, chunk, sizeof(chunk));
        exp_len += sizeof(chunk);

        step = "count free chunk";
        if (s64_fs_count_free_blocks(&fs, &free_after) != 0) goto fail_buf;
        if (free_after > free_prev) goto fail_buf;
        free_prev = free_after;

        char pad_path[64];
        snprintf(pad_path, sizeof(pad_path), "/k3/pad%d", i);
        step = "create pad";
        if (s64_vfs_write_file_disk(&vfs, &fs, pad_path, chunk, sizeof(chunk)) != 0) goto fail_buf;
    }

    step = "resolve /k3/f";
    if (!f) goto fail_buf;
    step = "read inode";
    if (s64_fs_read_inode(&fs, f->ino, &din) != 0) goto fail_buf;
    s64_extent_rec rec[S64_EXT_TOTAL_MAX];
    uint16_t count = 0;
    uint64_t overflow_block = 0;
    step = "decode extents";
    if (s64_extent_map_decode(&fs, &din, rec, &count, &overflow_block) != 0) goto fail_buf;
    step = "overflow assert";
    if (count <= S64_EXT_INLINE_MAX || overflow_block == 0) goto fail_buf;

    step = "readback";
    ssize_t nr = s64_vfs_read_file_at(&vfs, "/k3/f", got, exp_len, 0);
    if (nr != (ssize_t)exp_len) goto fail_buf;
    step = "memcmp";
    if (memcmp(got, expected, exp_len) != 0) goto fail_buf;

    free(expected);
    free(got);
    close_loaded(&fs, &vfs);
    unlink(img);
    return 0;

fail_buf:
    fprintf(stderr, "[k3] failure at step: %s errno=%d\n", step, errno);
    free(expected);
    free(got);
fail:
    close_loaded(&fs, &vfs);
    unlink(img);
    return -1;
}

static int read_vmrss_kb(uint64_t *out_kb) {
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return -1;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "VmRSS:", 6) == 0) {
            const char *p = line + 6;
            while (*p && !isdigit((unsigned char)*p)) p++;
            if (!*p) break;
            *out_kb = strtoull(p, NULL, 10);
            fclose(f);
            return 0;
        }
    }
    fclose(f);
    return -1;
}

static int run_rmdir_remount_regression_test(void) {
    char img[160];
    snprintf(img, sizeof(img), "/tmp/slim64_phase7_k4rm_%lu.img", (unsigned long)getuid());
    unlink(img);
    if (s64_fs_format(img, 1024) != 0) return -1;

    s64_fs fs;
    s64_vfs vfs;
    if (s64_fs_open(&fs, img) != 0) return -1;
    uint64_t root_block = 0;
    if (s64_fs_alloc_block(&fs, &root_block) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    uint8_t root[S64_BLOCK_DATA_SIZE];
    memset(root, 0, sizeof(root));
    size_t off = 0, w = 0;
    if (s64_dirent_pack(root + off, sizeof(root) - off, 1, 2, ".", &w) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    off += w;
    if (s64_dirent_pack(root + off, sizeof(root) - off, 1, 2, "..", &w) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    off += w;
    s64_disk_inode root_ino;
    memset(&root_ino, 0, sizeof(root_ino));
    root_ino.mode = (uint16_t)(S_IFDIR | 0755);
    root_ino.links = 2;
    root_ino.size = off;
    root_ino.first_block = root_block;
    /* flush dirty dirs before checkpoint — required by durability contract */
    if (s64_fs_write_data_block(&fs, root_block, root, off) != 0 ||
        s64_fs_write_inode(&fs, 1, &root_ino) != 0 ||
        s64_fs_checkpoint(&fs) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    s64_fs_close(&fs);
    if (open_loaded(&fs, &vfs, img) != 0) return -1;
    if (s64_vfs_mkdir_disk(&vfs, &fs, "/testdir") != 0) goto fail;
    if (s64_vfs_write_file_disk(&vfs, &fs, "/testdir/file1", "x", 1) != 0) goto fail;
    if (s64_vfs_flush_all_dirty_dirs(&vfs, &fs) != 0) goto fail;
    /* flush dirty dirs before checkpoint — required by durability contract */
    if (s64_fs_checkpoint(&fs) != 0) goto fail;
    close_loaded(&fs, &vfs);

    if (open_loaded(&fs, &vfs, img) != 0) return -1;
    s64_inode *dir = s64_vfs_resolve_path(&vfs, "/testdir");
    if (!dir) goto fail;
    if (dir->child_count != 1) goto fail;
    errno = 0;
    if (s64_vfs_rmdir_disk(&vfs, &fs, "/testdir") >= 0 || errno != ENOTEMPTY) goto fail;
    close_loaded(&fs, &vfs);
    unlink(img);
    return 0;
fail:
    close_loaded(&fs, &vfs);
    unlink(img);
    return -1;
}

static int run_rss_guards(void) {
    char img[160];
    snprintf(img, sizeof(img), "/tmp/slim64_phase7_rss_%lu.img", (unsigned long)getuid());
    unlink(img);
    if (s64_fs_format(img, 32768) != 0) return -1;
    s64_fs fs;
    s64_vfs vfs;
    if (s64_fs_open(&fs, img) != 0) return -1;
    uint64_t root_block = 0;
    if (s64_fs_alloc_block(&fs, &root_block) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    uint8_t root[S64_BLOCK_DATA_SIZE];
    memset(root, 0, sizeof(root));
    size_t off = 0, w = 0;
    if (s64_dirent_pack(root + off, sizeof(root) - off, 1, 2, ".", &w) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    off += w;
    if (s64_dirent_pack(root + off, sizeof(root) - off, 1, 2, "..", &w) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    off += w;
    s64_disk_inode root_ino;
    memset(&root_ino, 0, sizeof(root_ino));
    root_ino.mode = (uint16_t)(S_IFDIR | 0755);
    root_ino.links = 2;
    root_ino.size = off;
    root_ino.first_block = root_block;
    /* flush dirty dirs before checkpoint — required by durability contract */
    if (s64_fs_write_data_block(&fs, root_block, root, off) != 0 ||
        s64_fs_write_inode(&fs, 1, &root_ino) != 0 ||
        s64_fs_checkpoint(&fs) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    s64_fs_close(&fs);
    if (open_loaded(&fs, &vfs, img) != 0) return -1;
    if (s64_vfs_mkdir_disk(&vfs, &fs, "/rss") != 0) goto fail;
    if (s64_vfs_write_file_disk(&vfs, &fs, "/rss/f", "", 0) != 0) goto fail;

    size_t chunk_sz = 1u * 1024u * 1024u;
    int chunks = 32; /* 32MB total */
    uint8_t *chunk = (uint8_t *)malloc(chunk_sz);
    if (!chunk) goto fail;
    memset(chunk, 'R', chunk_sz);

    uint64_t rss_first = 0, rss_last = 0;
    size_t data_off = 0;
    for (int i = 0; i < chunks; ++i) {
        if (s64_vfs_write_file_at_disk(&vfs, &fs, "/rss/f", chunk, chunk_sz, (off_t)data_off) != 0) {
            free(chunk);
            goto fail;
        }
        data_off += chunk_sz;
        uint64_t rss_kb = 0;
        if (read_vmrss_kb(&rss_kb) != 0) {
            free(chunk);
            goto fail;
        }
        if (i == 0) rss_first = rss_kb;
        rss_last = rss_kb;
    }
    free(chunk);
    if (rss_last > rss_first + 10u * 1024u) goto fail;

    for (int i = 0; i < 10; ++i) {
        char p[64];
        snprintf(p, sizeof(p), "/rss/mf%d", i);
        size_t sz = 5u * 1024u * 1024u;
        uint8_t *buf = (uint8_t *)malloc(sz);
        if (!buf) goto fail;
        memset(buf, (uint8_t)('a' + i), sz);
        if (s64_vfs_write_file_disk(&vfs, &fs, p, buf, sz) != 0) {
            free(buf);
            goto fail;
        }
        free(buf);
    }
    if (s64_vfs_flush_all_dirty_dirs(&vfs, &fs) != 0) goto fail;
    /* flush dirty dirs before checkpoint — required by durability contract */
    if (s64_fs_checkpoint(&fs) != 0) goto fail;
    close_loaded(&fs, &vfs);

    if (open_loaded(&fs, &vfs, img) != 0) return -1;
    uint64_t rss_mount_kb = 0;
    if (read_vmrss_kb(&rss_mount_kb) != 0) goto fail;
    uint64_t lower_kb = (uint64_t)(fs.sb.inode_count * sizeof(s64_inode)) / 1024u;
    uint64_t total_payload_kb = (uint64_t)(10u * 5u * 1024u); /* 50MB */
    if (rss_mount_kb <= lower_kb) goto fail;
    if (rss_mount_kb >= lower_kb + total_payload_kb) goto fail;

    close_loaded(&fs, &vfs);
    unlink(img);
    return 0;
fail:
    close_loaded(&fs, &vfs);
    unlink(img);
    return -1;
}

static int run_k3_reserved_ownership_test(void) {
    char img[160];
    snprintf(img, sizeof(img), "/tmp/slim64_phase7_k3reserved_%lu.img", (unsigned long)getuid());
    unlink(img);
    if (s64_fs_format(img, 512) != 0) return -1;
    s64_fs fs;
    if (s64_fs_open(&fs, img) != 0) return -1;

    s64_disk_inode fin;
    memset(&fin, 0, sizeof(fin));
    fin.mode = (uint16_t)(S_IFREG | 0644);
    fin.size = (uint64_t)(S64_BLOCK_DATA_SIZE * 3u);

    s64_extent_rec rec[2];
    memset(rec, 0, sizeof(rec));
    rec[0].start = fs.sb.alloc_start;
    rec[0].len = 2;
    rec[1].start = fs.sb.alloc_start + 10u;
    rec[1].len = 1;
    s64_extent_map_encode(&fin, rec, 2, 0);

    s64_disk_inode dir;
    memset(&dir, 0, sizeof(dir));
    dir.mode = (uint16_t)(S_IFDIR | 0755);
    s64_dirlog_head_set(&dir, 0xAABBCCDDEEFF0011ULL);
    if (s64_dirlog_head_get(&dir) != 0xAABBCCDDEEFF0011ULL) return -1;

    s64_extent_rec out[S64_EXT_TOTAL_MAX];
    uint16_t out_count = 0;
    uint64_t overflow = 0;
    int ok = 0;
    if (s64_extent_map_decode(&fs, &fin, out, &out_count, &overflow) == 0 &&
        out_count == 2 && overflow == 0 &&
        out[0].start == fs.sb.alloc_start && out[0].len == 2 &&
        out[1].start == fs.sb.alloc_start + 10u && out[1].len == 1) {
        ok = 1;
    }
    s64_fs_close(&fs);
    unlink(img);
    return ok ? 0 : -1;
}

static int run_k3_rename_replay_rules_test(void) {
    char img[160];
    snprintf(img, sizeof(img), "/tmp/slim64_phase7_k3rename_%lu.img", (unsigned long)getuid());
    unlink(img);
    if (s64_fs_format(img, 1024) != 0) return -1;

    s64_fs fs;
    if (s64_fs_open(&fs, img) != 0) return -1;
    uint64_t root_block = 0;
    if (s64_fs_alloc_block(&fs, &root_block) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    uint8_t root[S64_BLOCK_DATA_SIZE];
    memset(root, 0, sizeof(root));
    size_t off = 0;
    size_t w = 0;
    if (s64_dirent_pack(root + off, sizeof(root) - off, 1, 2, ".", &w) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    off += w;
    if (s64_dirent_pack(root + off, sizeof(root) - off, 1, 2, "..", &w) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    off += w;
    s64_disk_inode root_ino;
    memset(&root_ino, 0, sizeof(root_ino));
    root_ino.mode = (uint16_t)(S_IFDIR | 0755);
    root_ino.links = 2;
    root_ino.size = off;
    root_ino.first_block = root_block;
    if (s64_fs_write_data_block(&fs, root_block, root, off) != 0 ||
        s64_fs_write_inode(&fs, 1, &root_ino) != 0 ||
        s64_fs_checkpoint(&fs) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    s64_fs_close(&fs);

    s64_vfs vfs;
    if (open_loaded(&fs, &vfs, img) != 0) return -1;
    if (s64_vfs_mkdir_disk(&vfs, &fs, "/d") != 0) goto fail;
    if (s64_vfs_write_file_disk(&vfs, &fs, "/d/a", "x", 1) != 0) goto fail;
    if (s64_vfs_flush_all_dirty_dirs(&vfs, &fs) != 0) goto fail;
    if (s64_fs_checkpoint(&fs) != 0) goto fail;

    s64_inode *dir = s64_vfs_resolve_path(&vfs, "/d");
    s64_inode *a = s64_vfs_resolve_path(&vfs, "/d/a");
    if (!dir || !a) goto fail;
    if (s64_dirlog_append_record(&fs, dir->ino, 100, a->ino, S64_DIROP_RENAME_FROM, "a", 0, NULL) != 0) goto fail;
    close_loaded(&fs, &vfs);

    if (open_loaded(&fs, &vfs, img) != 0) return -1;
    if (!s64_vfs_resolve_path(&vfs, "/d/a")) goto fail;
    if (s64_vfs_resolve_path(&vfs, "/d/x")) goto fail;
    dir = s64_vfs_resolve_path(&vfs, "/d");
    a = s64_vfs_resolve_path(&vfs, "/d/a");
    if (!dir || !a) goto fail;
    if (s64_dirlog_append_record(&fs, dir->ino, 101, a->ino, S64_DIROP_RENAME_TO, "x", 0, NULL) != 0) goto fail;
    close_loaded(&fs, &vfs);

    if (open_loaded(&fs, &vfs, img) != 0) return -1;
    if (!s64_vfs_resolve_path(&vfs, "/d/a")) goto fail;
    if (s64_vfs_resolve_path(&vfs, "/d/x")) goto fail;
    dir = s64_vfs_resolve_path(&vfs, "/d");
    a = s64_vfs_resolve_path(&vfs, "/d/a");
    if (!dir || !a) goto fail;
    if (s64_dirlog_append_record(&fs, dir->ino, 102, a->ino, S64_DIROP_RENAME_FROM, "a", 0, NULL) != 0) goto fail;
    if (s64_dirlog_append_record(&fs, dir->ino, 102, a->ino, S64_DIROP_RENAME_TO, "x", 0, NULL) != 0) goto fail;
    close_loaded(&fs, &vfs);

    if (open_loaded(&fs, &vfs, img) != 0) return -1;
    if (s64_vfs_resolve_path(&vfs, "/d/a")) goto fail;
    if (!s64_vfs_resolve_path(&vfs, "/d/x")) goto fail;

    close_loaded(&fs, &vfs);
    unlink(img);
    return 0;
fail:
    close_loaded(&fs, &vfs);
    unlink(img);
    return -1;
}

int main(void) {
    if (sizeof(s64_disk_inode) != S64_INODE_SIZE) return fail("disk inode ABI size");
    if (run_dirent_corruption_checks() != 0) return fail("dirent corruption checks");

    char img_buf[128];
    snprintf(img_buf, sizeof(img_buf), "/tmp/slim64_phase7_%lu.img", (unsigned long)getuid());
    const char *img = img_buf;
    unlink(img);

    if (s64_fs_format(img, 1024) != 0) return fail("format");

    s64_fs fs;
    if (s64_fs_open(&fs, img) != 0) return fail("open after format");

    uint64_t root_block = 0;
    if (s64_fs_alloc_block(&fs, &root_block) != 0) return fail("alloc root");

    uint8_t root[S64_BLOCK_DATA_SIZE];
    memset(root, 0, sizeof(root));
    size_t off = 0;
    size_t written = 0;
    if (s64_dirent_pack(root + off, sizeof(root) - off, 1, 2, ".", &written) != 0) return fail("pack dot");
    off += written;
    if (s64_dirent_pack(root + off, sizeof(root) - off, 1, 2, "..", &written) != 0) return fail("pack dotdot");
    off += written;

    s64_disk_inode root_ino;
    memset(&root_ino, 0, sizeof(root_ino));
    root_ino.mode = (uint16_t)(S_IFDIR | 0755);
    root_ino.links = 2;
    root_ino.size = off;
    root_ino.first_block = root_block;
    if (s64_fs_write_data_block(&fs, root_block, root, off) != 0) return fail("write root block");
    if (s64_fs_write_inode(&fs, 1, &root_ino) != 0) return fail("write root inode");
    /* flush dirty dirs before checkpoint — required by durability contract */
    if (s64_fs_checkpoint(&fs) != 0) return fail("checkpoint root");
    s64_fs_close(&fs);

    s64_vfs vfs;
    if (open_loaded(&fs, &vfs, img) != 0) return fail("load formatted image");
    if (!s64_vfs_resolve_path(&vfs, "/")) return fail("resolve root");
    {
        uint64_t run = 0;
        if (s64_fs_mark_run(&fs, fs.sb.alloc_start, 1) != 0) return fail("mark used at alloc_start");
        if (s64_fs_find_run(&fs, 1, &run) != 0) return fail("find_run after used head");
        if (run == fs.sb.alloc_start) return fail("find_run skipped used head");
        if (s64_fs_alloc_run(&fs, 1, &run) != 0) return fail("alloc_run after used head");
        if (run == fs.sb.alloc_start) return fail("alloc_run skipped used head");
    }

    if (s64_vfs_mkdir_disk(&vfs, &fs, "/d") != 0) return fail("mkdir /d");
    if (s64_vfs_write_file_disk(&vfs, &fs, "/d/a", "hello", 5) != 0) return fail("create/write /d/a");
    if (s64_vfs_write_file_disk(&vfs, &fs, "/d/empty", "", 0) != 0) return fail("create /d/empty");
    if (s64_vfs_open(&vfs, "/d/a", 0) != 0) return fail("open file");
    errno = 0;
    if (s64_vfs_open(&vfs, "/missing", 0) >= 0 || errno != ENOENT) return fail("open ENOENT");
    errno = 0;
    if (s64_vfs_open(&vfs, "/d", 0) >= 0 || errno != EISDIR) return fail("open EISDIR");
    readdir_collect col = {0};
    if (s64_vfs_readdir(&vfs, "/d", readdir_collect_cb, &col) != 0) return fail("readdir /d");
    if (!has_name(&col, ".") || !has_name(&col, "..") || !has_name(&col, "a")) return fail("readdir names");
    errno = 0;
    if (s64_vfs_readdir(&vfs, "/missing", readdir_collect_cb, &col) >= 0 || errno != ENOENT) return fail("readdir ENOENT");
    errno = 0;
    if (s64_vfs_readdir(&vfs, "/d/a", readdir_collect_cb, &col) >= 0 || errno != ENOTDIR) return fail("readdir ENOTDIR");
    if (s64_vfs_write_file_at_disk(&vfs, &fs, "/d/a", " world", 6, 5) != 0) return fail("append /d/a");
    {
        s64_inode *app = s64_vfs_resolve_path(&vfs, "/d/a");
        if (!app || app->size != 11) return fail("append updates size");
        if (app->data != NULL) return fail("append invalidates in-memory payload cache");
    }
    errno = 0;
    if (s64_vfs_write_file_at_disk(&vfs, &fs, "/d", "x", 1, 0) >= 0 || errno != EISDIR) {
        return fail("write dir EISDIR");
    }
    if (expect_getattr_file(&vfs, "/d/a", 11) != 0) return fail("getattr file /d/a");
    if (expect_getattr_dir(&vfs, "/d") != 0) return fail("getattr dir /d");
    errno = 0;
    {
        struct stat st;
        if (s64_vfs_getattr(&vfs, "/missing", &st) >= 0 || errno != ENOENT) {
            return fail("getattr ENOENT");
        }
    }
    if (expect_read(&vfs, "/d/a", "hello world") != 0) return fail("read /d/a");
    if (s64_vfs_write_file_disk(&vfs, &fs, "/d/b1", "orig", 4) != 0) return fail("create /d/b1");
    {
        s64_inode *b1 = s64_vfs_resolve_path(&vfs, "/d/b1");
        if (!b1) return fail("resolve /d/b1");
        if (poison_old_mapping_for_postcommit_free_failure(&fs, b1->ino) != 0) {
            return fail("poison file inode map");
        }
        if (s64_vfs_write_file_disk(&vfs, &fs, "/d/b1", "new", 3) != 0) {
            return fail("post-commit free failure on file write");
        }
        if (expect_read(&vfs, "/d/b1", "new") != 0) return fail("post-commit file content");
    }
    {
        s64_inode *dir_d = s64_vfs_resolve_path(&vfs, "/d");
        if (!dir_d) return fail("resolve /d for poison");
        if (poison_old_mapping_with_invalid_fallback(&fs, dir_d->ino) != 0) {
            return fail("poison dir inode map");
        }
        if (s64_vfs_write_file_disk(&vfs, &fs, "/d/postcommit", "ok", 2) != 0) {
            return fail("post-commit free failure on dir flush");
        }
        if (expect_read(&vfs, "/d/postcommit", "ok") != 0) return fail("post-commit dir flush content");
    }
    if (expect_read_at(&vfs, "/d/a", 6, "world") != 0) return fail("read at offset /d/a");
    if (expect_read_at_clipped(&vfs, "/d/a", 3, 6, "wor") != 0) return fail("read clipped /d/a");
    if (s64_vfs_read_file_at(&vfs, "/d/a", img_buf, sizeof(img_buf), 11) != 0) return fail("read eof /d/a");
    if (s64_vfs_read_file_at(&vfs, "/d/a", img_buf, sizeof(img_buf), 32) != 0) return fail("read past eof /d/a");
    errno = 0;
    if (s64_vfs_read_file_at(&vfs, "/d", img_buf, sizeof(img_buf), 0) >= 0 || errno != EISDIR) {
        return fail("read dir EISDIR");
    }
    if (s64_vfs_truncate_disk(&vfs, &fs, "/d/a", 5) != 0) return fail("truncate /d/a");
    if (expect_read(&vfs, "/d/a", "hello") != 0) return fail("read truncated /d/a");
    if (s64_vfs_truncate_disk(&vfs, &fs, "/d/a", 8) != 0) return fail("grow /d/a");

    s64_inode *a = s64_vfs_resolve_path(&vfs, "/d/a");
    if (!a || a->size != 8) return fail("grown size");
    if (expect_bytes(&vfs, "/d/a", "hello\0\0\0", 8) != 0) return fail("grown zero fill");
    if (!s64_vfs_resolve_path(&vfs, "/d//a")) return fail("repeated slash resolve");

    if (s64_vfs_write_file_at_disk(&vfs, &fs, "/d/a", "", 0, 3) != 0) return fail("zero-length write");
    a = s64_vfs_resolve_path(&vfs, "/d/a");
    if (!a || a->size != 8) return fail("zero-length write size");
    if (expect_bytes(&vfs, "/d/a", "hello\0\0\0", 8) != 0) return fail("zero-length write unchanged");
    if (s64_vfs_write_file_at_disk(&vfs, &fs, "/d/a", "", 0, 99) != 0)
        return fail("zero-length write past EOF");
    if (a->size != 8) return fail("zero-length write past EOF changed size");

    if (s64_vfs_write_file_at_disk(&vfs, &fs, "/d/a", "Z", 1, 12) != 0) return fail("sparse write");
    a = s64_vfs_resolve_path(&vfs, "/d/a");
    if (!a || a->size != 13) return fail("sparse size");
    if (expect_bytes(&vfs, "/d/a", "hello\0\0\0\0\0\0\0Z", 13) != 0) return fail("sparse zero fill");

    if (s64_vfs_truncate_disk(&vfs, &fs, "/d/a", 0) != 0) return fail("truncate zero");
    if (expect_read(&vfs, "/d/a", "") != 0) return fail("truncate zero readback");
    if (s64_vfs_truncate_disk(&vfs, &fs, "/d/a", 8) != 0) return fail("regrow zero");
    a = s64_vfs_resolve_path(&vfs, "/d/a");
    if (!a || a->size != 8) return fail("regrow size");
    if (expect_bytes(&vfs, "/d/a", "\0\0\0\0\0\0\0\0", 8) != 0) return fail("regrow zero fill");

    if (s64_vfs_write_file_disk(&vfs, &fs, "/d/src", "src", 3) != 0) return fail("create /d/src");
    if (s64_vfs_write_file_disk(&vfs, &fs, "/d/dst", "dst", 3) != 0) return fail("create /d/dst");
    errno = 0;
    if (s64_vfs_rename_disk(&vfs, &fs, "/d/src", "/d/dst", 1u) >= 0 || errno != EEXIST) {
        return fail("rename noreplace EEXIST");
    }
    if (expect_read(&vfs, "/d/src", "src") != 0) return fail("rename failure keeps source");
    if (expect_read(&vfs, "/d/dst", "dst") != 0) return fail("rename failure keeps target");
    {
        uint64_t used0 = 0, used1 = 0;
        if (s64_fs_count_used_inodes(&fs, &used0) != 0) return fail("count inodes before overwrite");
        if (s64_vfs_write_file_disk(&vfs, &fs, "/d/reclaim-src", "s", 1) != 0 ||
            s64_vfs_write_file_disk(&vfs, &fs, "/d/reclaim-dst", "d", 1) != 0)
            return fail("create overwrite reclaim fixtures");
        if (s64_vfs_rename_disk(&vfs, &fs, "/d/reclaim-src", "/d/reclaim-dst", 0) != 0)
            return fail("rename overwrite reclaim");
        if (s64_fs_count_used_inodes(&fs, &used1) != 0 || used1 != used0 + 1u)
            return fail("rename overwrite leaked target inode");
        if (s64_vfs_unlink_disk(&vfs, &fs, "/d/reclaim-dst") != 0)
            return fail("unlink overwrite reclaim fixture");
    }

    errno = 0;
    if (s64_vfs_rename_disk(&vfs, &fs, "/d/missing", "/d/new", 0) >= 0 || errno != ENOENT) {
        return fail("rename missing source ENOENT");
    }
    errno = 0;
    if (s64_vfs_rename_disk(&vfs, &fs, "/d/src", "/d/a/child", 0) >= 0 || errno != ENOTDIR) {
        return fail("rename file parent ENOTDIR");
    }
    if (s64_vfs_rename_disk(&vfs, &fs, "/d/src", "/d/src", 0) != 0) {
        return fail("rename same path");
    }

    if (s64_vfs_mkdir_disk(&vfs, &fs, "/d/nonempty") != 0) return fail("mkdir /d/nonempty");
    if (s64_vfs_write_file_disk(&vfs, &fs, "/d/nonempty/file", "x", 1) != 0) return fail("create /d/nonempty/file");
    errno = 0;
    if (s64_vfs_rmdir_disk(&vfs, &fs, "/d/nonempty") >= 0 || errno != ENOTEMPTY) {
        return fail("rmdir non-empty ENOTEMPTY");
    }
    if (!s64_vfs_resolve_path(&vfs, "/d/nonempty/file")) return fail("rmdir failure preserves dir");

    errno = 0;
    if (s64_vfs_mkdir_disk(&vfs, &fs, "/d") >= 0 || errno != EEXIST) {
        return fail("mkdir existing EEXIST");
    }
    if (!s64_vfs_resolve_path(&vfs, "/d/a")) return fail("mkdir existing no mutation");

    errno = 0;
    if (s64_vfs_mkdir_disk(&vfs, &fs, "/d/a/child") >= 0 || errno != ENOTDIR) {
        return fail("mkdir under file ENOTDIR");
    }

    if (s64_vfs_symlink_disk(&vfs, &fs, "target1", "/d/link") != 0) return fail("create symlink");
    errno = 0;
    if (s64_vfs_symlink_disk(&vfs, &fs, "target2", "/d/link") >= 0 || errno != EEXIST) {
        return fail("symlink existing EEXIST");
    }
    char lbuf[32];
    ssize_t ln = s64_vfs_readlink_disk(&vfs, "/d/link", lbuf, sizeof(lbuf));
    if (ln != 7 || memcmp(lbuf, "target1", 7) != 0) return fail("symlink existing no mutation");
    {
        char exact[8];
        memset(exact, 'z', sizeof(exact));
        ln = s64_vfs_readlink_disk(&vfs, "/d/link", exact, sizeof(exact));
        if ((size_t)ln < sizeof(exact)) exact[ln] = '\0';
        if (ln != 7 || exact[7] != '\0' || memcmp(exact, "target1", 7) != 0) {
            return fail("readlink exact-fit nul");
        }
        char clipped[4];
        memset(clipped, 'q', sizeof(clipped));
        ln = s64_vfs_readlink_disk(&vfs, "/d/link", clipped, sizeof(clipped));
        if ((size_t)ln < sizeof(clipped)) clipped[ln] = '\0';
        if (ln != 3 || clipped[3] != '\0' || memcmp(clipped, "tar", 3) != 0) {
            return fail("readlink clipped nul");
        }
    }
    errno = 0;
    if (s64_vfs_readlink_disk(&vfs, "/d/a", lbuf, sizeof(lbuf)) >= 0 || errno != EINVAL) {
        return fail("readlink non-symlink EINVAL");
    }

    errno = 0;
    if (s64_vfs_unlink_disk(&vfs, &fs, "/d/missing") >= 0 || errno != ENOENT) {
        return fail("unlink missing ENOENT");
    }
    errno = 0;
    if (s64_vfs_unlink_disk(&vfs, &fs, "/d") >= 0 || errno != EISDIR) {
        return fail("unlink directory EISDIR");
    }

    if (s64_vfs_write_file_disk(&vfs, &fs, "/d/twice", "x", 1) != 0) return fail("create /d/twice");
    if (s64_vfs_unlink_disk(&vfs, &fs, "/d/twice") != 0) return fail("unlink /d/twice first");
    errno = 0;
    if (s64_vfs_unlink_disk(&vfs, &fs, "/d/twice") >= 0 || errno != ENOENT) {
        return fail("double unlink ENOENT");
    }

    char longname[S64_NAME_MAX + 2u];
    memset(longname, 'n', sizeof(longname));
    longname[S64_NAME_MAX + 1u] = '\0';
    char longpath[320];
    snprintf(longpath, sizeof(longpath), "/d/%s", longname);
    errno = 0;
    if (s64_vfs_write_file_disk(&vfs, &fs, longpath, "x", 1) >= 0 || errno != ENAMETOOLONG) {
        return fail("overlong name ENAMETOOLONG");
    }
    {
        char overseg[257];
        memset(overseg, 'p', sizeof(overseg) - 1u);
        overseg[sizeof(overseg) - 1u] = '\0';
        char badpath[320];
        struct stat st;
        snprintf(badpath, sizeof(badpath), "/d/%s/x", overseg);
        errno = 0;
        if (s64_vfs_getattr(&vfs, badpath, &st) >= 0 || errno != ENAMETOOLONG) {
            return fail("overlong path segment ENAMETOOLONG");
        }
    }

    char longtarget[S64_BLOCK_DATA_SIZE + 2u];
    memset(longtarget, 't', sizeof(longtarget));
    longtarget[S64_BLOCK_DATA_SIZE + 1u] = '\0';
    errno = 0;
    if (s64_vfs_symlink_disk(&vfs, &fs, longtarget, "/d/longlink") >= 0 || errno != ENAMETOOLONG) {
        return fail("overlong symlink target ENAMETOOLONG");
    }

    errno = 0;
    if (s64_vfs_open(NULL, "/d/a", 0) >= 0 || errno != EINVAL) {
        return fail("invalid input EINVAL");
    }
    if (s64_vfs_mkdir_disk(&vfs, &fs, "/") != 0) return fail("mkdir root");
    errno = 0;
    if (s64_vfs_unlink_disk(&vfs, &fs, "/") >= 0 || errno != EISDIR) {
        return fail("unlink root EISDIR");
    }
    errno = 0;
    if (s64_vfs_rmdir_disk(&vfs, &fs, "/") >= 0 || errno != EINVAL) {
        return fail("rmdir root EINVAL");
    }

    if (s64_vfs_chmod_disk(&vfs, &fs, "/d/a", 0600) != 0) return fail("chmod");
    if (s64_vfs_chown_disk(&vfs, &fs, "/d/a", 123, 456) != 0) return fail("chown");
    if (s64_vfs_chown_disk(&vfs, &fs, "/d/a", UINT32_MAX, 789) != 0) return fail("chown uid sentinel");
    {
        struct stat st;
        if (s64_vfs_getattr(&vfs, "/d/a", &st) != 0 || st.st_uid != 123 || st.st_gid != 789)
            return fail("chown uid sentinel changed owner");
    }
    if (s64_vfs_utime_disk(&vfs, &fs, "/d/a", 1000, 2000) != 0) return fail("utime");
    if (s64_vfs_flush_all_dirty_dirs(&vfs, &fs) != 0) return fail("flush dirty dirs");
    /* flush dirty dirs before checkpoint — required by durability contract */
    if (s64_fs_checkpoint(&fs) != 0) return fail("checkpoint");
    close_loaded(&fs, &vfs);

    if (open_loaded(&fs, &vfs, img) != 0) return fail("reload image");
    a = s64_vfs_resolve_path(&vfs, "/d/a");
    if (!a || a->size != 8) return fail("reload /d/a");
    if (a->data != NULL) return fail("reload /d/a payload should be disk-backed");
    {
        char zeros[8];
        memset(zeros, 0, sizeof(zeros));
        char got[8];
        ssize_t n = s64_vfs_read_file_at(&vfs, "/d/a", got, sizeof(got), 0);
        if (n != 8 || memcmp(got, zeros, sizeof(zeros)) != 0) return fail("reload /d/a disk read");
    }
    {
        s64_inode *empty = s64_vfs_resolve_path(&vfs, "/d/empty");
        if (!empty) return fail("reload /d/empty");
        if (empty->data != NULL || empty->size != 0) return fail("reload /d/empty metadata");
        if (s64_vfs_read_file_at(&vfs, "/d/empty", img_buf, sizeof(img_buf), 0) != 0) {
            return fail("reload /d/empty read eof");
        }
    }
    {
        char lbuf2[32];
        ssize_t ln2 = s64_vfs_readlink_disk(&vfs, "/d/link", lbuf2, sizeof(lbuf2));
        if (ln2 != 7 || memcmp(lbuf2, "target1", 7) != 0) return fail("reload symlink readlink");
    }
    s64_disk_inode din;
    if (s64_fs_read_inode(&fs, a->ino, &din) != 0) return fail("read metadata inode");
    if ((din.mode & 07777u) != 0600u || din.uid != 123u || din.gid != 789u ||
        din.atime_sec != 1000u || din.mtime_sec != 2000u) {
        fprintf(stderr, "metadata mismatch\n");
        return 1;
    }

    if (s64_vfs_unlink_disk(&vfs, &fs, "/d/src") != 0) return fail("teardown unlink /d/src");
    if (s64_vfs_unlink_disk(&vfs, &fs, "/d/dst") != 0) return fail("teardown unlink /d/dst");
    if (s64_vfs_unlink_disk(&vfs, &fs, "/d/link") != 0) return fail("teardown unlink /d/link");
    if (s64_vfs_unlink_disk(&vfs, &fs, "/d/b1") != 0) return fail("teardown unlink /d/b1");
    if (s64_vfs_unlink_disk(&vfs, &fs, "/d/postcommit") != 0) return fail("teardown unlink /d/postcommit");
    if (s64_vfs_unlink_disk(&vfs, &fs, "/d/nonempty/file") != 0) return fail("teardown unlink /d/nonempty/file");
    if (s64_vfs_unlink_disk(&vfs, &fs, "/d/empty") != 0) return fail("teardown unlink /d/empty");
    if (s64_vfs_rmdir_disk(&vfs, &fs, "/d/nonempty") != 0) return fail("teardown rmdir /d/nonempty");

    if (s64_vfs_unlink_disk(&vfs, &fs, "/d/a") != 0) return fail("unlink /d/a");
    if (s64_vfs_resolve_path(&vfs, "/d/a")) {
        fprintf(stderr, "unlink left path resolvable\n");
        return 1;
    }
    if (s64_vfs_rmdir_disk(&vfs, &fs, "/d") != 0) return fail("rmdir /d");
    if (s64_vfs_resolve_path(&vfs, "/d")) {
        fprintf(stderr, "rmdir left path resolvable\n");
        return 1;
    }
    close_loaded(&fs, &vfs);
    if (run_getattr_inode_io_failure_test() != 0) return fail("getattr inode read EIO");
    if (run_killshot1_dual_commit_selection_test() != 0) return fail("killshot1 dual commit");
    if (run_killshot2_txn_classifier_test() != 0) return fail("killshot2 txn classifier");
    if (run_killshot3_append_growth_test() != 0) return fail("killshot3 append growth");
    if (run_k3_reserved_ownership_test() != 0) return fail("k3 reserved ownership");
    if (run_k3_rename_replay_rules_test() != 0) return fail("k3 rename replay rules");
    if (run_rmdir_remount_regression_test() != 0) return fail("rmdir remount regression");
    const char *rss_test = getenv("S64_RSS_TEST");
    if (rss_test && strcmp(rss_test, "0") != 0) {
        if (run_rss_guards() != 0) return fail("rss guards");
    }

    printf("phase7 smoke ok\n");
    return 0;
}
