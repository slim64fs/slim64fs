// SPDX-License-Identifier: MIT
#include <stdlib.h>
#include <string.h>

#include "s64_meta.h"

static s64_inode *s64_inode_alloc(uint64_t ino, s64_inode_type type, s64_inode *parent) {
    s64_inode *ino_ptr = (s64_inode *)calloc(1, sizeof(s64_inode));
    if (!ino_ptr) return NULL;
    ino_ptr->ino = ino;
    ino_ptr->type = type;
    ino_ptr->parent = parent;
    return ino_ptr;
}

void s64_meta_init(s64_meta *m) {
    if (!m) return;
    m->next_ino = 1;
    m->root = s64_inode_alloc(m->next_ino++, S64_INODE_DIR, NULL);
}

void s64_meta_destroy(s64_meta *m) {
    if (!m) return;
    /* Ownership boundary:
     * inode/dirent allocations are owned by the VFS inode table lifecycle.
     * meta tracks roots/IDs only and must not free inode objects. */
    m->root = NULL;
    m->next_ino = 0;
}

s64_inode *s64_meta_get_root(s64_meta *m) {
    return m ? m->root : NULL;
}

int s64_meta_write_file(s64_inode *inode, const void *buf, size_t len) {
    if (!inode || inode->type != S64_INODE_FILE) return -1;
    if (!buf && len > 0) return -1;
    char *nbuf = (char *)malloc(len);
    if (!nbuf && len > 0) return -1;
    if (len > 0) memcpy(nbuf, buf, len);
    free(inode->data);
    inode->data = nbuf;
    inode->size = len;
    return 0;
}

ssize_t s64_meta_read_file(const s64_inode *inode, void *buf, size_t maxlen) {
    if (!inode || inode->type != S64_INODE_FILE) return -1;
    size_t to_copy = inode->size < maxlen ? inode->size : maxlen;
    if (to_copy > 0) {
        if (!buf || !inode->data) return -1;
        memcpy(buf, inode->data, to_copy);
    }
    return (ssize_t)to_copy;
}

int s64_meta_iter_dir(const s64_inode *dir, s64_dir_iter_cb cb, void *userdata) {
    if (!dir || dir->type != S64_INODE_DIR || !cb) return -1;
    for (size_t i = 0; i < dir->child_count; ++i) {
        cb(&dir->children[i], userdata);
    }
    return 0;
}
