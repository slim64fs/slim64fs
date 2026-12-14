// SPDX-License-Identifier: MIT
/* Use a disposable image. Reopen through the driver without a kernel mount. */
#define FUSE_USE_VERSION 35
#include <fuse.h>
#include <assert.h>
#include "s64_disk.h"
#include "s64_extent_map.h"

static struct fuse_context caller;
static int dispatch(const struct fuse_operations *ops, void *data);
#undef fuse_main
#define fuse_main(argc, argv, ops, data) dispatch(ops, data)
#define fuse_get_context() (&caller)
#define main driver_main
#include "../src/slim64_fuse.c"
#undef main

static void codec(void) {
    uint8_t raw[128] = {0};
    s64_disk_inode din;
    assert(s64_inode_decode(&din, raw) == 0);
    assert(!din.atime_nsec && !din.mtime_nsec && !din.ctime_nsec);
    din.atime_nsec = 1;
    din.mtime_nsec = 123456789;
    din.ctime_nsec = 999999999;
    s64_extent_rec ext[] = {{280,1},{300,2},{310,3}};
    s64_extent_map_encode(&din, ext, 3, 404);
    s64_inode_encode(raw, &din);
    assert(s64_le64_get(raw + 60) == 404 && s64_le64_get(raw + 108) == 3);
    assert(s64_le32_get(raw + 116) == 1 && s64_le32_get(raw + 120) == 123456789);
    assert(s64_le32_get(raw + 124) == 999999999);
    assert(s64_inode_decode(&din, raw) == 0 && din.ctime_nsec == 999999999);
    for (int i = 116; i <= 124; i += 4) {
        s64_le32_put(raw + i, 1000000000u);
        assert(s64_inode_decode(&din, raw) == -1 && errno == EIO);
        s64_le32_put(raw + i, 0);
    }
}

static int reopen;
static struct timespec saved_change;
static const struct timespec exact[2] = {{1700000000,1},{1700000000,999999999}};

static int dispatch(const struct fuse_operations *ops, void *data) {
    caller.private_data = data;
    caller.pid = getpid();
    struct fuse_conn_info conn = {0};
    struct fuse_config cfg = {0};
    int legacy = ((s64_ctx *)data)->fs.sb.version == S64_VERSION_SECONDS;
    assert(ops->init(&conn, &cfg) == data);
    assert(conn.time_gran == (legacy ? 1000000000u : 1u));
    struct fuse_file_info fi = {0};
    struct stat st;
    const char *path = "/frame";
    long access_ns = legacy ? 0 : exact[0].tv_nsec;
    long modify_ns = legacy ? 0 : exact[1].tv_nsec;
    if (!reopen) {
        assert(ops->create(path, 0644, &fi) == 0);
        assert(ops->utimens(path, exact, &fi) == 0);
        struct timespec tv[2] = {{0,UTIME_OMIT},{1700000000,999999998}};
        assert(ops->utimens(path, tv, &fi) == 0);
        assert(ops->getattr(NULL, &st, &fi) == 0);
        assert(st.st_atim.tv_nsec == access_ns && st.st_mtim.tv_nsec == (legacy ? 0 : 999999998));
        assert(ops->mkdir("/album", 0755) == 0);
        assert(ops->utimens("/album", exact, NULL) == 0);
        tv[1].tv_nsec = 1000000000L;
        assert(ops->utimens(path, tv, &fi) == -EINVAL);
        tv[1].tv_nsec = UTIME_NOW;
        assert(ops->utimens(path, tv, &fi) == 0);
        assert(ops->getattr(path, &st, NULL) == 0);
        assert(st.st_mtime == st.st_ctime && st.st_mtim.tv_nsec == st.st_ctim.tv_nsec);
        assert(ops->write(path, "abc", 3, 0, &fi) == 3);
        assert(ops->write(path, "x", 1, 1, &fi) == 1);
        assert(ops->truncate(path, 8192, &fi) == 0);
        assert(ops->getattr(path, &st, NULL) == 0 && st.st_atim.tv_nsec == access_ns);
        assert(ops->symlink("frame", "/link") == 0);
        struct timespec adjacent[2] = {exact[0], exact[1]};
        adjacent[1].tv_nsec--;
        assert(ops->utimens("/link", adjacent, NULL) == 0);
        assert(ops->utimens(path, exact, &fi) == 0);
        assert(ops->getattr(NULL, &st, &fi) == 0);
        saved_change = st.st_ctim;
        assert(!legacy || saved_change.tv_nsec == 0);
        tv[1].tv_nsec = UTIME_OMIT;
        assert(ops->utimens(path, tv, &fi) == 0);
        assert(ops->fsync(path, 0, &fi) == 0);
    } else {
        assert(ops->open(path, &fi) == 0);
        char buf[4];
        assert(ops->read(path, buf, sizeof buf, 0, &fi) == 4);
        assert(memcmp(buf, "axc", 4) == 0);
        assert(ops->getattr(NULL, &st, &fi) == 0);
        assert(st.st_ctime == saved_change.tv_sec && st.st_ctim.tv_nsec == saved_change.tv_nsec);
        assert(st.st_size == 8192 && st.st_mtim.tv_nsec == modify_ns);
        const char *names[] = {path, "/album", "/link"};
        for (int i = 0; i < 3; ++i) {
            assert(ops->getattr(names[i], &st, NULL) == 0);
            assert(st.st_atime == exact[0].tv_sec && st.st_atim.tv_nsec == access_ns);
            long expected = !legacy && i == 2 ? modify_ns - 1 : modify_ns;
            assert(st.st_mtime == exact[1].tv_sec && st.st_mtim.tv_nsec == expected);
        }
    }
    assert(ops->release(path, &fi) == 0);
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) return 1;
    codec();
    char *args[] = {"slim64fs-fuse", argv[1], ".", NULL};
    for (reopen = 0; reopen < 2; ++reopen)
        if (driver_main(3, args)) return 1;
    puts("nanosecond timestamp checks passed");
    return 0;
}
