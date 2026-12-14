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

int s64_meta_iter_dir(const s64_inode *dir, s64_dir_iter_cb cb, void *userdata) {
    if (!dir || dir->type != S64_INODE_DIR || !cb) return -1;
    for (size_t i = 0; i < dir->child_count; ++i) {
        cb(&dir->children[i], userdata);
    }
    return 0;
}
