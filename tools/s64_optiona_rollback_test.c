// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <string.h>

#include "s64_fs.h"
#include "s64_vfs.h"

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s <image>\n", argv[0]);
        return 2;
    }

    const char *img = argv[1];
    s64_fs fs;
    s64_vfs vfs;
    char buf[32];

    if (s64_vfs_init(&vfs) != 0) {
        perror("vfs_init(phase1)");
        return 1;
    }
    if (s64_fs_open(&fs, img) != 0) {
        perror("open(phase1)");
        return 1;
    }
    if (s64_fs_validate(&fs) != 0) {
        perror("validate(phase1)");
        s64_fs_close(&fs);
        s64_vfs_destroy(&vfs);
        return 1;
    }
    if (s64_vfs_load_from_fs(&vfs, &fs) != 0) {
        perror("load(phase1)");
        s64_fs_close(&fs);
        s64_vfs_destroy(&vfs);
        return 1;
    }

    if (s64_vfs_write_file_disk(&vfs, &fs, "/p", "old", 3) != 0) {
        perror("write old");
        s64_fs_close(&fs);
        s64_vfs_destroy(&vfs);
        return 1;
    }
    if (s64_vfs_flush_all_dirty_dirs(&vfs, &fs) != 0) {
        perror("flush old dir state");
        s64_fs_close(&fs);
        s64_vfs_destroy(&vfs);
        return 1;
    }
    /* flush dirty dirs before checkpoint — required by durability contract */
    if (s64_fs_checkpoint(&fs) != 0) {
        perror("checkpoint old");
        s64_fs_close(&fs);
        s64_vfs_destroy(&vfs);
        return 1;
    }

    /* Mutate active state but do not checkpoint: should roll back on next open. */
    if (s64_vfs_write_file_disk(&vfs, &fs, "/p", "new", 3) != 0) {
        perror("write new");
        s64_fs_close(&fs);
        s64_vfs_destroy(&vfs);
        return 1;
    }

    s64_fs_close(&fs);
    s64_vfs_destroy(&vfs);

    if (s64_vfs_init(&vfs) != 0) {
        perror("vfs_init(phase2)");
        return 1;
    }
    if (s64_fs_open(&fs, img) != 0) {
        perror("open(phase2)");
        s64_vfs_destroy(&vfs);
        return 1;
    }
    if (s64_fs_validate(&fs) != 0) {
        perror("validate(phase2)");
        s64_fs_close(&fs);
        s64_vfs_destroy(&vfs);
        return 1;
    }
    if (s64_vfs_load_from_fs(&vfs, &fs) != 0) {
        perror("load(phase2)");
        s64_fs_close(&fs);
        s64_vfs_destroy(&vfs);
        return 1;
    }

    memset(buf, 0, sizeof(buf));
    ssize_t n = s64_vfs_read_file(&vfs, "/p", buf, sizeof(buf));
    if (n != 3 || memcmp(buf, "old", 3) != 0) {
        fprintf(stderr, "rollback failed: got '%.*s' (%zd)\n", (int)n, buf, n);
        s64_fs_close(&fs);
        s64_vfs_destroy(&vfs);
        return 1;
    }

    s64_fs_close(&fs);
    s64_vfs_destroy(&vfs);
    printf("optiona rollback ok\n");
    return 0;
}
