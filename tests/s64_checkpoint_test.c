// SPDX-License-Identifier: MIT
/* Run on a fresh, disposable image. No kernel mount is required. */
#define FUSE_USE_VERSION 35
#include <fuse.h>
#include <assert.h>
#include <errno.h>
#include "s64_vfs.h"

static struct fuse_context caller;
static int dispatch(const struct fuse_operations *ops, void *data);
static int fail_cleanup;
static int cleanup(s64_vfs *vfs, s64_fs *fs) {
    if (fail_cleanup) { errno = EIO; return -1; }
    return s64_vfs_truncate_all_dirlogs(vfs, fs);
}
#undef fuse_main
#define fuse_main(argc, argv, ops, data) dispatch(ops, data)
#define fuse_get_context() (&caller)
#define s64_vfs_truncate_all_dirlogs cleanup
#define main driver_main
#include "../src/slim64_fuse.c"
#undef main

static int phase;
static off_t expected_size;
static int listing(void *buf, const char *name, const struct stat *st,
                   off_t off, enum fuse_fill_dir_flags flags) {
    (void)name; (void)st; (void)flags;
    assert(off == 0); /* libfuse buffers the complete listing */
    ++*(int *)buf;
    return 0;
}

static int dispatch(const struct fuse_operations *ops, void *data) {
    caller.private_data = data;
    caller.pid = getpid();
    struct fuse_file_info file = {0}, marker = {0};
    struct statvfs space;
    struct stat st;
    if (phase == 3) {
        assert(ops->getattr("/movie", &st, NULL) == -ENOENT);
        assert(ops->getattr("/marker", &st, NULL) == 0);
        return 0;
    }
    if (phase == 0) {
        const struct timespec old[2] = {{123,0},{456,0}};
        assert(ops->utimens("/", old, NULL) == 0);
        assert(ops->create("/marker", 0644, &marker) == 0);
        assert(ops->getattr("/", &st, NULL) == 0 && st.st_mtime > 456);
        assert(ops->rename("/missing", "/missing", 0) == -ENOENT);
        assert(ops->rename("/marker", "/marker", 1) == -EEXIST);
        assert(ops->release("/marker", &marker) == 0);
        fail_cleanup = 1;
        assert(ops->fsyncdir && ops->fsyncdir("/", 0, NULL) == -EIO);
        fail_cleanup = 0;
        assert(ops->fsyncdir("/", 0, NULL) == 0);
        return 0;
    }
    assert(ops->open("/marker", &marker) == 0);
    if (phase == 2) {
        assert(ops->getattr("/movie", &st, NULL) == 0 && st.st_size == expected_size);
        assert(ops->unlink("/movie") == 0);
        assert(ops->fsync("/marker", 0, &marker) == 0);
        assert(ops->release("/marker", &marker) == 0);
        return 0;
    }
    assert(ops->create("/movie", 0644, &file) == 0);
    int entries = 0;
    assert(ops->readdir("/", &entries, listing, 0, NULL, 0) == 0 && entries == 4);
    assert(ops->statfs("/", &space) == 0);
    assert(space.f_bavail > 2 && space.f_bavail < space.f_bfree);
    char buf[32 * S64_BLOCK_DATA_SIZE] = {0};
    off_t off = 0;
    for (uint64_t left = space.f_bavail; left;) {
        size_t n = left > 32 ? 32 : (size_t)left;
        size_t len = n * S64_BLOCK_DATA_SIZE;
        assert(ops->write("/movie", buf, len, off, &file) == (int)len);
        off += (off_t)len;
        left -= n;
    }
    expected_size = off;
    assert(ops->write("/movie", buf, 1, off, &file) == -ENOSPC);
    assert(ops->fsync("/movie", 0, &file) == 0);
    assert(ops->release("/movie", &file) == 0);
    assert(ops->release("/marker", &marker) == 0);
    /* Omit destroy to prevent an unmount checkpoint masking a failed sync. */
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) return 1;
    char *args[] = {"slim64fs-fuse", argv[1], ".", NULL};
    for (phase = 0; phase < 4; phase++)
        if (driver_main(3, args) != 0) return 1;
    return 0;
}
