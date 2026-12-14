// SPDX-License-Identifier: MIT
#ifndef S64_VFS_H
#define S64_VFS_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "s64_fs.h"
#include "s64_meta.h"

typedef struct s64_vfs {
    s64_meta meta;
    void *inode_table_impl;
    s64_fs *fs_view;
    uint64_t *free_inos;
    size_t    free_count;
    size_t    free_cap;
    uint64_t metadata_reserve; /* Invalidated by directory mutations. */
} s64_vfs;

typedef int (*s64_vfs_readdir_cb)(const char *name, const struct stat *st, void *user);
typedef int (*s64_vfs_readdir_at_cb)(const char *name, const struct stat *st, off_t next_off, void *user);

uint64_t s64_vfs_metadata_reserve(s64_vfs *vfs);
int s64_vfs_init(s64_vfs *vfs);
void s64_vfs_destroy(s64_vfs *vfs);
s64_inode *s64_vfs_resolve_path(s64_vfs *vfs, const char *path);
int s64_vfs_getattr(s64_vfs *vfs, const char *path, struct stat *st);
int s64_vfs_getattr_by_ino(s64_vfs *vfs, uint64_t ino, struct stat *st);
uint64_t s64_vfs_ino_for_path(s64_vfs *vfs, const char *path);
int s64_vfs_release_orphan(s64_vfs *vfs, s64_fs *fs, uint64_t ino);
void s64_vfs_handle_ref(s64_vfs *vfs, uint64_t ino);
void s64_vfs_handle_unref(s64_vfs *vfs, uint64_t ino);
int s64_vfs_open(s64_vfs *vfs, const char *path, int flags);
int s64_vfs_readdir(s64_vfs *vfs, const char *path, s64_vfs_readdir_cb cb, void *user);
int s64_vfs_readdir_offset(s64_vfs *vfs, const char *path, uint64_t fh_ino,
                            off_t offset, s64_vfs_readdir_at_cb cb, void *user);
int s64_vfs_exists(s64_vfs *vfs, const char *path);
ssize_t s64_vfs_read_file(s64_vfs *vfs, const char *path, void *buf, size_t maxlen);
ssize_t s64_vfs_read_file_at(s64_vfs *vfs, const char *path, void *buf, size_t maxlen, off_t offset);
int s64_vfs_write_file_disk(s64_vfs *vfs, s64_fs *fs, const char *path, const void *buf, size_t len);
int s64_vfs_write_file_at_disk(s64_vfs *vfs, s64_fs *fs, const char *path, const void *buf, size_t len, off_t offset);
int s64_vfs_truncate_disk(s64_vfs *vfs, s64_fs *fs, const char *path, uint64_t size);
int s64_vfs_mkdir_disk(s64_vfs *vfs, s64_fs *fs, const char *path);
int s64_vfs_unlink_disk(s64_vfs *vfs, s64_fs *fs, const char *path);
int s64_vfs_rmdir_disk(s64_vfs *vfs, s64_fs *fs, const char *path);
int s64_vfs_rename_disk(s64_vfs *vfs, s64_fs *fs, const char *from, const char *to, unsigned int flags);
int s64_vfs_symlink_disk(s64_vfs *vfs, s64_fs *fs, const char *target, const char *linkpath);
ssize_t s64_vfs_readlink_disk(s64_vfs *vfs, const char *path, char *buf, size_t size);
int s64_vfs_chmod_disk(s64_vfs *vfs, s64_fs *fs, const char *path, uint16_t mode);
int s64_vfs_chown_disk(s64_vfs *vfs, s64_fs *fs, const char *path, uint32_t uid, uint32_t gid);
int s64_vfs_utimens_disk(s64_vfs *vfs, s64_fs *fs, const char *path, const struct timespec tv[2]);
int s64_vfs_utime_disk(s64_vfs *vfs, s64_fs *fs, const char *path, uint64_t atime_sec, uint64_t mtime_sec);
int s64_vfs_load_from_fs(s64_vfs *vfs, s64_fs *fs);
/* Strict variant for the trusted mount path: an unreadable/oversized directory
 * aborts the mount instead of silently loading it as empty (fsck and other
 * diagnostic tools use the tolerant s64_vfs_load_from_fs above so they can
 * still inspect/repair a corrupted image). */
int s64_vfs_load_from_fs_strict(s64_vfs *vfs, s64_fs *fs);
int s64_vfs_list_dir(s64_vfs *vfs, const char *path, s64_dir_iter_cb cb, void *userdata);
int s64_vfs_flush_all_dirty_dirs(s64_vfs *vfs, s64_fs *fs);
int s64_vfs_truncate_all_dirlogs(s64_vfs *vfs, s64_fs *fs);
int s64_vfs_has_dirty_dirs(s64_vfs *vfs);
void s64_vfs_debug_set_caller(pid_t pid, uid_t uid, gid_t gid, const char *comm);

#ifdef S64_TESTING
void s64_vfs_test_fail_next_inode_table_add(void);
void s64_vfs_test_fail_next_payload_alloc(void);
#endif

#endif
