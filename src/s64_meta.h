// SPDX-License-Identifier: MIT
#ifndef S64_META_H
#define S64_META_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include "s64_fs.h"

typedef enum s64_inode_type {
    S64_INODE_FILE = 1,
    S64_INODE_DIR = 2,
    S64_INODE_SYMLINK = 3
} s64_inode_type;

typedef struct s64_dirent {
    uint64_t ino;
    uint16_t reclen;
    uint8_t namelen;
    uint8_t type;
    char name[256];
} s64_dirent;

typedef struct s64_inode {
    uint64_t ino;
    s64_inode_type type;
    struct s64_inode *parent;
    s64_dirent *children;
    size_t child_count;
    size_t child_cap;
    void *data;
    size_t size;
    /* Open FUSE handles (fi->fh) referencing this ino. While nonzero the ino
     * must not be recycled — a recycled number would alias the stale handle
     * onto an unrelated file. */
    uint32_t handle_refs;
} s64_inode;

typedef struct s64_meta {
    uint64_t next_ino;
    s64_inode *root;
} s64_meta;

typedef void (*s64_dir_iter_cb)(const s64_dirent *de, void *userdata);

void s64_meta_init(s64_meta *m);
void s64_meta_destroy(s64_meta *m);
s64_inode *s64_meta_get_root(s64_meta *m);
int s64_meta_write_file(s64_inode *inode, const void *buf, size_t len);
ssize_t s64_meta_read_file(const s64_inode *inode, void *buf, size_t maxlen);
int s64_meta_iter_dir(const s64_inode *dir, s64_dir_iter_cb cb, void *userdata);

#endif
