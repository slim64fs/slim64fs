// SPDX-License-Identifier: MIT

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <sys/stat.h>
#include <errno.h>
#include <assert.h>

#include "s64_vfs.h"
#include "s64_debug.h"
#include "s64_disk.h"
#include "s64_extent_map.h"
#include "s64_dirlog.h"

/* Simple inode registry so we can map ino -> pointer. */
#define S64_INODE_HT_BUCKETS 128u

typedef struct s64_inode_entry {
    uint64_t ino;
    s64_inode *ptr;
    struct {
        uint8_t dir_dirty;
        uint32_t dir_dirty_ops;
        uint64_t dirlog_next_seq;
        /* Tail block of this directory's dirlog chain (0 = unknown/none).
         * Fast-path hint for appends; reset whenever the chain is freed. */
        uint64_t dirlog_tail_block;
    } rt;
    struct s64_inode_entry *next;
} s64_inode_entry;

typedef struct {
    s64_inode_entry *buckets[S64_INODE_HT_BUCKETS];
} s64_inode_table;

#ifdef S64_TESTING
static int s64_test_fail_inode_table_add = 0;
static int s64_test_fail_payload_alloc = 0;

void s64_vfs_test_fail_next_inode_table_add(void) {
    s64_test_fail_inode_table_add = 1;
}

void s64_vfs_test_fail_next_payload_alloc(void) {
    s64_test_fail_payload_alloc = 1;
}
#endif

typedef struct s64_dbg_caller {
    pid_t pid;
    uid_t uid;
    gid_t gid;
    char comm[32];
} s64_dbg_caller;
static __thread s64_dbg_caller s64_tls_caller = {0};

void s64_vfs_debug_set_caller(pid_t pid, uid_t uid, gid_t gid, const char *comm) {
    s64_tls_caller.pid = pid;
    s64_tls_caller.uid = uid;
    s64_tls_caller.gid = gid;
    snprintf(s64_tls_caller.comm, sizeof(s64_tls_caller.comm), "%s", comm ? comm : "-");
}

void s64_inode_destroy(s64_inode *ino) {
    if (!ino) return;
    free(ino->data);
    free(ino->children);
    free(ino);
}

static int s64_vfs_push_free_ino(s64_vfs *vfs, uint64_t ino) {
    if (ino == 0) return 0;
    if (vfs->free_count >= vfs->free_cap) {
        size_t new_cap = vfs->free_cap ? vfs->free_cap * 2 : 64;
        uint64_t *p = realloc(vfs->free_inos, new_cap * sizeof(*p));
        if (!p) return -1;
        vfs->free_inos = p;
        vfs->free_cap  = new_cap;
    }
    vfs->free_inos[vfs->free_count++] = ino;
    return 0;
}

static uint64_t s64_vfs_pop_free_ino(s64_vfs *vfs) {
    if (vfs->free_count == 0) return 0;
    return vfs->free_inos[--vfs->free_count];
}

static s64_inode *s64_inode_stage_new(s64_vfs *vfs, s64_inode_type type, s64_inode *parent) {
    if (!vfs) {
        errno = EINVAL;
        return NULL;
    }
    uint64_t ino = s64_vfs_pop_free_ino(vfs);
    if (ino == 0) {
        ino = vfs->meta.next_ino;
        if (ino == 0) {
            errno = EINVAL;
            return NULL;
        }
        if (vfs->fs_view && ino > vfs->fs_view->sb.inode_count) {
            errno = ENOSPC; /* inode table full */
            return NULL;
        }
        vfs->meta.next_ino = ino + 1u;
    }
    s64_inode *node = (s64_inode *)calloc(1, sizeof(*node));
    if (!node) {
        errno = ENOMEM;
        s64_vfs_push_free_ino(vfs, ino);
        return NULL;
    }
    node->ino = ino;
    node->type = type;
    node->parent = parent;
    return node;
}

static inline s64_inode_table *S64_IT(s64_vfs *vfs) {
    return vfs ? (s64_inode_table *)vfs->inode_table_impl : NULL;
}

static size_t s64_inode_bucket(uint64_t ino) {
    return (size_t)(ino % S64_INODE_HT_BUCKETS);
}

static void s64_inode_table_init(s64_inode_table *t) {
    if (!t) return;
    memset(t->buckets, 0, sizeof(t->buckets));
}

static void s64_inode_table_destroy(s64_inode_table *t) {
    if (!t) return;
    for (size_t b = 0; b < S64_INODE_HT_BUCKETS; ++b) {
        s64_inode_entry *e = t->buckets[b];
        while (e) {
            s64_inode_entry *next = e->next;
            s64_inode_destroy(e->ptr);
            free(e);
            e = next;
        }
        t->buckets[b] = NULL;
    }
}

static int s64_inode_table_add(s64_inode_table *t, uint64_t ino, s64_inode *ptr) {
    if (!t || !ptr || ino == 0) {
        errno = EINVAL;
        return -1;
    }
#ifdef S64_TESTING
    if (s64_test_fail_inode_table_add) {
        s64_test_fail_inode_table_add = 0;
        errno = ENOMEM;
        return -1;
    }
#endif
    size_t b = s64_inode_bucket(ino);
    for (s64_inode_entry *it = t->buckets[b]; it; it = it->next) {
        if (it->ino == ino) {
            if (it->ptr == ptr) return 0;
            errno = EEXIST;
            return -1;
        }
    }
    s64_inode_entry *e = (s64_inode_entry *)calloc(1, sizeof(*e));
    if (!e) {
        errno = ENOMEM;
        return -1;
    }
    e->ino = ino;
    e->ptr = ptr;
    e->next = t->buckets[b];
    t->buckets[b] = e;
    return 0;
}

static s64_inode *s64_inode_table_get(s64_inode_table *t, uint64_t ino) {
    if (!t) return NULL;
    size_t b = s64_inode_bucket(ino);
    for (s64_inode_entry *e = t->buckets[b]; e; e = e->next) {
        if (e->ino == ino) return e->ptr;
    }
    return NULL;
}

static s64_inode_entry *s64_inode_table_get_entry(s64_inode_table *t, uint64_t ino) {
    if (!t) return NULL;
    size_t b = s64_inode_bucket(ino);
    for (s64_inode_entry *e = t->buckets[b]; e; e = e->next) {
        if (e->ino == ino) return e;
    }
    return NULL;
}

static s64_inode_entry *s64_get_entry(s64_vfs *vfs, uint64_t ino) {
    return s64_inode_table_get_entry(S64_IT(vfs), ino);
}

/* Stamp a directory's mtime/ctime and adjust its link count (one per
 * subdirectory ".." plus 2) in a single inode write. A directory never drops
 * below 2 links. */
static void touch_dir(s64_fs *fs, s64_inode *dir, int link_delta) {
    s64_disk_inode din;
    if (s64_fs_read_inode(fs, dir->ino, &din) == 0) {
        s64_inode_stamp(&din, S64_MODIFY);
        if (link_delta > 0 && din.links < 0xFFFFu) din.links++;
        if (link_delta < 0 && din.links > 2u) din.links--;
        (void)s64_fs_write_inode(fs, dir->ino, &din);
    }
}

static void touch_ctime(s64_fs *fs, uint64_t ino) {
    s64_disk_inode din;
    if (s64_fs_read_inode(fs, ino, &din) == 0) {
        s64_inode_stamp(&din, S64_CHANGE);
        (void)s64_fs_write_inode(fs, ino, &din);
    }
}

static void mark_dir_dirty(s64_vfs *vfs, s64_inode *dir) {
    if (!vfs || !dir || dir->type != S64_INODE_DIR) return;
    s64_inode_entry *e = s64_get_entry(vfs, dir->ino);
    if (!e) return;
    e->rt.dir_dirty = 1u;
    vfs->metadata_reserve = 0;
    if (e->rt.dir_dirty_ops < UINT32_MAX) {
        e->rt.dir_dirty_ops++;
    }
}

/* Deleting a file needs a log block and a fresh run for its parent.
 * Pending frees cannot fund that run until the checkpoint is published.
 * Budget every dirty directory plus the largest possible next parent.
 * Use the same padding bound as flush_dir_to_disk. */
uint64_t s64_vfs_metadata_reserve(s64_vfs *vfs) {
    if (vfs->metadata_reserve) return vfs->metadata_reserve;
    const size_t usable = S64_BLOCK_DATA_SIZE - S64_DIRENT_HDR_SIZE - S64_NAME_MAX - 1u;
    uint64_t dirty = 0, largest = 1;
    s64_inode_table *t = S64_IT(vfs);
    for (size_t b = 0; b < S64_INODE_HT_BUCKETS; b++) {
        for (s64_inode_entry *e = t->buckets[b]; e; e = e->next) {
            const s64_inode *dir = e->ptr;
            if (dir->type != S64_INODE_DIR) continue;
            uint64_t bytes = 2u * S64_DIRENT_HDR_SIZE + 5u;
            for (size_t i = 0; i < dir->child_count; i++)
                bytes += S64_DIRENT_HDR_SIZE + dir->children[i].namelen + 1u;
            uint64_t blocks = bytes / usable + 1u;
            if (blocks > largest) largest = blocks;
            if (e->rt.dir_dirty) dirty += blocks;
        }
    }
    vfs->metadata_reserve = dirty + largest + 1u;
    return vfs->metadata_reserve;
}

/* Each live inode contributes at most one directory and one name.
 * Avoid rescanning the tree on every create when space is plentiful. */
static int budget_space(s64_vfs *vfs, s64_fs *fs, uint64_t blocks) {
    uint64_t available;
    if (s64_fs_count_free_blocks(fs, &available) != 0) return -1;
    if (available > blocks && (available - blocks) / 4u > vfs->meta.next_ino)
        return 0;
    if (blocks + s64_vfs_metadata_reserve(vfs) > available) {
        errno = ENOSPC;
        return -1;
    }
    return 0;
}

/* Allow an additional block for an extent map or directory growth. */
static int check_space(s64_vfs *vfs, s64_fs *fs, uint64_t blocks) {
    return budget_space(vfs, fs, blocks + 1u);
}

static uint64_t s64_dirlog_next_seq(s64_vfs *vfs, s64_inode *dir) {
    s64_inode_entry *e = s64_get_entry(vfs, dir->ino);
    uint64_t seq = 1;
    if (e && e->rt.dirlog_next_seq > 0) {
        seq = e->rt.dirlog_next_seq;
    }
    if (e) {
        e->rt.dirlog_next_seq = seq + 1u;
    }
    return seq;
}

static uint64_t *s64_dirlog_tail_cache_for(s64_vfs *vfs, const s64_inode *dir) {
    s64_inode_entry *e = dir ? s64_get_entry(vfs, dir->ino) : NULL;
    return e ? &e->rt.dirlog_tail_block : NULL;
}

static int s64_dirlog_append_namespace(s64_vfs *vfs, s64_fs *fs, s64_inode *dir,
                                       uint64_t child_ino, uint32_t op, const char *name) {
    if (!vfs || !fs || !dir || dir->type != S64_INODE_DIR || !name) {
        errno = EINVAL;
        return -1;
    }
    uint64_t seq = s64_dirlog_next_seq(vfs, dir);
    /* Pairing key is (parent_ino, seq). seq is per-directory monotonic. */
    return s64_dirlog_append_record(fs, dir->ino, seq, child_ino, op, name, 0,
                                    s64_dirlog_tail_cache_for(vfs, dir));
}

static int s64_dirlog_append_namespace_with_seq(s64_vfs *vfs, s64_fs *fs, s64_inode *dir,
                                                uint64_t seq, uint64_t child_ino,
                                                uint32_t op, const char *name) {
    if (!fs || !dir || dir->type != S64_INODE_DIR || !name || seq == 0) {
        errno = EINVAL;
        return -1;
    }
    return s64_dirlog_append_record(fs, dir->ino, seq, child_ino, op, name, 0,
                                    s64_dirlog_tail_cache_for(vfs, dir));
}

/* Append one dirent. Records never cross a 4088-byte block (FORMAT.md §8):
 * when the next record will not fit, the previous record's reclen absorbs the
 * block's slack (ext2 style), so readers that step by reclen need no special
 * padding rule. *last is the offset of the previous record. */
static int s64_dir_block_add(uint8_t *block, size_t *offset, size_t *last,
                             size_t capacity,
                             uint64_t ino, uint8_t type,
                             const char *name) {
    size_t namelen = strlen(name);
    if (namelen > S64_NAME_MAX) {
        errno = ENAMETOOLONG;
        return -1;
    }

    size_t reclen = S64_DIRENT_HDR_SIZE + namelen + 1u;
    size_t room = S64_BLOCK_DATA_SIZE - (*offset % S64_BLOCK_DATA_SIZE);
    if (reclen > room) {
        uint16_t prev = s64_le16_get(block + *last + 8u);
        s64_le16_put(block + *last + 8u, (uint16_t)(prev + room));
        *offset += room;
    }
    if (*offset + reclen > capacity) {
        errno = ENOSPC;
        return -1;
    }
    size_t written = 0;
    if (s64_dirent_pack(block + *offset, capacity - *offset, ino, type, name, &written) != 0) {
        return -1;
    }
    *last = *offset;
    *offset += written;
    return 0;
}

static int s64_vfs_flush_dir_to_disk(s64_fs *fs, s64_inode *dir) {
    if (!fs || !dir || dir->type != S64_INODE_DIR) {
        errno = EINVAL;
        return -1;
    }

    /*
     * Durability contract (v4 — split model):
     *
     * Data blocks:       disk = truth   written through immediately, CRC per block
     * Inode size/mode:   disk = truth   written through on every file write
     * Directory entries: RAM = truth    deferred to durability boundary
     *
     * Directory entries are RAM-authoritative after any namespace mutation.
     * Dirty directories are flushed:
     *   - opportunistically after S64_DIR_FLUSH_BATCH mutations per directory
     *   - mandatorily at fsync, sync, and clean umount
     *
     * A checkpoint must never be written while dirty directories remain unflushed.
     * A checkpoint must never be written after a partial flush failure.
     */
    s64_disk_inode din;
    if (s64_fs_read_inode(fs, dir->ino, &din) != 0) {
        S64_DBG("[s64] flush_dir_to_disk: ino=%llu read_inode failed errno=%d\n",
                (unsigned long long)dir->ino, errno);
        return -1;
    }
    s64_disk_inode old_din = din;

    size_t needed_bytes = 0;
    needed_bytes += S64_DIRENT_HDR_SIZE + 2u; /* "." */
    needed_bytes += S64_DIRENT_HDR_SIZE + 3u; /* ".." */
    for (size_t i = 0; i < dir->child_count; ++i) {
        needed_bytes += S64_DIRENT_HDR_SIZE + (size_t)dir->children[i].namelen + 1u;
    }
    /* Every block but the last holds at least BLOCK_DATA_SIZE minus one
     * maximal record of payload, which bounds the padded size. */
    const size_t per_block = S64_BLOCK_DATA_SIZE - (S64_DIRENT_HDR_SIZE + S64_NAME_MAX + 1u);
    size_t dirbuf_cap = (needed_bytes / per_block + 1u) * S64_BLOCK_DATA_SIZE;
    uint8_t *dirbuf = (uint8_t *)calloc(1, dirbuf_cap);
    if (!dirbuf) {
        errno = ENOMEM;
        return -1;
    }
    size_t off = 0, last = 0;
    uint64_t dotdot = dir->parent ? dir->parent->ino : dir->ino;

    if (s64_dir_block_add(dirbuf, &off, &last, dirbuf_cap, dir->ino, 2, ".") != 0 ||
        s64_dir_block_add(dirbuf, &off, &last, dirbuf_cap, dotdot, 2, "..") != 0) {
        free(dirbuf);
        return -1;
    }

    for (size_t i = 0; i < dir->child_count; ++i) {
        const s64_dirent *de = &dir->children[i];
        if (s64_dir_block_add(dirbuf, &off, &last, dirbuf_cap, de->ino, de->type, de->name) != 0) {
            free(dirbuf);
            return -1;
        }
    }
    uint64_t needed_blocks = s64_data_blocks_for_size((uint64_t)off);

    uint64_t write_blkno = 0;
    if (s64_fs_find_run(fs, needed_blocks, &write_blkno) != 0) {
        S64_DBG("[s64] flush_dir_to_disk: ino=%llu find_run(need=%llu) failed errno=%d alloc_start=%llu alloc_len=%llu\n",
                (unsigned long long)dir->ino, (unsigned long long)needed_blocks,
                errno,
                (unsigned long long)fs->sb.alloc_start,
                (unsigned long long)fs->sb.alloc_len);
        free(dirbuf);
        return -1;
    }
    if (s64_fs_mark_run(fs, write_blkno, needed_blocks) != 0) {
        S64_DBG("[s64] flush_dir_to_disk: ino=%llu mark_run(%llu,%llu) failed errno=%d\n",
                (unsigned long long)dir->ino,
                (unsigned long long)write_blkno, (unsigned long long)needed_blocks, errno);
        free(dirbuf);
        return -1;
    }

    din.size = (uint64_t)off;
    if (s64_fs_write_data_run(fs, write_blkno, needed_blocks, dirbuf, off) != 0) {
        for (uint64_t j = 0; j < needed_blocks; ++j) {
            (void)s64_fs_free_block(fs, write_blkno + j);
        }
        free(dirbuf);
        return -1;
    }

    din.first_block = write_blkno;
    /* Commit inode pointer switch before freeing old blocks.
     * If inode write fails, we only roll back the new run; old blocks remain
     * both referenced and marked used, avoiding live-data bitmap mismatch. */
    if (s64_fs_write_inode(fs, dir->ino, &din) != 0) {
        for (uint64_t j = 0; j < needed_blocks; ++j) {
            (void)s64_fs_free_block(fs, write_blkno + j);
        }
        free(dirbuf);
        return -1;
    }

    if (s64_fs_inode_free_blocks(fs, &old_din) != 0) {
#ifdef S64_DEBUG
        S64_DBG("[s64] leak: failed to free old directory blocks for inode %llu after commit\n",
                (unsigned long long)dir->ino);
#endif
        free(dirbuf);
        return 0;
    }
    free(dirbuf);
    return 0;
}

static int maybe_flush_dir(s64_vfs *vfs, s64_fs *fs, s64_inode *dir) {
    if (!vfs || !fs || !dir || dir->type != S64_INODE_DIR) return 0;
    s64_inode_entry *e = s64_get_entry(vfs, dir->ino);
    if (!e || !e->rt.dir_dirty) return 0;
    if (e->rt.dir_dirty_ops < S64_DIR_FLUSH_BATCH) return 0;
    int rc = s64_vfs_flush_dir_to_disk(fs, dir);
    if (rc == 0) {
        e->rt.dir_dirty = 0u;
        e->rt.dir_dirty_ops = 0u;
    }
    return rc;
}

#ifndef NDEBUG
static void assert_no_dirty_dirs(s64_vfs *vfs);
#endif

int s64_vfs_flush_all_dirty_dirs(s64_vfs *vfs, s64_fs *fs) {
    if (!vfs || !fs) {
        errno = EINVAL;
        return -1;
    }
    s64_inode_table *t = S64_IT(vfs);
    int first_err = 0;
    vfs->metadata_reserve = 0;
    for (size_t b = 0; b < S64_INODE_HT_BUCKETS; ++b) {
        for (s64_inode_entry *e = t->buckets[b]; e; e = e->next) {
            if (!e->ptr || e->ptr->type != S64_INODE_DIR || !e->rt.dir_dirty) continue;
            int rc = s64_vfs_flush_dir_to_disk(fs, e->ptr);
            if (rc == 0) {
                e->rt.dir_dirty = 0u;
                e->rt.dir_dirty_ops = 0u;
            } else {
                if (first_err == 0) first_err = errno ? errno : EIO;
                S64_DBG("[s64] flush_all_dirty_dirs: ino=%llu rc=%d\n",
                        (unsigned long long)e->ino, rc);
            }
        }
    }
    if (first_err == 0) {
#ifndef NDEBUG
        assert_no_dirty_dirs(vfs);
#endif
    }
    if (first_err) { errno = first_err; return -1; }
    return 0;
}

int s64_vfs_truncate_all_dirlogs(s64_vfs *vfs, s64_fs *fs) {
    if (!vfs || !fs) {
        errno = EINVAL;
        return -1;
    }
    s64_inode_table *t = S64_IT(vfs);
    for (size_t b = 0; b < S64_INODE_HT_BUCKETS; ++b) {
        for (s64_inode_entry *e = t->buckets[b]; e; e = e->next) {
            if (!e->ptr || e->ptr->type != S64_INODE_DIR) continue;

            s64_disk_inode din;
            if (s64_fs_read_inode(fs, e->ino, &din) != 0) {
                return -1;
            }
            if (!S_ISDIR(din.mode)) continue;
            if (s64_dirlog_head_get(&din) == 0) continue;

            if (s64_dirlog_free_chain(fs, &din, e->ino) != 0) {
                return -1;
            }
            e->rt.dirlog_tail_block = 0;
        }
    }
    return 0;
}

int s64_vfs_has_dirty_dirs(s64_vfs *vfs) {
    if (!vfs) return 0;
    s64_inode_table *t = S64_IT(vfs);
    for (size_t b = 0; b < S64_INODE_HT_BUCKETS; ++b) {
        for (s64_inode_entry *e = t->buckets[b]; e; e = e->next) {
            if (e->ptr && e->ptr->type == S64_INODE_DIR && e->rt.dir_dirty) return 1;
        }
    }
    return 0;
}

#ifndef NDEBUG
static void assert_no_dirty_dirs(s64_vfs *vfs) {
    s64_inode_table *t = S64_IT(vfs);
    for (size_t b = 0; b < S64_INODE_HT_BUCKETS; ++b) {
        for (s64_inode_entry *e = t->buckets[b]; e; e = e->next) {
            assert(!e->ptr || e->ptr->type != S64_INODE_DIR || !e->rt.dir_dirty);
        }
    }
}
#endif

static void s64_diag_enametoolong(const char *op, const char *path,
                                  const char *component, size_t limit,
                                  const char *tag) {
    S64_DBG(
            "[s64] ENAMETOOLONG op=%s tag=%s path_len=%zu component=%s component_len=%zu limit=%zu path=%s\n",
            op ? op : "-", tag ? tag : "-",
            path ? strlen(path) : 0u,
            component ? component : "-",
            component ? strlen(component) : 0u,
            limit,
            path ? path : "-");
}

static int s64_split_parent_base_alloc(const char *op, const char *path,
                                       char **parent_out, const char **base_out) {
    if (parent_out) *parent_out = NULL;
    if (!path || path[0] != '/' || !parent_out || !base_out) {
        errno = EINVAL;
        return -1;
    }
    const char *last_slash = strrchr(path, '/');
    if (!last_slash) {
        errno = EINVAL;
        return -1;
    }
    const char *base = last_slash + 1;
    if (base[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    if (strlen(base) > S64_NAME_MAX) {
        s64_diag_enametoolong(op, path, base, S64_NAME_MAX, "split:basename");
        errno = ENAMETOOLONG;
        return -1;
    }

    if (last_slash == path) {
        char *p = (char *)malloc(2);
        if (!p) {
            errno = ENOMEM;
            return -1;
        }
        p[0] = '/';
        p[1] = '\0';
        *parent_out = p;
        *base_out = base;
        return 0;
    }

    size_t parent_len = (size_t)(last_slash - path);
    char *parent = (char *)malloc(parent_len + 1u);
    if (!parent) {
        errno = ENOMEM;
        return -1;
    }
    memcpy(parent, path, parent_len);
    parent[parent_len] = '\0';
    *parent_out = parent;
    *base_out = base;
    return 0;
}

static int s64_find_dirent_index(const s64_inode *dir, const char *name, size_t *idx_out) {
    if (idx_out) *idx_out = 0;
    if (!dir || dir->type != S64_INODE_DIR || !name) return 0;
    size_t namelen = strlen(name);
    size_t lo = 0, hi = dir->child_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        const s64_dirent *de = &dir->children[mid];
        int cmp;
        if (de->namelen != namelen) cmp = de->namelen < namelen ? -1 : 1;
        else cmp = memcmp(de->name, name, namelen);
        if (cmp < 0) lo = mid + 1u;
        else if (cmp > 0) hi = mid;
        else {
            if (idx_out) *idx_out = mid;
            return 1;
        }
    }
    if (idx_out) *idx_out = lo;
    return 0;
}

static int s64_remove_child_index(s64_inode *parent, size_t idx) {
    if (!parent || parent->type != S64_INODE_DIR || idx >= parent->child_count) {
        errno = EINVAL;
        return -1;
    }
    size_t before = parent->child_count;
    if (idx + 1u < parent->child_count) {
        memmove(&parent->children[idx], &parent->children[idx + 1u],
                (parent->child_count - idx - 1u) * sizeof(s64_dirent));
    }
    parent->child_count--;
    if (parent->child_count + 1u != before) {
        S64_DBG("[s64] detach invariant violation: parent=%llu before=%zu after=%zu\n",
                (unsigned long long)parent->ino, before, parent->child_count);
        assert(parent->child_count + 1u == before);
    }
    return 0;
}

static int s64_upsert_child_sorted(s64_inode *parent, uint64_t ino, uint8_t type, const char *name, size_t *idx_out) {
    if (!parent || parent->type != S64_INODE_DIR || !name) {
        errno = EINVAL;
        return -1;
    }
    size_t namelen = strlen(name);
    if (namelen > S64_NAME_MAX) {
        errno = ENAMETOOLONG;
        return -1;
    }
    s64_dirent de;
    memset(&de, 0, sizeof(de));
    de.ino = ino;
    de.namelen = (uint8_t)namelen;
    de.type = type;
    de.reclen = (uint16_t)(S64_DIRENT_HDR_SIZE + namelen + 1u);
    memcpy(de.name, name, namelen + 1u);

    size_t idx = 0;
    int found = s64_find_dirent_index(parent, name, &idx);
    if (found) {
        uint64_t old_ino = parent->children[idx].ino;
        if (old_ino != ino) {
            S64_DBG("[s64] upsert overwrite existing name: parent=%llu name=%s old_ino=%llu new_ino=%llu idx=%zu\n",
                    (unsigned long long)parent->ino, name,
                    (unsigned long long)old_ino, (unsigned long long)ino, idx);
        }
        parent->children[idx] = de;
        if (idx_out) *idx_out = idx;
        return 0;
    }

    if (parent->child_count == parent->child_cap) {
        size_t new_cap = parent->child_cap ? parent->child_cap * 2u : 8u;
        s64_dirent *nv = (s64_dirent *)realloc(parent->children, new_cap * sizeof(s64_dirent));
        if (!nv) {
            errno = ENOMEM;
            return -1;
        }
        parent->children = nv;
        parent->child_cap = new_cap;
    }
    if (idx < parent->child_count) {
        memmove(&parent->children[idx + 1u], &parent->children[idx],
                (parent->child_count - idx) * sizeof(s64_dirent));
    }
    parent->children[idx] = de;
    parent->child_count++;
#ifndef NDEBUG
    /* Debug-only O(n) post-insert sort/dup audit — off in release; the sorted
     * insert above is the invariant, this only catches a broken insert. */
    for (size_t i = 0; i < parent->child_count; ++i) {
        if (i == idx) continue;
        if (strcmp(parent->children[i].name, name) == 0) {
            S64_DBG("[s64] duplicate insert: parent=%llu name=%s new_ino=%llu existing_ino=%llu new_idx=%zu existing_idx=%zu\n",
                    (unsigned long long)parent->ino, name, (unsigned long long)ino,
                    (unsigned long long)parent->children[i].ino, idx, i);
            assert(strcmp(parent->children[i].name, name) != 0);
        }
    }
    if (parent->child_count > parent->child_cap) {
        S64_DBG("[s64] child_count overflow: parent=%llu count=%zu cap=%zu\n",
                (unsigned long long)parent->ino, parent->child_count, parent->child_cap);
        assert(parent->child_count <= parent->child_cap);
    }
#endif /* NDEBUG */
    if (idx_out) *idx_out = idx;
    return 0;
}

static int s64_parent_contains_ino(const s64_inode *parent, uint64_t ino) {
    if (!parent || parent->type != S64_INODE_DIR) return 0;
    for (size_t i = 0; i < parent->child_count; ++i) {
        if (parent->children[i].ino == ino) return 1;
    }
    return 0;
}

#ifndef NDEBUG /* only used by the debug-only verify/precheck routines below */
static int s64_find_parent_ref_for_ino(s64_vfs *vfs, uint64_t ino,
                                       uint64_t *parent_ino_out,
                                       char *name_out, size_t name_cap,
                                       size_t *slot_out) {
    if (parent_ino_out) *parent_ino_out = 0;
    if (slot_out) *slot_out = 0;
    if (name_out && name_cap) name_out[0] = '\0';
    s64_inode_table *it = S64_IT(vfs);
    if (!it || ino == 0) return 0;
    for (size_t b = 0; b < S64_INODE_HT_BUCKETS; ++b) {
        for (s64_inode_entry *e = it->buckets[b]; e; e = e->next) {
            s64_inode *node = e->ptr;
            if (!node || node->type != S64_INODE_DIR) continue;
            for (size_t i = 0; i < node->child_count; ++i) {
                if (node->children[i].ino != ino) continue;
                if (parent_ino_out) *parent_ino_out = node->ino;
                if (slot_out) *slot_out = i;
                if (name_out && name_cap) {
                    snprintf(name_out, name_cap, "%s", node->children[i].name);
                }
                return 1;
            }
        }
    }
    return 0;
}
#endif /* NDEBUG */

static void s64_debug_inode_death_precheck(s64_vfs *vfs, s64_fs *fs, const char *tag,
                                           uint64_t ino, uint64_t expected_parent_ino,
                                           const char *expected_name) {
#ifdef NDEBUG
    /* Whole-namespace scan feeding assert()s — debug-only, out of release. */
    (void)vfs; (void)fs; (void)tag; (void)ino;
    (void)expected_parent_ino; (void)expected_name;
    return;
#else
    (void)expected_name;
    s64_disk_inode din;
    memset(&din, 0, sizeof(din));
    int have_disk = fs && s64_fs_read_inode(fs, ino, &din) == 0;
    uint64_t ref_parent = 0;
    size_t ref_slot = 0;
    char ref_name[S64_NAME_MAX + 1u];
    int has_ref = s64_find_parent_ref_for_ino(vfs, ino, &ref_parent, ref_name, sizeof(ref_name), &ref_slot);
    S64_DBG(
            "[s64] inode death precheck tag=%s ino=%llu expected_parent=%llu expected_name=%s has_parent_ref=%d ref_parent=%llu ref_slot=%zu ref_name=%s disk_mode=%u disk_links=%u\n",
            tag ? tag : "inode_death_other",
            (unsigned long long)ino,
            (unsigned long long)expected_parent_ino,
            expected_name ? expected_name : "-",
            has_ref,
            (unsigned long long)ref_parent,
            ref_slot,
            has_ref ? ref_name : "-",
            have_disk ? (unsigned)din.mode : 0u,
            have_disk ? (unsigned)din.links : 0u);
    if (has_ref) {
        S64_DBG(
                "[s64] inode death violation tag=%s ino=%llu still referenced by parent=%llu name=%s slot=%zu\n",
                tag ? tag : "inode_death_other",
                (unsigned long long)ino,
                (unsigned long long)ref_parent,
                ref_name,
                ref_slot);
        assert(!has_ref);
    }
#endif /* NDEBUG */
}

typedef struct s64_dir_snapshot {
    s64_dirent *entries;
    size_t count;
    int valid;
} s64_dir_snapshot;

static int s64_dir_snapshot_take(const s64_inode *dir, s64_dir_snapshot *snap) {
    if (!dir || !snap || dir->type != S64_INODE_DIR) {
        errno = EINVAL;
        return -1;
    }
    snap->entries = NULL;
    snap->count = dir->child_count;
    snap->valid = 0;
    if (dir->child_count > 0) {
        snap->entries = (s64_dirent *)malloc(dir->child_count * sizeof(s64_dirent));
        if (!snap->entries) {
            errno = ENOMEM;
            return -1;
        }
        memcpy(snap->entries, dir->children, dir->child_count * sizeof(s64_dirent));
    }
    snap->valid = 1;
    return 0;
}

static void s64_dir_snapshot_restore(s64_inode *dir, const s64_dir_snapshot *snap) {
    if (!dir || !snap || !snap->valid || dir->type != S64_INODE_DIR) return;
    if (snap->count > 0 && snap->entries) {
        memcpy(dir->children, snap->entries, snap->count * sizeof(s64_dirent));
    }
    dir->child_count = snap->count;
}

static void s64_dir_snapshot_release(s64_dir_snapshot *snap) {
    if (!snap) return;
    free(snap->entries);
    snap->entries = NULL;
    snap->count = 0;
    snap->valid = 0;
}

static int s64_is_ancestor(const s64_inode *ancestor, const s64_inode *node) {
    int depth = 0;
    for (const s64_inode *cur = node; cur; cur = cur->parent) {
        if (cur == ancestor) return 1;
        /* A parent chain longer than any legal tree means a cycle from a
         * malformed image (load does not validate tree shape). Fail safe:
         * claim ancestry so the rename is refused instead of hanging. */
        if (++depth > 4096) return 1;
    }
    return 0;
}

static uint8_t s64_inode_dirent_type(const s64_inode *ino) {
    if (!ino) return (uint8_t)S64_INODE_FILE;
    if (ino->type == S64_INODE_DIR) return (uint8_t)S64_INODE_DIR;
    if (ino->type == S64_INODE_SYMLINK) return (uint8_t)S64_INODE_SYMLINK;
    return (uint8_t)S64_INODE_FILE;
}

static void s64_debug_verify_dir_basic(const s64_inode *dir, const char *where) {
#ifdef NDEBUG
    (void)dir; (void)where; /* debug-only sort/dup invariant check */
    return;
#else
    if (!dir || dir->type != S64_INODE_DIR) return;
    if (dir->child_count > dir->child_cap) {
        S64_DBG("[s64] %s: count>cap dir=%llu count=%zu cap=%zu\n",
                where, (unsigned long long)dir->ino, dir->child_count, dir->child_cap);
        assert(dir->child_count <= dir->child_cap);
    }
    for (size_t i = 1; i < dir->child_count; ++i) {
        const s64_dirent *a = &dir->children[i - 1];
        const s64_dirent *b = &dir->children[i];
        int cmp;
        if (a->namelen != b->namelen) cmp = a->namelen < b->namelen ? -1 : 1;
        else cmp = memcmp(a->name, b->name, a->namelen);
        if (cmp >= 0) {
            S64_DBG("[s64] %s: unsorted/duplicate dir=%llu i=%zu prev=%s cur=%s\n",
                    where, (unsigned long long)dir->ino, i,
                    dir->children[i - 1].name, dir->children[i].name);
            assert(cmp < 0);
        }
    }
#endif /* NDEBUG */
}

#ifndef NDEBUG /* only invoked by the debug-only s64_debug_verify_dir_lifecycle */
_Noreturn static void s64_debug_abort_child_ref(const char *op, const s64_inode *parent, size_t slot,
                                      const s64_dirent *de, const s64_inode *child,
                                      const s64_disk_inode *din, uint64_t expected_parent_ino,
                                      const char *reason) {
    unsigned mode = din ? (unsigned)din->mode : 0u;
    unsigned ctype = child ? (unsigned)child->type : 0u;
    unsigned long long child_parent_ino = (child && child->parent)
        ? (unsigned long long)child->parent->ino : 0ull;
    S64_DBG(
            "[s64] %s verify fail: reason=%s parent=%llu slot=%zu name=%s child_ino=%llu mode=%u type=%u child_parent=%llu expected_parent=%llu deleted=%d\n",
            op, reason,
            (unsigned long long)(parent ? parent->ino : 0ull), slot,
            de ? de->name : "(null)",
            (unsigned long long)(de ? de->ino : 0ull),
            mode, ctype, child_parent_ino,
            (unsigned long long)expected_parent_ino,
            din ? (din->mode == 0) : -1);
    abort();
}
#endif /* NDEBUG */

static void s64_debug_verify_dir_lifecycle(s64_vfs *vfs, s64_fs *fs, const s64_inode *parent,
                                           uint64_t expected_parent_ino, const char *op_tag,
                                           int enforce_dir_parent_link, uint64_t forbidden_ino) {
#ifdef NDEBUG
    /* Per-child inode reads + O(n) dup scan feeding assert()s/abort() —
     * debug-only invariant enforcement, compiled out of the release hot path. */
    (void)vfs; (void)fs; (void)parent; (void)expected_parent_ino;
    (void)op_tag; (void)enforce_dir_parent_link; (void)forbidden_ino;
    return;
#else
    if (!vfs || !fs || !parent || parent->type != S64_INODE_DIR) return;
    s64_debug_verify_dir_basic(parent, op_tag);
    if (parent->child_count > parent->child_cap) {
        s64_debug_abort_child_ref(op_tag, parent, 0, NULL, NULL, NULL, expected_parent_ino, "count>cap");
    }
    for (size_t i = 0; i < parent->child_count; ++i) {
        const s64_dirent *de = &parent->children[i];
        size_t idx = 0;
        if (!s64_find_dirent_index(parent, de->name, &idx) || idx != i) {
            s64_debug_abort_child_ref(op_tag, parent, i, de, NULL, NULL, expected_parent_ino, "name lookup mismatch");
        }
        s64_inode *child = s64_inode_table_get(S64_IT(vfs), de->ino);
        if (!child) {
            s64_debug_abort_child_ref(op_tag, parent, i, de, NULL, NULL, expected_parent_ino, "entry points to missing inode");
        }
        if (forbidden_ino != 0 && de->ino == forbidden_ino) {
            s64_disk_inode din_local;
            s64_disk_inode *din_ptr = (s64_fs_read_inode(fs, de->ino, &din_local) == 0) ? &din_local : NULL;
            s64_debug_abort_child_ref(op_tag, parent, i, de, child, din_ptr, expected_parent_ino, "forbidden ino still referenced");
        }
        for (size_t j = i + 1; j < parent->child_count; ++j) {
            if (parent->children[j].ino == de->ino && child->type == S64_INODE_DIR) {
                s64_disk_inode din_local;
                s64_disk_inode *din_ptr = (s64_fs_read_inode(fs, de->ino, &din_local) == 0) ? &din_local : NULL;
                s64_debug_abort_child_ref(op_tag, parent, i, de, child, din_ptr, expected_parent_ino, "duplicate directory inode in parent");
            }
        }
        s64_disk_inode din;
        if (s64_fs_read_inode(fs, de->ino, &din) != 0) {
            s64_debug_abort_child_ref(op_tag, parent, i, de, child, NULL, expected_parent_ino, "read_inode failed for child");
        }
        if (din.mode == 0) {
            s64_debug_abort_child_ref(op_tag, parent, i, de, child, &din, expected_parent_ino, "entry points to deleted inode");
        }
        if (enforce_dir_parent_link && child->type == S64_INODE_DIR &&
            (!child->parent || child->parent->ino != expected_parent_ino)) {
            s64_debug_abort_child_ref(op_tag, parent, i, de, child, &din, expected_parent_ino, "dir child parent link mismatch");
        }
    }
#endif /* NDEBUG */
}

typedef struct s64_pending_rename {
    uint64_t seq;
    uint64_t child_ino;
    char name[S64_NAME_MAX + 1u];
} s64_pending_rename;

typedef struct s64_dirlog_replay_ctx {
    s64_inode *dir_node;
    s64_inode **inode_map;
    uint64_t inode_count;
    s64_pending_rename *pending;
    size_t pending_count;
    size_t pending_cap;
} s64_dirlog_replay_ctx;

static int s64_dirlog_pending_put(s64_dirlog_replay_ctx *ctx, uint64_t seq,
                                  uint64_t child_ino, const char *name, uint16_t name_len) {
    for (size_t i = 0; i < ctx->pending_count; ++i) {
        if (ctx->pending[i].seq == seq) {
            ctx->pending[i].child_ino = child_ino;
            memcpy(ctx->pending[i].name, name, name_len);
            ctx->pending[i].name[name_len] = '\0';
            return 0;
        }
    }
    if (ctx->pending_count == ctx->pending_cap) {
        size_t next = ctx->pending_cap ? ctx->pending_cap * 2u : 8u;
        s64_pending_rename *nv = (s64_pending_rename *)realloc(ctx->pending, next * sizeof(*nv));
        if (!nv) {
            errno = ENOMEM;
            return -1;
        }
        ctx->pending = nv;
        ctx->pending_cap = next;
    }
    ctx->pending[ctx->pending_count].seq = seq;
    ctx->pending[ctx->pending_count].child_ino = child_ino;
    memcpy(ctx->pending[ctx->pending_count].name, name, name_len);
    ctx->pending[ctx->pending_count].name[name_len] = '\0';
    ctx->pending_count++;
    return 0;
}

static ssize_t s64_dirlog_pending_find(const s64_dirlog_replay_ctx *ctx, uint64_t seq) {
    for (size_t i = 0; i < ctx->pending_count; ++i) {
        if (ctx->pending[i].seq == seq) return (ssize_t)i;
    }
    return -1;
}

static void s64_dirlog_pending_remove(s64_dirlog_replay_ctx *ctx, size_t idx) {
    if (idx >= ctx->pending_count) return;
    if (idx + 1u < ctx->pending_count) {
        memmove(&ctx->pending[idx], &ctx->pending[idx + 1u],
                (ctx->pending_count - idx - 1u) * sizeof(*ctx->pending));
    }
    ctx->pending_count--;
}

static int s64_dirlog_replay_cb_apply(const s64_dirlog_record_view *rec, void *user) {
    s64_dirlog_replay_ctx *ctx = (s64_dirlog_replay_ctx *)user;
    char name[S64_NAME_MAX + 1u];
    if (!ctx || !rec || rec->name_len > S64_NAME_MAX) {
        errno = EINVAL;
        return -1;
    }
    memcpy(name, rec->name, rec->name_len);
    name[rec->name_len] = '\0';
    if (rec->child_ino == 0 || rec->child_ino > ctx->inode_count) {
        return 0;
    }
    s64_inode *child = ctx->inode_map[rec->child_ino];
    if (!child) return 0;

    if (rec->op == S64_DIROP_CREATE) {
        size_t ov_idx = 0;
        uint64_t overwritten_ino = 0;
        if (s64_find_dirent_index(ctx->dir_node, name, &ov_idx))
            overwritten_ino = ctx->dir_node->children[ov_idx].ino;
        if (s64_upsert_child_sorted(ctx->dir_node, rec->child_ino, s64_inode_dirent_type(child), name, NULL) != 0) {
            return -1;
        }
        if (overwritten_ino && overwritten_ino != rec->child_ino &&
            overwritten_ino <= ctx->inode_count && ctx->inode_map[overwritten_ino] &&
            ctx->inode_map[overwritten_ino]->parent == ctx->dir_node) {
            ctx->inode_map[overwritten_ino]->parent = NULL;
        }
        child->parent = ctx->dir_node;
        return 0;
    }
    if (rec->op == S64_DIROP_DELETE) {
        size_t idx = 0;
        if (s64_find_dirent_index(ctx->dir_node, name, &idx)) {
            uint64_t rem_ino = ctx->dir_node->children[idx].ino;
            if (s64_remove_child_index(ctx->dir_node, idx) != 0) return -1;
            /* Null out the removed child's parent pointer so it surfaces
             * as an orphan during recovery if it has no other parent. */
            if (rem_ino && rem_ino <= ctx->inode_count && ctx->inode_map[rem_ino]) {
                ctx->inode_map[rem_ino]->parent = NULL;
            }
        }
        return 0;
    }
    if (rec->op == S64_DIROP_RENAME_FROM) {
        return s64_dirlog_pending_put(ctx, rec->seq, rec->child_ino, name, rec->name_len);
    }
    if (rec->op == S64_DIROP_RENAME_TO) {
        ssize_t p = s64_dirlog_pending_find(ctx, rec->seq);
        if (p < 0) return 0; /* TO without FROM is ignored. */
        s64_pending_rename pend = ctx->pending[(size_t)p];
        size_t old_idx = 0;
        if (s64_find_dirent_index(ctx->dir_node, pend.name, &old_idx)) {
            if (s64_remove_child_index(ctx->dir_node, old_idx) != 0) return -1;
        }
        /* Track any existing entry at the destination name — it gets displaced. */
        size_t dest_idx = 0;
        uint64_t dest_overwritten_ino = 0;
        if (s64_find_dirent_index(ctx->dir_node, name, &dest_idx))
            dest_overwritten_ino = ctx->dir_node->children[dest_idx].ino;
        if (s64_upsert_child_sorted(ctx->dir_node, rec->child_ino, s64_inode_dirent_type(child), name, NULL) != 0) {
            return -1;
        }
        if (dest_overwritten_ino && dest_overwritten_ino != rec->child_ino &&
            dest_overwritten_ino <= ctx->inode_count && ctx->inode_map[dest_overwritten_ino] &&
            ctx->inode_map[dest_overwritten_ino]->parent == ctx->dir_node) {
            ctx->inode_map[dest_overwritten_ino]->parent = NULL;
        }
        child->parent = ctx->dir_node;
        s64_dirlog_pending_remove(ctx, (size_t)p);
        return 0;
    }
    return 0;
}


static void s64_inode_table_remove(s64_inode_table *t, uint64_t ino) {
    if (!t) return;
    size_t b = s64_inode_bucket(ino);
    s64_inode_entry *prev = NULL;
    s64_inode_entry *e = t->buckets[b];
    while (e) {
        if (e->ino == ino) {
            if (prev) {
                prev->next = e->next;
            } else {
                t->buckets[b] = e->next;
            }
            free(e);
            return;
        }
        prev = e;
        e = e->next;
    }
}

static void s64_inode_table_unstage(s64_vfs *vfs, s64_inode *node) {
    if (!node) return;
    uint64_t ino = node->ino;
    s64_inode_table_remove(S64_IT(vfs), node->ino);
    s64_inode_destroy(node);
    (void)s64_vfs_push_free_ino(vfs, ino);
}

/* Namespace overwrite is already committed when this runs. Retire every
 * on-disk pointer before freeing blocks; cleanup failures therefore leak space
 * for fsck instead of making a live inode reference reusable storage. */
static void s64_retire_overwrite_target(s64_vfs *vfs, s64_fs *fs,
                                        s64_inode *target,
                                        const s64_disk_inode *target_din) {
    if (!vfs || !fs || !target || !target_din) return;

    s64_disk_inode old_din = *target_din;
    s64_disk_inode retired = old_din;
    retired.links = 0;
    retired.first_block = 0;
    retired.size = 0;

    if (target->type == S64_INODE_DIR) {
        if (s64_dirlog_free_chain(fs, &retired, target->ino) != 0) {
            S64_DBG("[s64] leak: failed to retire overwritten dirlog ino=%llu\n",
                    (unsigned long long)target->ino);
            return;
        }
        memset(&retired, 0, sizeof(retired));
    } else {
        uint16_t keep_mode = retired.mode;
        memset(&retired, 0, sizeof(retired));
        if (target->handle_refs > 0) retired.mode = keep_mode;
    }

    if (s64_fs_write_inode(fs, target->ino, &retired) != 0) {
        S64_DBG("[s64] leak: failed to tombstone overwritten ino=%llu\n",
                (unsigned long long)target->ino);
        return;
    }
    if (old_din.first_block != 0 && s64_fs_inode_free_blocks(fs, &old_din) != 0) {
        S64_DBG("[s64] leak: failed to free overwritten ino=%llu blocks\n",
                (unsigned long long)target->ino);
    }

    if (target->handle_refs == 0 || target->type == S64_INODE_DIR) {
        uint64_t retired_ino = target->ino;
        uint32_t refs = target->handle_refs;
        s64_inode_table_remove(S64_IT(vfs), retired_ino);
        s64_inode_destroy(target);
        if (refs == 0) (void)s64_vfs_push_free_ino(vfs, retired_ino);
    }
}

int s64_vfs_init(s64_vfs *vfs) {
    if (!vfs) {
        errno = EINVAL;
        return -1;
    }
    memset(vfs, 0, sizeof(*vfs));
    vfs->fs_view = NULL;
    vfs->inode_table_impl = calloc(1, sizeof(s64_inode_table));
    if (!vfs->inode_table_impl) {
        errno = ENOMEM;
        return -1;
    }
    s64_inode_table_init(S64_IT(vfs));
    s64_meta_init(&vfs->meta);
    s64_inode *root = s64_meta_get_root(&vfs->meta);
    if (!root) {
        s64_inode_table_destroy(S64_IT(vfs));
        free(vfs->inode_table_impl);
        vfs->inode_table_impl = NULL;
        errno = ENOMEM;
        return -1;
    }
    if (s64_inode_table_add(S64_IT(vfs), root->ino, root) != 0) {
        int err = errno;
        s64_inode_destroy(root);
        vfs->meta.root = NULL;
        free(vfs->inode_table_impl);
        vfs->inode_table_impl = NULL;
        errno = err;
        return -1;
    }
    return 0;
}

void s64_vfs_destroy(s64_vfs *vfs) {
    if (!vfs) return;
    s64_inode_table *it = S64_IT(vfs);
    /* Inode table owns inode allocations, including root. */
    s64_inode_table_destroy(it);
    free(vfs->inode_table_impl);
    vfs->inode_table_impl = NULL;
    vfs->fs_view = NULL;
    free(vfs->free_inos);
    vfs->free_inos  = NULL;
    vfs->free_count = 0;
    vfs->free_cap   = 0;
    s64_meta_destroy(&vfs->meta);
}

static int s64_path_split_next(const char **p_path, char *segment, size_t seg_cap) {
    if (!p_path || !*p_path || !segment || seg_cap == 0) {
        errno = EINVAL;
        return -1;
    }
    const char *p = *p_path;
    while (*p == '/') p++;
    if (*p == '\0') {
        *p_path = p;
        return 0; /* no more segments */
    }
    const char *seg_start = p;
    while (*p != '/' && *p != '\0') p++;
    size_t len = (size_t)(p - seg_start);
    size_t max_len = S64_NAME_MAX;
    if (seg_cap - 1u < max_len) max_len = seg_cap - 1u;
    if (len > max_len) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(segment, seg_start, len);
    segment[len] = '\0';
    *p_path = p;
    return 1;
}

s64_inode *s64_vfs_resolve_path(s64_vfs *vfs, const char *path) {
    if (!vfs || !path || path[0] != '/') {
        errno = EINVAL;
        return NULL;
    }
    s64_inode *cur = s64_meta_get_root(&vfs->meta);
    if (!cur) return NULL;
    const char *p = path;
    char seg[256];
    errno = 0;
    for (;;) {
        int split_rc = s64_path_split_next(&p, seg, sizeof(seg));
        if (split_rc == 0) break;
        if (split_rc < 0) return NULL;
        if (seg[0] == '\0') continue;
        s64_inode *found = NULL;
        size_t idx = 0;
        if (s64_find_dirent_index(cur, seg, &idx)) {
            found = s64_inode_table_get(S64_IT(vfs), cur->children[idx].ino);
        }
        if (!found) {
            /* Normal miss (ENOENT). Caller maps NULL -> ENOENT. */
            return NULL;
        }
        cur = found;
    }
    return cur;
}

uint64_t s64_vfs_ino_for_path(s64_vfs *vfs, const char *path) {
    s64_inode *node = s64_vfs_resolve_path(vfs, path);
    return node ? node->ino : 0;
}

int s64_vfs_getattr_by_ino(s64_vfs *vfs, uint64_t ino, struct stat *st) {
    if (!vfs || !ino || !st) { errno = EINVAL; return -1; }
    s64_inode *node = s64_inode_table_get(S64_IT(vfs), ino);
    if (!node) { errno = ENOENT; return -1; }

    s64_disk_inode din;
    memset(&din, 0, sizeof(din));
    if (vfs->fs_view) {
        if (s64_fs_read_inode(vfs->fs_view, ino, &din) != 0) { errno = EIO; return -1; }
    }

    memset(st, 0, sizeof(*st));
    st->st_ino   = node->ino;
    st->st_uid   = din.uid;
    st->st_gid   = din.gid;
    st->st_nlink = din.links; /* 0 for orphan (unlinked but open) */
    st->st_atim = (struct timespec){(time_t)din.atime_sec, (long)din.atime_nsec};
    st->st_mtim = (struct timespec){(time_t)din.mtime_sec, (long)din.mtime_nsec};
    st->st_ctim = (struct timespec){(time_t)din.ctime_sec, (long)din.ctime_nsec};

    switch (node->type) {
        case S64_INODE_DIR:
            st->st_mode = din.mode ? din.mode : (S_IFDIR | 0755);
            st->st_size = din.size ? (off_t)din.size : 4096;
            break;
        case S64_INODE_FILE:
            st->st_mode = din.mode ? din.mode : (S_IFREG | 0644);
            st->st_size = (off_t)node->size;
            break;
        case S64_INODE_SYMLINK:
            st->st_mode = din.mode ? din.mode : (S_IFLNK | 0777);
            st->st_size = (off_t)node->size;
            break;
        default:
            st->st_mode = S_IFREG | 0644;
            break;
    }
    st->st_blksize = S64_BLOCK_SIZE;
    st->st_blocks = (blkcnt_t)(s64_data_blocks_for_size(din.size) * (S64_BLOCK_SIZE / 512u));
    return 0;
}

void s64_vfs_handle_ref(s64_vfs *vfs, uint64_t ino) {
    s64_inode *node = s64_inode_table_get(S64_IT(vfs), ino);
    if (node && node->handle_refs < UINT32_MAX) node->handle_refs++;
}

void s64_vfs_handle_unref(s64_vfs *vfs, uint64_t ino) {
    s64_inode *node = s64_inode_table_get(S64_IT(vfs), ino);
    if (node && node->handle_refs > 0) node->handle_refs--;
}

int s64_vfs_release_orphan(s64_vfs *vfs, s64_fs *fs, uint64_t ino) {
    if (!vfs || !fs || !ino) return 0;
    s64_inode *node = s64_inode_table_get(S64_IT(vfs), ino);
    if (!node) return 0;
    if (node->type != S64_INODE_FILE) return 0;
    if (node->handle_refs > 0) return 0; /* other fds still open */

    s64_disk_inode din;
    if (s64_fs_read_inode(fs, ino, &din) != 0) return -1;
    if (din.links != 0 || din.mode == 0) return 0; /* not an orphan */

    s64_debug_inode_death_precheck(vfs, fs, "inode_death_other", ino, 0, NULL);
    memset(&din, 0, sizeof(din));
    if (s64_fs_write_inode(fs, ino, &din) != 0) return -1;

    s64_inode_table_remove(S64_IT(vfs), ino);
    s64_inode_destroy(node);
    s64_vfs_push_free_ino(vfs, ino);
    return 0;
}

int s64_vfs_getattr(s64_vfs *vfs, const char *path, struct stat *st) {
    if (!vfs || !path || !st || path[0] != '/') {
        errno = EINVAL;
        return -1;
    }

    s64_inode *ino = s64_vfs_resolve_path(vfs, path);
    if (!ino) {
        if (errno == 0) errno = ENOENT;
        return -1;
    }

    s64_disk_inode din;
    memset(&din, 0, sizeof(din));
    if (vfs->fs_view) {
        if (s64_fs_read_inode(vfs->fs_view, ino->ino, &din) != 0) {
            errno = EIO;
            return -1;
        }
    }

    memset(st, 0, sizeof(*st));
    st->st_ino = ino->ino;
    st->st_uid = din.uid;
    st->st_gid = din.gid;
    st->st_nlink = din.links ? din.links : 1;
    st->st_atim = (struct timespec){(time_t)din.atime_sec, (long)din.atime_nsec};
    st->st_mtim = (struct timespec){(time_t)din.mtime_sec, (long)din.mtime_nsec};
    st->st_ctim = (struct timespec){(time_t)din.ctime_sec, (long)din.ctime_nsec};

    switch (ino->type) {
        case S64_INODE_DIR:
            st->st_mode = din.mode ? din.mode : (S_IFDIR | 0755);
            st->st_nlink = din.links ? din.links : 2;
            st->st_size = din.size ? (off_t)din.size : 4096;
            break;
        case S64_INODE_FILE:
            st->st_mode = din.mode ? din.mode : (S_IFREG | 0644);
            st->st_size = (off_t)ino->size;
            break;
        case S64_INODE_SYMLINK:
            st->st_mode = din.mode ? din.mode : (S_IFLNK | 0777);
            st->st_size = (off_t)ino->size;
            break;
        default:
            st->st_mode = S_IFREG | 0644;
            st->st_size = 0;
            break;
    }
    st->st_blksize = S64_BLOCK_SIZE;
    st->st_blocks = (blkcnt_t)(s64_data_blocks_for_size(din.size) * (S64_BLOCK_SIZE / 512u));

    return 0;
}

int s64_vfs_open(s64_vfs *vfs, const char *path, int flags) {
    (void)flags;
    if (!vfs || !path || path[0] != '/') {
        errno = EINVAL;
        return -1;
    }

    s64_inode *ino = s64_vfs_resolve_path(vfs, path);
    if (!ino) {
        if (errno == 0) errno = ENOENT;
        return -1;
    }
    if (ino->type == S64_INODE_DIR) {
        errno = EISDIR;
        return -1;
    }
    return 0;
}

static void s64_vfs_fill_dirent_stat(uint8_t type, struct stat *st) {
    memset(st, 0, sizeof(*st));
    if (type == (uint8_t)S64_INODE_DIR) {
        st->st_mode = S_IFDIR | 0755;
    } else if (type == (uint8_t)S64_INODE_SYMLINK) {
        st->st_mode = S_IFLNK | 0777;
    } else {
        st->st_mode = S_IFREG | 0644;
    }
}

int s64_vfs_readdir(s64_vfs *vfs, const char *path, s64_vfs_readdir_cb cb, void *user) {
    if (!vfs || !path || path[0] != '/' || !cb) {
        errno = EINVAL;
        return -1;
    }

    s64_inode *dir = s64_vfs_resolve_path(vfs, path);
    if (!dir) {
        if (errno == 0) errno = ENOENT;
        return -1;
    }
    if (dir->type != S64_INODE_DIR) {
        errno = ENOTDIR;
        return -1;
    }

    struct stat st;
    s64_vfs_fill_dirent_stat((uint8_t)S64_INODE_DIR, &st);
    if (cb(".", &st, user) != 0) {
        errno = EIO;
        return -1;
    }
    if (cb("..", &st, user) != 0) {
        errno = EIO;
        return -1;
    }

    for (size_t i = 0; i < dir->child_count; ++i) {
        const s64_dirent *de = &dir->children[i];
        s64_vfs_fill_dirent_stat(de->type, &st);
        if (cb(de->name, &st, user) != 0) {
            errno = EIO;
            return -1;
        }
    }
    return 0;
}

int s64_vfs_readdir_offset(s64_vfs *vfs, const char *path, uint64_t fh_ino,
                            off_t offset, s64_vfs_readdir_at_cb cb, void *user) {
    if (!vfs || !cb) { errno = EINVAL; return -1; }
    s64_inode *dir = NULL;
    if (fh_ino != 0) dir = s64_inode_table_get(S64_IT(vfs), fh_ino);
    if (!dir && path) dir = s64_vfs_resolve_path(vfs, path);
    if (!dir) { if (errno == 0) errno = ENOENT; return -1; }
    if (dir->type != S64_INODE_DIR) { errno = ENOTDIR; return -1; }

    struct stat st;
    if (offset == 0) {
        s64_vfs_fill_dirent_stat((uint8_t)S64_INODE_DIR, &st);
        if (cb(".", &st, 1, user) != 0) {
            return 0;
        }
        offset = 1;
    }
    if (offset == 1) {
        s64_vfs_fill_dirent_stat((uint8_t)S64_INODE_DIR, &st);
        if (cb("..", &st, 2, user) != 0) {
            return 0;
        }
        offset = 2;
    }
    size_t idx = (size_t)(offset - 2);
    while (idx < dir->child_count) {
        const s64_dirent *de = &dir->children[idx];
        s64_vfs_fill_dirent_stat(de->type, &st);
        off_t next_off = (off_t)(idx + 3);
        if (cb(de->name, &st, next_off, user) != 0) {
            return 0;
        }
        idx++;
    }
    return 0;
}

int s64_vfs_exists(s64_vfs *vfs, const char *path) {
    if (!vfs || !path || path[0] != '/') {
        errno = EINVAL;
        return -1;
    }
    return s64_vfs_resolve_path(vfs, path) ? 1 : 0;
}

ssize_t s64_vfs_read_file(s64_vfs *vfs, const char *path, void *buf, size_t maxlen) {
    return s64_vfs_read_file_at(vfs, path, buf, maxlen, 0);
}

ssize_t s64_vfs_read_file_at(s64_vfs *vfs, const char *path, void *buf, size_t maxlen, off_t offset) {
    if (!vfs || !path || path[0] != '/' || !buf) {
        errno = EINVAL;
        return -1;
    }
    if (offset < 0) {
        errno = EINVAL;
        return -1;
    }

    s64_inode *ino = s64_vfs_resolve_path(vfs, path);
    if (!ino) {
        if (errno == 0) errno = ENOENT;
        return -1;
    }
    if (ino->type != S64_INODE_FILE) {
        errno = EISDIR;
        return -1;
    }

    size_t start = (size_t)offset;
    if (start >= ino->size) {
        return 0;
    }

    size_t avail = ino->size - start;
    size_t nread = maxlen < avail ? maxlen : avail;
    if (nread == 0) {
        return 0;
    }

    if (ino->data) {
        memcpy(buf, (const uint8_t *)ino->data + start, nread);
        return (ssize_t)nread;
    }
    if (!vfs->fs_view) {
        errno = EIO;
        return -1;
    }

    s64_disk_inode din;
    if (s64_fs_read_inode(vfs->fs_view, ino->ino, &din) != 0) {
        return -1;
    }
    if (s64_fs_inode_read_at(vfs->fs_view, &din, (uint64_t)start, buf, nread) != 0) {
        S64_DBG("[s64] extent/data read failure: ino=%llu off=%zu len=%zu errno=%d\n",
                (unsigned long long)ino->ino, start, nread, errno);
        return -1;
    }
    return (ssize_t)nread;
}

static int s64_vfs_fill_rewrite_base(const s64_vfs *vfs, const s64_inode *file,
                                     uint8_t *dst, size_t old_size) {
    if (!file || file->type != S64_INODE_FILE || (!dst && old_size > 0)) {
        errno = EINVAL;
        return -1;
    }
    if (old_size == 0) {
        return 0;
    }
    if (file->data) {
        memcpy(dst, file->data, old_size);
        return 0;
    }
    if (!vfs || !vfs->fs_view) {
        errno = EIO;
        return -1;
    }
    s64_disk_inode din;
    if (s64_fs_read_inode(vfs->fs_view, file->ino, &din) != 0) {
        return -1;
    }
    return s64_fs_inode_read_all(vfs->fs_view, &din, dst, old_size);
}

static int s64_vfs_write_inode_payload_disk(s64_fs *fs, s64_inode *file, void *new_data, size_t len) {
    if (!fs || !file || file->type != S64_INODE_FILE) {
        free(new_data);
        errno = EINVAL;
        return -1;
    }
    /* Ownership rule: this helper always consumes new_data. */
    if (s64_fs_write_file_simple(fs, file->ino, new_data ? new_data : "", len) != 0) {
        free(new_data);
        return -1;
    }

    /* Do not retain the payload: a rewrite can be the whole file, and reads
     * already go to disk when file->data is NULL (as after mount). */
    free(new_data);
    free(file->data);
    file->data = NULL;
    file->size = len;

    /* mtime/ctime are stamped inside s64_fs_write_file_simple, where the
     * inode is already being written — no extra read/write round-trip here. */
    return 0;
}



int s64_vfs_write_file_disk(s64_vfs *vfs, s64_fs *fs, const char *path, const void *buf, size_t len) {
    if (!vfs || !fs || !path || path[0] != '/' || (!buf && len > 0)) {
        errno = EINVAL;
        return -1;
    }

    /* Split dirname + basename (heap splitter: legal paths reach ~4 KB). */
    char *dirpath = NULL;
    const char *basename = NULL;
    if (s64_split_parent_base_alloc("write", path, &dirpath, &basename) != 0) {
        return -1;
    }

    s64_inode *dir = s64_vfs_resolve_path(vfs, dirpath);
    free(dirpath);
    dirpath = NULL;
    if (!dir) {
        if (errno == 0) errno = ENOENT;
        return -1;
    }
    if (dir->type != S64_INODE_DIR) {
        errno = ENOTDIR;
        return -1;
    }

    /* Look for existing child file. */
    s64_inode *file = NULL;
    size_t file_idx = 0;
    if (s64_find_dirent_index(dir, basename, &file_idx)) {
        file = s64_inode_table_get(S64_IT(vfs), dir->children[file_idx].ino);
    }

    if (file && file->type != S64_INODE_FILE) {
        errno = file->type == S64_INODE_DIR ? EISDIR : EINVAL;
        return -1;
    }

    uint64_t payload = s64_data_blocks_for_size(len);
    if ((!file || len) && check_space(vfs, fs, payload + (file ? 0u : 2u)) != 0)
        return -1;
    /* Reserve the payload before creating a namespace entry. */
    void *new_data = NULL;
    if (len > 0) {
#ifdef S64_TESTING
        if (s64_test_fail_payload_alloc) {
            s64_test_fail_payload_alloc = 0;
            errno = ENOMEM;
            return -1;
        }
#endif
        new_data = malloc(len);
        if (!new_data) {
            errno = ENOMEM;
            return -1;
        }
        memcpy(new_data, buf, len);
    }

    int created_file = 0;
    if (!file) {
        s64_inode *staged = s64_inode_stage_new(vfs, S64_INODE_FILE, dir);
        if (!staged) {
            free(new_data);
            return -1;
        }
        if (s64_inode_table_add(S64_IT(vfs), staged->ino, staged) != 0) {
            (void)s64_vfs_push_free_ino(vfs, staged->ino);
            s64_inode_destroy(staged);
            free(new_data);
            return -1;
        }

        /* Initialize an on-disk inode for this file. */
        s64_disk_inode din;
        memset(&din, 0, sizeof(din));
        s64_inode_stamp(&din, S64_CREATE);
        din.mode        = (uint16_t)(S_IFREG | 0644);
        din.links       = 1;
        din.uid         = 0;
        din.gid         = 0;
        din.size        = 0;
        din.first_block = 0;
        if (s64_fs_write_inode_dsync(fs, staged->ino, &din) != 0) {
            s64_inode_table_unstage(vfs, staged);
            free(new_data);
            return -1;
        }
        if (s64_dirlog_append_namespace(vfs, fs, dir, staged->ino, S64_DIROP_CREATE, basename) != 0) {
            s64_disk_inode clear;
            s64_debug_inode_death_precheck(vfs, fs, "inode_death_create_fail",
                                           staged->ino, dir->ino, basename);
            memset(&clear, 0, sizeof(clear));
            (void)s64_fs_write_inode(fs, staged->ino, &clear);
            s64_inode_table_unstage(vfs, staged);
            free(new_data);
            return -1;
        }
        if (s64_upsert_child_sorted(dir, staged->ino, (uint8_t)S64_INODE_FILE, basename, NULL) != 0) {
            s64_disk_inode clear;
            s64_debug_inode_death_precheck(vfs, fs, "inode_death_create_fail",
                                           staged->ino, dir->ino, basename);
            memset(&clear, 0, sizeof(clear));
            (void)s64_fs_write_inode(fs, staged->ino, &clear);
            s64_inode_table_unstage(vfs, staged);
            free(new_data);
            return -1;
        }
        mark_dir_dirty(vfs, dir);
        if (maybe_flush_dir(vfs, fs, dir) != 0) {
            size_t rb_idx = 0;
            if (s64_find_dirent_index(dir, basename, &rb_idx)) {
                (void)s64_remove_child_index(dir, rb_idx);
            }
            s64_disk_inode clear;
            s64_debug_inode_death_precheck(vfs, fs, "inode_death_create_fail",
                                           staged->ino, dir->ino, basename);
            memset(&clear, 0, sizeof(clear));
            (void)s64_fs_write_inode(fs, staged->ino, &clear);
            s64_inode_table_unstage(vfs, staged);
            free(new_data);
            return -1;
        }
        file = staged;
        created_file = 1;
    }

    if (s64_vfs_write_inode_payload_disk(fs, file, new_data, len) != 0) {
        int err = errno;
        if (created_file) {
            (void)s64_vfs_unlink_disk(vfs, fs, path);
        }
        errno = err;
        return -1;
    }
    if (created_file) touch_dir(fs, dir, 0);
    return 0;
}

int s64_vfs_write_file_at_disk(s64_vfs *vfs, s64_fs *fs, const char *path,
                               const void *buf, size_t len, off_t offset) {
    if (offset < 0) {
        errno = EINVAL;
        return -1;
    }
    if (len == 0) return 0;

    s64_inode *file = s64_vfs_resolve_path(vfs, path);
    if (!file) {
        if (errno == 0) errno = ENOENT;
        return -1;
    }
    if (file->type != S64_INODE_FILE) {
        errno = EISDIR;
        return -1;
    }

    size_t off = (size_t)offset;
    if (off > SIZE_MAX - len) {
        errno = EFBIG;
        return -1;
    }
    size_t new_size = file->size;
    size_t end = off + len;
    if (end > new_size) {
        new_size = end;
    }

    if (len > 0 && off == file->size) {
        uint64_t extra = s64_data_blocks_for_size(new_size) - s64_data_blocks_for_size(file->size);
        if (check_space(vfs, fs, extra) != 0) return -1;
        if (s64_fs_extend_file(fs, file->ino, buf, len) != 0) {
            return -1;
        }
        free(file->data);
        file->data = NULL;
        file->size = new_size;
        return 0;
    }

    /* In-place fast path: write fits entirely within existing allocation. */
    if (len > 0 && end <= file->size) {
        if (s64_fs_write_file_inplace(fs, file->ino, buf, len, off) != 0) {
            return -1;
        }
        if (file->data) {
            memcpy((char *)file->data + off, buf, len);
        }
        return 0;
    }

    char *merged = NULL;
    if (check_space(vfs, fs, s64_data_blocks_for_size(new_size)) != 0) return -1;
    if (new_size > 0) {
        merged = (char *)calloc(1, new_size);
        if (!merged) {
            errno = ENOMEM;
            return -1;
        }
        if (file->size > 0) {
            if (s64_vfs_fill_rewrite_base(vfs, file, (uint8_t *)merged, file->size) != 0) {
                free(merged);
                return -1;
            }
        }
        if (len > 0) {
            memcpy(merged + off, buf, len);
        }
    }

    if (s64_vfs_write_inode_payload_disk(fs, file, merged, new_size) != 0) {
        return -1;
    }
    return 0;
}

int s64_vfs_truncate_disk(s64_vfs *vfs, s64_fs *fs, const char *path, uint64_t size) {
    s64_inode *file = s64_vfs_resolve_path(vfs, path);
    if (!file) {
        if (errno == 0) errno = ENOENT;
        return -1;
    }
    if (file->type != S64_INODE_FILE) {
        errno = EISDIR;
        return -1;
    }

    if ((uint64_t)(size_t)size != size) {
        errno = EFBIG; /* not representable in this build's size_t */
        return -1;
    }
    char *data = NULL;
    if (size && check_space(vfs, fs, s64_data_blocks_for_size(size)) != 0) return -1;
    if (size > 0) {
        data = (char *)calloc(1, (size_t)size);
        if (!data) {
            errno = ENOMEM;
            return -1;
        }
        size_t copy = file->size < (size_t)size ? file->size : (size_t)size;
        if (copy > 0) {
            if (s64_vfs_fill_rewrite_base(vfs, file, (uint8_t *)data, copy) != 0) {
                free(data);
                return -1;
            }
        }
    }

    if (s64_vfs_write_inode_payload_disk(fs, file, data, (size_t)size) != 0) {
        return -1;
    }
    return 0;
}

int s64_vfs_mkdir_disk(s64_vfs *vfs, s64_fs *fs, const char *path) {
    if (!vfs || !fs || !path || path[0] != '/') {
        errno = EINVAL;
        return -1;
    }
    if (strcmp(path, "/") == 0) return 0; /* root already exists */

    /* Split parent + basename (heap splitter: legal paths reach ~4 KB). */
    char *dirpath = NULL;
    const char *basename = NULL;
    if (s64_split_parent_base_alloc("mkdir", path, &dirpath, &basename) != 0) {
        return -1;
    }

    s64_inode *parent = s64_vfs_resolve_path(vfs, dirpath);
    free(dirpath);
    dirpath = NULL;
    if (!parent) {
        if (errno == 0) errno = ENOENT;
        return -1;
    }
    if (parent->type != S64_INODE_DIR) {
        errno = ENOTDIR;
        return -1;
    }

    /* Writer-side depth cap (spec: directory depth ≤ S64_DIR_DEPTH_MAX,
     * root children = depth 1). Slim64FS never creates deeper trees so
     * embedded readers can size fixed traversal stacks; foreign images with
     * deeper trees are still read/tolerated. */
    {
        /* Bounded walk: a malformed image can give the parent chain a cycle. */
        unsigned depth = 0;
        for (const s64_inode *p = parent; p && p->parent && depth <= S64_DIR_DEPTH_MAX;
             p = p->parent) depth++;
        if (depth + 1u > S64_DIR_DEPTH_MAX) {
            errno = ENAMETOOLONG;
            return -1;
        }
    }

    /* Check if directory already exists. */
    size_t existing_idx = 0;
    if (s64_find_dirent_index(parent, basename, &existing_idx)) {
        s64_dirent *de = &parent->children[existing_idx];
            s64_inode *existing = s64_inode_table_get(S64_IT(vfs), de->ino);
            (void)existing;
            errno = EEXIST;
            return -1;
    }

    if (check_space(vfs, fs, 3) != 0) return -1;
    s64_inode *dir = s64_inode_stage_new(vfs, S64_INODE_DIR, parent);
    if (!dir) return -1;
    if (s64_inode_table_add(S64_IT(vfs), dir->ino, dir) != 0) {
        (void)s64_vfs_push_free_ino(vfs, dir->ino);
        s64_inode_destroy(dir);
        return -1;
    }

    /* Allocate one data block for "." and "..". */
    uint64_t blkno = 0;
    if (s64_fs_find_run(fs, 1, &blkno) != 0) {
        s64_inode_table_unstage(vfs, dir);
        return -1;
    }
    if (s64_fs_mark_run(fs, blkno, 1) != 0) {
        s64_inode_table_unstage(vfs, dir);
        return -1;
    }

    uint8_t *blk = (uint8_t *)calloc(1, S64_BLOCK_DATA_SIZE);
    if (!blk) {
        errno = ENOMEM;
        (void)s64_fs_free_block(fs, blkno);
        s64_inode_table_unstage(vfs, dir);
        return -1;
    }
    size_t off = 0;

    /* "." */
    size_t w = 0;
    if (s64_dirent_pack(blk + off, S64_BLOCK_DATA_SIZE - off, dir->ino, 2, ".", &w) != 0) {
        free(blk);
        (void)s64_fs_free_block(fs, blkno);
        s64_inode_table_unstage(vfs, dir);
        return -1;
    }
    off += w;

    /* ".." */
    if (s64_dirent_pack(blk + off, S64_BLOCK_DATA_SIZE - off, parent->ino, 2, "..", &w) != 0) {
        free(blk);
        (void)s64_fs_free_block(fs, blkno);
        s64_inode_table_unstage(vfs, dir);
        return -1;
    }
    off += w;

    if (s64_fs_write_data_block(fs, blkno, blk, off) != 0) {
        free(blk);
        (void)s64_fs_free_block(fs, blkno);
        s64_inode_table_unstage(vfs, dir);
        return -1;
    }
    free(blk);

    /* Initialize on-disk inode for directory. */
    s64_disk_inode din;
    memset(&din, 0, sizeof(din));
    din.mode        = (uint16_t)(S_IFDIR | 0755);
    din.links       = 2;
    din.uid         = 0;
    din.gid         = 0;
    din.size        = (uint64_t)off;
    din.first_block = blkno;
    s64_inode_stamp(&din, S64_CREATE);

    if (s64_fs_write_inode_dsync(fs, dir->ino, &din) != 0) {
        (void)s64_fs_free_block(fs, blkno);
        s64_inode_table_unstage(vfs, dir);
        return -1;
    }

    /* Parent gains one more hard-link (the new ".." from the child); fold the
     * mkdir-caused mtime/ctime bump into this same write instead of a
     * separate read-modify-write pass over the parent inode. */
    int parent_link_incremented = 0;
    s64_disk_inode pdin;
    if (s64_fs_read_inode(fs, parent->ino, &pdin) == 0) {
        if (pdin.links < 0xFFFFu) {
            pdin.links++;
            pdin.mtime_sec = pdin.ctime_sec = din.ctime_sec;
            pdin.mtime_nsec = pdin.ctime_nsec = din.ctime_nsec;
            if (s64_fs_write_inode(fs, parent->ino, &pdin) == 0) {
                parent_link_incremented = 1;
            }
        }
    }

    if (s64_dirlog_append_namespace(vfs, fs, parent, dir->ino, S64_DIROP_CREATE, basename) != 0) {
        if (parent_link_incremented) {
            s64_disk_inode rb_pdin;
            if (s64_fs_read_inode(fs, parent->ino, &rb_pdin) == 0 && rb_pdin.links > 0) {
                rb_pdin.links--;
                (void)s64_fs_write_inode(fs, parent->ino, &rb_pdin);
            }
        }
        s64_disk_inode clear;
        s64_debug_inode_death_precheck(vfs, fs, "inode_death_mkdir_fail",
                                       dir->ino, parent->ino, basename);
        memset(&clear, 0, sizeof(clear));
        /* Zero the inode (break the block reference) before freeing blocks,
         * so a crash mid-cleanup leaves a recoverable orphan rather than a
         * bitmap-free-but-still-referenced block (race-to-idle / fill-or-kill). */
        (void)s64_fs_write_inode(fs, dir->ino, &clear);
        (void)s64_fs_inode_free_blocks(fs, &din);
        s64_inode_table_unstage(vfs, dir);
        return -1;
    }
    if (s64_upsert_child_sorted(parent, dir->ino, (uint8_t)S64_INODE_DIR, basename, NULL) != 0) {
        if (parent_link_incremented) {
            s64_disk_inode rb_pdin;
            if (s64_fs_read_inode(fs, parent->ino, &rb_pdin) == 0 && rb_pdin.links > 0) {
                rb_pdin.links--;
                (void)s64_fs_write_inode(fs, parent->ino, &rb_pdin);
            }
        }
        s64_disk_inode clear;
        s64_debug_inode_death_precheck(vfs, fs, "inode_death_mkdir_fail",
                                       dir->ino, parent->ino, basename);
        memset(&clear, 0, sizeof(clear));
        /* Zero the inode (break the block reference) before freeing blocks,
         * so a crash mid-cleanup leaves a recoverable orphan rather than a
         * bitmap-free-but-still-referenced block (race-to-idle / fill-or-kill). */
        (void)s64_fs_write_inode(fs, dir->ino, &clear);
        (void)s64_fs_inode_free_blocks(fs, &din);
        s64_inode_table_unstage(vfs, dir);
        return -1;
    }
    mark_dir_dirty(vfs, parent);
    if (maybe_flush_dir(vfs, fs, parent) != 0) {
        size_t rb_idx = 0;
        if (s64_find_dirent_index(parent, basename, &rb_idx)) {
            (void)s64_remove_child_index(parent, rb_idx);
        }
        if (parent_link_incremented) {
            s64_disk_inode rb_pdin;
            if (s64_fs_read_inode(fs, parent->ino, &rb_pdin) == 0 && rb_pdin.links > 0) {
                rb_pdin.links--;
                (void)s64_fs_write_inode(fs, parent->ino, &rb_pdin);
            }
        }
        s64_disk_inode clear;
        s64_debug_inode_death_precheck(vfs, fs, "inode_death_mkdir_fail",
                                       dir->ino, parent->ino, basename);
        memset(&clear, 0, sizeof(clear));
        /* Zero the inode (break the block reference) before freeing blocks,
         * so a crash mid-cleanup leaves a recoverable orphan rather than a
         * bitmap-free-but-still-referenced block (race-to-idle / fill-or-kill). */
        (void)s64_fs_write_inode(fs, dir->ino, &clear);
        (void)s64_fs_inode_free_blocks(fs, &din);
        s64_inode_table_unstage(vfs, dir);
        return -1;
    }

    return 0;
}


int s64_vfs_unlink_disk(s64_vfs *vfs, s64_fs *fs, const char *path) {
    if (!vfs || !fs || !path || path[0] != '/') {
        errno = EINVAL;
        return -1;
    }
    if (strcmp(path, "/") == 0) {
        errno = EISDIR;
        return -1;
    }

    char *parent_path = NULL;
    const char *basename = NULL;
    if (s64_split_parent_base_alloc("unlink", path, &parent_path, &basename) != 0) {
        return -1;
    }

    s64_inode *parent = s64_vfs_resolve_path(vfs, parent_path);
    free(parent_path);
    parent_path = NULL;
    if (!parent) {
        if (errno == 0) errno = ENOENT;
        return -1;
    }
    if (parent->type != S64_INODE_DIR) {
        errno = ENOTDIR;
        return -1;
    }

    size_t idx = 0;
    if (s64_find_dirent_index(parent, basename, &idx)) {
            s64_dirent *de = &parent->children[idx];
            s64_inode *child = s64_inode_table_get(S64_IT(vfs), de->ino);
            if (!child) {
        if (errno == 0) errno = ENOENT;
        return -1;
    }
            if (child->type == S64_INODE_DIR) {
                errno = EISDIR;
                return -1;
            }
            if (budget_space(vfs, fs, 0) != 0) return -1;
            if (s64_dirlog_append_namespace(vfs, fs, parent, child->ino, S64_DIROP_DELETE, basename) != 0) {
                return -1;
            }
            uint64_t removed_ino = child->ino;
            if (s64_remove_child_index(parent, idx) != 0) {
                S64_DBG("[s64] unlink detach fail: parent=%llu name=%s child_ino=%llu idx=%zu\n",
                        (unsigned long long)parent->ino, basename,
                        (unsigned long long)removed_ino, idx);
                return -1;
            }
            if (s64_find_dirent_index(parent, basename, NULL)) {
                S64_DBG("[s64] unlink postcondition fail: parent=%llu name=%s still present\n",
                        (unsigned long long)parent->ino, basename);
                assert(!s64_find_dirent_index(parent, basename, NULL));
            }
            s64_disk_inode din;
            if (s64_fs_read_inode(fs, child->ino, &din) != 0) {
                return -1;
            }
            uint16_t links_before = din.links;
            if (links_before > 0) {
                din.links = (uint16_t)(links_before - 1u);
            }
            int became_orphan = (links_before > 0 && din.links == 0);
            s64_disk_inode old_din = din;
            if (became_orphan) {
                s64_debug_inode_death_precheck(vfs, fs, "inode_death_unlink",
                                               child->ino, parent->ino, basename);
                uint16_t keep_mode = din.mode;
                memset(&din, 0, sizeof(din));
                if (child->handle_refs > 0) {
                    /* Open handles remain: keep a mode-only orphan (same
                     * protocol as rename-overwrite) so the ino cannot be
                     * recycled under a live fh; s64_release reclaims it
                     * when the last fd closes. */
                    din.mode = keep_mode;
                }
            }
            if (s64_fs_write_inode(fs, child->ino, &din) != 0) {
                return -1;
            }
            /* The tombstone is the commit point. Cleanup failure after it is a
             * reclaimable leak, not a reason to expose referenced-free blocks. */
            if (became_orphan && old_din.first_block != 0 &&
                s64_fs_inode_free_blocks(fs, &old_din) != 0) {
                S64_DBG("[s64] leak: failed to free unlinked inode %llu blocks\n",
                        (unsigned long long)child->ino);
            }

            if (became_orphan && child->handle_refs == 0) {
                uint64_t freed_ino = child->ino;
                s64_inode_table_remove(S64_IT(vfs), child->ino);
                s64_inode_destroy(child);
                s64_vfs_push_free_ino(vfs, freed_ino);
            }
            if (s64_find_dirent_index(parent, basename, NULL)) {
                S64_DBG("[s64] unlink postcondition fail: parent=%llu name=%s still present\n",
                        (unsigned long long)parent->ino, basename);
                assert(!s64_find_dirent_index(parent, basename, NULL));
            }
            s64_debug_verify_dir_basic(parent, "unlink");
            s64_debug_verify_dir_lifecycle(vfs, fs, parent, parent->ino,
                                           "verify_after_unlink", 0, 0);

            touch_dir(fs, parent, 0);
            mark_dir_dirty(vfs, parent);
            if (maybe_flush_dir(vfs, fs, parent) != 0) {
                return -1;
            }
            return 0;
    }

    errno = ENOENT;
    return -1;
}

int s64_vfs_rmdir_disk(s64_vfs *vfs, s64_fs *fs, const char *path) {
    if (!vfs || !fs || !path || path[0] != '/') {
        errno = EINVAL;
        return -1;
    }
    if (strcmp(path, "/") == 0) {
        errno = EINVAL;
        return -1;
    }

    char *parent_path = NULL;
    const char *basename = NULL;
    if (s64_split_parent_base_alloc("rmdir", path, &parent_path, &basename) != 0) {
        return -1;
    }

    s64_inode *parent = s64_vfs_resolve_path(vfs, parent_path);
    free(parent_path);
    parent_path = NULL;
    if (!parent) {
        if (errno == 0) errno = ENOENT;
        return -1;
    }
    if (parent->type != S64_INODE_DIR) {
        errno = ENOTDIR;
        return -1;
    }

    size_t idx = 0;
    if (s64_find_dirent_index(parent, basename, &idx)) {
            s64_dirent *de = &parent->children[idx];
            s64_inode *child = s64_inode_table_get(S64_IT(vfs), de->ino);
            if (!child) {
        if (errno == 0) errno = ENOENT;
        return -1;
    }
            if (child->type != S64_INODE_DIR) {
                errno = ENOTDIR;
                return -1;
            }

            s64_disk_inode din;
            if (s64_fs_read_inode(fs, child->ino, &din) != 0) {
                return -1;
            }
            if (child->child_count > 0) {
                S64_DBG(
                        "[s64] rmdir ENOTEMPTY: dir_ino=%llu path=%s child_count=%zu caller=%s pid=%ld uid=%ld gid=%ld\n",
                        (unsigned long long)child->ino, path, child->child_count,
                        s64_tls_caller.comm[0] ? s64_tls_caller.comm : "-",
                        (long)s64_tls_caller.pid, (long)s64_tls_caller.uid, (long)s64_tls_caller.gid);
                s64_debug_verify_dir_lifecycle(vfs, fs, child, child->ino,
                                               "verify_enotempty_victim", 1, 0);
                errno = ENOTEMPTY;
                return -1;
            }
            if (budget_space(vfs, fs, 0) != 0) return -1;
            if (s64_dirlog_append_namespace(vfs, fs, parent, child->ino, S64_DIROP_DELETE, basename) != 0) {
                return -1;
            }
            uint64_t removed_ino = child->ino;
            if (s64_remove_child_index(parent, idx) != 0) {
                S64_DBG("[s64] rmdir detach fail: parent=%llu name=%s child_ino=%llu idx=%zu\n",
                        (unsigned long long)parent->ino, basename,
                        (unsigned long long)removed_ino, idx);
                return -1;
            }
            if (s64_find_dirent_index(parent, basename, NULL)) {
                S64_DBG("[s64] rmdir postcondition fail: parent=%llu name=%s still present\n",
                        (unsigned long long)parent->ino, basename);
                assert(!s64_find_dirent_index(parent, basename, NULL));
            }
            if (s64_parent_contains_ino(parent, removed_ino)) {
                S64_DBG("[s64] rmdir postcondition fail: parent=%llu still contains removed ino=%llu\n",
                        (unsigned long long)parent->ino, (unsigned long long)removed_ino);
                assert(!s64_parent_contains_ino(parent, removed_ino));
            }
            s64_disk_inode old_din = din;
            din.links = 0;
            s64_debug_inode_death_precheck(vfs, fs, "inode_death_rmdir",
                                           child->ino, parent->ino, basename);
            /* Pass a pointer-detached inode through dirlog cleanup so its first
             * durable write retires both the data run and the log chain. */
            din.first_block = 0;
            din.size = 0;
            if (s64_dirlog_free_chain(fs, &din, child->ino) != 0) {
                return -1;
            }
            memset(&din, 0, sizeof(din));
            if (s64_fs_write_inode(fs, child->ino, &din) != 0) {
                return -1;
            }
            if (old_din.first_block != 0 && s64_fs_inode_free_blocks(fs, &old_din) != 0) {
                S64_DBG("[s64] leak: failed to free removed directory %llu blocks\n",
                        (unsigned long long)child->ino);
            }

            uint64_t freed_ino = child->ino;
            uint32_t open_refs = child->handle_refs;
            s64_inode_table_remove(S64_IT(vfs), child->ino);
            s64_inode_destroy(child);
            /* Directory handles have no orphan-reclaim path; if any are still
             * open, retire the ino for this mount instead of recycling it
             * under a live fh (stale-handle aliasing). */
            if (open_refs == 0) {
                s64_vfs_push_free_ino(vfs, freed_ino);
            }
            if (s64_find_dirent_index(parent, basename, NULL)) {
                S64_DBG("[s64] rmdir postcondition fail: parent=%llu name=%s still present\n",
                        (unsigned long long)parent->ino, basename);
                assert(!s64_find_dirent_index(parent, basename, NULL));
            }
            s64_debug_verify_dir_basic(parent, "rmdir");
            s64_debug_verify_dir_lifecycle(vfs, fs, parent, parent->ino,
                                           "verify_after_rmdir", 1, 0);

            /* Parent loses the ".." back-link from the removed child. */
            touch_dir(fs, parent, -1);

            mark_dir_dirty(vfs, parent);
            if (maybe_flush_dir(vfs, fs, parent) != 0) {
                return -1;
            }
            return 0;
    }

    errno = ENOENT;
    return -1;
}

int s64_vfs_rename_disk(s64_vfs *vfs, s64_fs *fs, const char *from, const char *to, unsigned int flags) {
    if (flags & ~1u) {
        errno = EINVAL;
        return -1;
    }

    if (!vfs || !fs || !from || !to || strcmp(from, "/") == 0 || strcmp(to, "/") == 0) {
        errno = EINVAL;
        return -1;
    }


    /* Heap splitters: legal paths reach ~4 KB. The base pointers point into
     * the caller's from/to strings, so the parent copies can be freed as soon
     * as both parents are resolved. */
    char *from_parent_path = NULL;
    char *to_parent_path = NULL;
    const char *from_base = NULL;
    const char *to_base = NULL;
    if (s64_split_parent_base_alloc("rename", from, &from_parent_path, &from_base) != 0) {
        return -1;
    }
    if (s64_split_parent_base_alloc("rename", to, &to_parent_path, &to_base) != 0) {
        free(from_parent_path);
        return -1;
    }

    s64_inode *from_parent = s64_vfs_resolve_path(vfs, from_parent_path);
    s64_inode *to_parent = s64_vfs_resolve_path(vfs, to_parent_path);
    free(from_parent_path);
    free(to_parent_path);
    if (!from_parent || !to_parent) {
        errno = ENOENT;
        return -1;
    }
    if (from_parent->type != S64_INODE_DIR || to_parent->type != S64_INODE_DIR) {
        errno = ENOTDIR;
        return -1;
    }
    size_t from_idx = 0;
    if (!s64_find_dirent_index(from_parent, from_base, &from_idx)) {
        errno = ENOENT;
        return -1;
    }
    if (strcmp(from, to) == 0) {
        if (flags & 1u) { errno = EEXIST; return -1; }
        return 0;
    }
    s64_dirent from_ent = from_parent->children[from_idx];

    s64_inode *child = s64_inode_table_get(S64_IT(vfs), from_ent.ino);
    if (!child) {
        if (errno == 0) errno = ENOENT;
        return -1;
    }
    if (child->type == S64_INODE_DIR && s64_is_ancestor(child, to_parent)) {
        errno = EINVAL;
        return -1;
    }

    size_t to_idx = 0;
    int target_found = s64_find_dirent_index(to_parent, to_base, &to_idx);
    if ((flags & 1u) && target_found) {
        errno = EEXIST;
        return -1;
    }
    s64_inode *target = NULL;
    s64_disk_inode target_din;
    int have_target_din = 0;
    uint64_t replaced_ino = 0;
    s64_dir_snapshot snap_from = {0};
    s64_dir_snapshot snap_to = {0};
    int mutated_children = 0;
    s64_inode *old_parent = child->parent;
    if (target_found) {
        target = s64_inode_table_get(S64_IT(vfs), to_parent->children[to_idx].ino);
        if (!target) {
        if (errno == 0) errno = ENOENT;
        return -1;
    }
        if (child->type == S64_INODE_DIR) {
            if (target->type != S64_INODE_DIR) {
                errno = ENOTDIR;
                return -1;
            }
            if (target->child_count > 0) {
                errno = ENOTEMPTY;
                return -1;
            }
        } else if (target->type == S64_INODE_DIR) {
            errno = EISDIR;
            return -1;
        }
        if (s64_fs_read_inode(fs, target->ino, &target_din) != 0) return -1;
        replaced_ino = target->ino;
        have_target_din = 1;
    }

    /* Both parents can need new logs and fresh directory runs. A moved
     * directory also rewrites "..". */
    const size_t names_per_block = (S64_BLOCK_DATA_SIZE - 2u * S64_DIRENT_HDR_SIZE - 5u) /
                                   (S64_DIRENT_HDR_SIZE + S64_NAME_MAX + 1u);
    uint64_t extra = 2;
    if (from_parent != to_parent) {
        extra += 1u + to_parent->child_count / names_per_block;
        if (child->type == S64_INODE_DIR) extra += 1u + child->child_count / names_per_block;
    }
    if (check_space(vfs, fs, extra) != 0) return -1;
    uint64_t from_seq = s64_dirlog_next_seq(vfs, from_parent);
    if (s64_dirlog_append_namespace_with_seq(vfs, fs, from_parent, from_seq, from_ent.ino, S64_DIROP_RENAME_FROM, from_base) != 0) {
        return -1;
    }
    uint64_t to_seq = (to_parent == from_parent) ? from_seq : s64_dirlog_next_seq(vfs, to_parent);
    if (s64_dirlog_append_namespace_with_seq(vfs, fs, to_parent, to_seq, from_ent.ino, S64_DIROP_RENAME_TO, to_base) != 0) {
        return -1;
    }

    if (s64_dir_snapshot_take(from_parent, &snap_from) != 0) {
        return -1;
    }
    if (to_parent != from_parent) {
        if (s64_dir_snapshot_take(to_parent, &snap_to) != 0) {
            s64_dir_snapshot_release(&snap_from);
            return -1;
        }
    }

    /* Same-parent rename can update in place after optional overwrite removal. */
    if (from_parent == to_parent) {
        if (s64_remove_child_index(from_parent, from_idx) != 0) {
            S64_DBG("[s64] rename detach fail(same-parent): parent=%llu from=%s to=%s child_ino=%llu idx=%zu\n",
                    (unsigned long long)from_parent->ino, from_base, to_base,
                    (unsigned long long)from_ent.ino, from_idx);
            goto rename_rollback;
        }
        mutated_children = 1;
        if (s64_upsert_child_sorted(from_parent, from_ent.ino, from_ent.type, to_base, NULL) != 0) goto rename_rollback;
        mark_dir_dirty(vfs, from_parent);
        if (maybe_flush_dir(vfs, fs, from_parent) != 0) goto rename_rollback;

        if (target_found && to_idx != from_idx) {
            s64_retire_overwrite_target(vfs, fs, target, &target_din);
        }
        if (!s64_find_dirent_index(from_parent, to_base, NULL) || s64_find_dirent_index(from_parent, from_base, NULL)) {
            S64_DBG("[s64] rename postcondition fail(same-parent): parent=%llu from=%s to=%s child=%llu\n",
                    (unsigned long long)from_parent->ino, from_base, to_base,
                    (unsigned long long)from_ent.ino);
            assert(s64_find_dirent_index(from_parent, to_base, NULL));
            assert(!s64_find_dirent_index(from_parent, from_base, NULL));
        }
        s64_debug_verify_dir_basic(from_parent, "rename-same-parent");
        s64_debug_verify_dir_lifecycle(vfs, fs, from_parent, from_parent->ino,
                                       "verify_after_rename_same_parent", 1, 0);
        if (target_found && replaced_ino != 0) {
            s64_debug_verify_dir_lifecycle(vfs, fs, from_parent, from_parent->ino,
                                           "verify_after_rename_overwrite", 1, replaced_ino);
        }
        touch_ctime(fs, child->ino);
        touch_dir(fs, from_parent,
                  (target_found && child->type == S64_INODE_DIR) ? -1 : 0);
        s64_dir_snapshot_release(&snap_from);
        s64_dir_snapshot_release(&snap_to);
        return 0;
    }

    /* Cross-directory ordering:
     * 1) stage new destination entry and flush destination parent
     * 2) remove old source entry and flush source parent
     * 3) cleanup overwritten target inode, if any
     */
    if (target_found) {
        if (s64_upsert_child_sorted(to_parent, from_ent.ino, from_ent.type, to_base, NULL) != 0) goto rename_rollback;
        mutated_children = 1;
        mark_dir_dirty(vfs, to_parent);
        if (maybe_flush_dir(vfs, fs, to_parent) != 0) goto rename_rollback;
#ifdef S64_CRASH_INJECT
        if (getenv("S64_CRASH_AFTER_DST_FLUSH")) {
            fprintf(stderr, "[crash-inject] aborting after to_parent flush (overwrite path)\n");
            abort();
        }
#endif

        if (s64_remove_child_index(from_parent, from_idx) != 0) {
            S64_DBG("[s64] rename detach fail(cross-parent overwrite): from_parent=%llu from=%s to_parent=%llu to=%s child_ino=%llu idx=%zu\n",
                    (unsigned long long)from_parent->ino, from_base,
                    (unsigned long long)to_parent->ino, to_base,
                    (unsigned long long)from_ent.ino, from_idx);
            goto rename_rollback;
        }
        child->parent = to_parent;
        mark_dir_dirty(vfs, from_parent);
        if (maybe_flush_dir(vfs, fs, from_parent) != 0) goto rename_rollback;

        if (have_target_din) {
            s64_retire_overwrite_target(vfs, fs, target, &target_din);
        }
        if (!s64_find_dirent_index(to_parent, to_base, NULL) || s64_find_dirent_index(from_parent, from_base, NULL) ||
            child->parent != to_parent) {
            S64_DBG("[s64] rename postcondition fail(cross-overwrite): from_parent=%llu from=%s to_parent=%llu to=%s child=%llu child_parent=%llu\n",
                    (unsigned long long)from_parent->ino, from_base,
                    (unsigned long long)to_parent->ino, to_base, (unsigned long long)from_ent.ino,
                    child->parent ? (unsigned long long)child->parent->ino : 0ull);
            assert(s64_find_dirent_index(to_parent, to_base, NULL));
            assert(!s64_find_dirent_index(from_parent, from_base, NULL));
            assert(child->parent == to_parent);
        }
        s64_debug_verify_dir_basic(from_parent, "rename-cross-overwrite-from");
        s64_debug_verify_dir_basic(to_parent, "rename-cross-overwrite-to");
        s64_debug_verify_dir_lifecycle(vfs, fs, from_parent, from_parent->ino,
                                       "verify_after_rename_cross_parent", 1, 0);
        s64_debug_verify_dir_lifecycle(vfs, fs, to_parent, to_parent->ino,
                                       "verify_after_rename_cross_parent", 1, 0);
        if (replaced_ino != 0) {
            s64_debug_verify_dir_lifecycle(vfs, fs, to_parent, to_parent->ino,
                                           "verify_after_rename_overwrite", 1, replaced_ino);
        }
        touch_ctime(fs, child->ino);
        touch_dir(fs, from_parent, child->type == S64_INODE_DIR ? -1 : 0);
        touch_dir(fs, to_parent, 0);
        if (child->type == S64_INODE_DIR) mark_dir_dirty(vfs, child); /* rewrite its ".." */
        s64_dir_snapshot_release(&snap_from);
        s64_dir_snapshot_release(&snap_to);
        return 0;
    }

    if (s64_upsert_child_sorted(to_parent, from_ent.ino, from_ent.type, to_base, NULL) != 0) goto rename_rollback;
    mutated_children = 1;
    mark_dir_dirty(vfs, to_parent);
    if (maybe_flush_dir(vfs, fs, to_parent) != 0) goto rename_rollback;
#ifdef S64_CRASH_INJECT
    if (getenv("S64_CRASH_AFTER_DST_FLUSH")) {
        fprintf(stderr, "[crash-inject] aborting after to_parent flush (non-overwrite path)\n");
        abort();
    }
#endif
    if (s64_remove_child_index(from_parent, from_idx) != 0) {
        S64_DBG("[s64] rename detach fail(cross-parent): from_parent=%llu from=%s to_parent=%llu to=%s child_ino=%llu idx=%zu\n",
                (unsigned long long)from_parent->ino, from_base,
                (unsigned long long)to_parent->ino, to_base,
                (unsigned long long)from_ent.ino, from_idx);
        goto rename_rollback;
    }
    child->parent = to_parent;
    if (!s64_find_dirent_index(to_parent, to_base, NULL) || s64_find_dirent_index(from_parent, from_base, NULL) ||
        child->parent != to_parent) {
        S64_DBG("[s64] rename postcondition fail(cross): from_parent=%llu from=%s to_parent=%llu to=%s child=%llu child_parent=%llu\n",
                (unsigned long long)from_parent->ino, from_base,
                (unsigned long long)to_parent->ino, to_base, (unsigned long long)from_ent.ino,
                child->parent ? (unsigned long long)child->parent->ino : 0ull);
        assert(s64_find_dirent_index(to_parent, to_base, NULL));
        assert(!s64_find_dirent_index(from_parent, from_base, NULL));
        assert(child->parent == to_parent);
    }
    s64_debug_verify_dir_basic(from_parent, "rename-cross-from");
    s64_debug_verify_dir_basic(to_parent, "rename-cross-to");
    s64_debug_verify_dir_lifecycle(vfs, fs, from_parent, from_parent->ino,
                                   "verify_after_rename_cross_parent", 1, 0);
    s64_debug_verify_dir_lifecycle(vfs, fs, to_parent, to_parent->ino,
                                   "verify_after_rename_cross_parent", 1, 0);
    mark_dir_dirty(vfs, from_parent);
    if (maybe_flush_dir(vfs, fs, from_parent) != 0) goto rename_rollback;
    touch_ctime(fs, child->ino);
    touch_dir(fs, from_parent, child->type == S64_INODE_DIR ? -1 : 0);
    touch_dir(fs, to_parent, child->type == S64_INODE_DIR ? 1 : 0);
    if (child->type == S64_INODE_DIR) mark_dir_dirty(vfs, child); /* rewrite its ".." */
    s64_dir_snapshot_release(&snap_from);
    s64_dir_snapshot_release(&snap_to);
    return 0;

rename_rollback:
    {
        int saved_errno = errno ? errno : EIO;
        if (mutated_children) {
            s64_dir_snapshot_restore(from_parent, &snap_from);
            if (to_parent != from_parent) {
                s64_dir_snapshot_restore(to_parent, &snap_to);
            }
            child->parent = old_parent;
            mark_dir_dirty(vfs, from_parent);
            (void)maybe_flush_dir(vfs, fs, from_parent);
            if (to_parent != from_parent) {
                mark_dir_dirty(vfs, to_parent);
                (void)maybe_flush_dir(vfs, fs, to_parent);
            }
        }
        /* A same-parent rename appends a complete FROM/TO pair to the dirlog
         * before mutating, and rollback cannot unwrite it: a crash before the
         * next dir flush would replay the rename the caller saw fail. Append a
         * reversing pair — and a CREATE for a displaced target whose inode is
         * still intact — so replay nets out to the pre-rename namespace.
         * (Cross-parent pairs split across two per-directory logs already
         * revert on replay: a dangling FROM removes nothing, a TO without its
         * FROM is ignored.) Best-effort: on append failure the pre-existing
         * exposure stands, no new state is introduced. */
        if (from_parent == to_parent) {
            uint64_t undo_seq = s64_dirlog_next_seq(vfs, from_parent);
            if (s64_dirlog_append_namespace_with_seq(vfs, fs, from_parent, undo_seq, from_ent.ino,
                                                     S64_DIROP_RENAME_FROM, to_base) == 0) {
                (void)s64_dirlog_append_namespace_with_seq(vfs, fs, from_parent, undo_seq, from_ent.ino,
                                                           S64_DIROP_RENAME_TO, from_base);
            }
            if (target_found && replaced_ino != 0) {
                (void)s64_dirlog_append_namespace(vfs, fs, from_parent, replaced_ino,
                                                  S64_DIROP_CREATE, to_base);
            }
        }
        errno = saved_errno;
    }
    s64_dir_snapshot_release(&snap_from);
    s64_dir_snapshot_release(&snap_to);
    return -1;
}

int s64_vfs_symlink_disk(s64_vfs *vfs, s64_fs *fs, const char *target, const char *linkpath) {
    if (!vfs || !fs || !target || !linkpath || linkpath[0] != '/') {
        errno = EINVAL;
        return -1;
    }
    if (target[0] == '\0') {
        errno = ENOENT; /* POSIX; readlink relies on targets being non-empty */
        return -1;
    }
    if (strlen(target) > S64_BLOCK_DATA_SIZE - 1u) {
        errno = ENAMETOOLONG;
        return -1;
    }

    char *parent_path = NULL;
    const char *base = NULL;
    if (s64_split_parent_base_alloc("symlink", linkpath, &parent_path, &base) != 0) {
        return -1;
    }

    s64_inode *parent = s64_vfs_resolve_path(vfs, parent_path);
    free(parent_path);
    parent_path = NULL;
    if (!parent) {
        if (errno == 0) errno = ENOENT;
        return -1;
    }
    if (parent->type != S64_INODE_DIR) {
        errno = ENOTDIR;
        return -1;
    }
    if (s64_find_dirent_index(parent, base, NULL)) {
        errno = EEXIST;
        return -1;
    }

    if (check_space(vfs, fs, 3) != 0) return -1;
    s64_inode *link = s64_inode_stage_new(vfs, S64_INODE_SYMLINK, parent);
    if (!link) return -1;
    if (s64_inode_table_add(S64_IT(vfs), link->ino, link) != 0) {
        (void)s64_vfs_push_free_ino(vfs, link->ino);
        s64_inode_destroy(link);
        return -1;
    }
    link->size = strlen(target);
    if (link->size > 0) {
        link->data = malloc(link->size);
        if (!link->data) {
            errno = ENOMEM;
            s64_inode_table_unstage(vfs, link);
            return -1;
        }
        memcpy(link->data, target, link->size);
    }

    /* Write data first (fill-or-kill), then stamp mode/links onto the inode. */
    if (s64_fs_write_file_simple(fs, link->ino, target, strlen(target)) != 0) {
        s64_inode_table_unstage(vfs, link);
        return -1;
    }
    s64_disk_inode din;
    if (s64_fs_read_inode(fs, link->ino, &din) != 0) {
        s64_inode_table_unstage(vfs, link);
        return -1;
    }
    s64_inode_stamp(&din, S64_CREATE);
    din.mode = (uint16_t)(S_IFLNK | 0777);
    din.links = 1;
    if (s64_fs_write_inode(fs, link->ino, &din) != 0) {
        s64_inode_table_unstage(vfs, link);
        return -1;
    }

    if (s64_dirlog_append_namespace(vfs, fs, parent, link->ino, S64_DIROP_CREATE, base) != 0) {
        s64_disk_inode clear;
        s64_debug_inode_death_precheck(vfs, fs, "inode_death_create_fail",
                                       link->ino, parent->ino, base);
        memset(&clear, 0, sizeof(clear));
        /* Zero the inode before freeing blocks (see mkdir cleanup rationale). */
        (void)s64_fs_write_inode(fs, link->ino, &clear);
        (void)s64_fs_inode_free_blocks(fs, &din);
        s64_inode_table_unstage(vfs, link);
        return -1;
    }
    if (s64_upsert_child_sorted(parent, link->ino, (uint8_t)S64_INODE_SYMLINK, base, NULL) != 0) {
        s64_disk_inode clear;
        s64_debug_inode_death_precheck(vfs, fs, "inode_death_create_fail",
                                       link->ino, parent->ino, base);
        memset(&clear, 0, sizeof(clear));
        /* Zero the inode before freeing blocks (see mkdir cleanup rationale). */
        (void)s64_fs_write_inode(fs, link->ino, &clear);
        (void)s64_fs_inode_free_blocks(fs, &din);
        s64_inode_table_unstage(vfs, link);
        return -1;
    }
    mark_dir_dirty(vfs, parent);
    if (maybe_flush_dir(vfs, fs, parent) != 0) {
        size_t rb_idx = 0;
        if (s64_find_dirent_index(parent, base, &rb_idx)) {
            (void)s64_remove_child_index(parent, rb_idx);
        }
        s64_disk_inode clear;
        s64_debug_inode_death_precheck(vfs, fs, "inode_death_create_fail",
                                       link->ino, parent->ino, base);
        memset(&clear, 0, sizeof(clear));
        /* Zero the inode before freeing blocks (see mkdir cleanup rationale). */
        (void)s64_fs_write_inode(fs, link->ino, &clear);
        (void)s64_fs_inode_free_blocks(fs, &din);
        s64_inode_table_unstage(vfs, link);
        return -1;
    }
    touch_dir(fs, parent, 0);
    return 0;
}

ssize_t s64_vfs_readlink_disk(s64_vfs *vfs, const char *path, char *buf, size_t size) {
    if (!vfs || !path || !buf) {
        errno = EINVAL;
        return -1;
    }
    s64_inode *ino = s64_vfs_resolve_path(vfs, path);
    if (!ino) {
        if (errno == 0) errno = ENOENT;
        return -1;
    }
    if (ino->type != S64_INODE_SYMLINK) {
        errno = EINVAL;
        return -1;
    }
    if (size == 0) return 0;
    if (!ino->data) {
        /* Targets are never empty; no payload means it failed to load. */
        errno = EIO;
        return -1;
    }
    /* Always NUL-terminated; a target that does not fit is cut to size-1. */
    size_t n = ino->size < size ? ino->size : size - 1u;
    if (n > 0) memcpy(buf, ino->data, n);
    buf[n] = '\0';
    return (ssize_t)n;
}

int s64_vfs_chmod_disk(s64_vfs *vfs, s64_fs *fs, const char *path, uint16_t mode) {
    s64_inode *ino = s64_vfs_resolve_path(vfs, path);
    if (!ino) {
        if (errno == 0) errno = ENOENT;
        return -1;
    }

    s64_disk_inode din;
    if (s64_fs_read_inode(fs, ino->ino, &din) != 0) {
        return -1;
    }
    s64_inode_stamp(&din, S64_CHANGE);
    din.mode = (uint16_t)((din.mode & 0170000u) | (mode & 07777u));
    return s64_fs_write_inode(fs, ino->ino, &din);
}

int s64_vfs_chown_disk(s64_vfs *vfs, s64_fs *fs, const char *path, uint32_t uid, uint32_t gid) {
    s64_inode *ino = s64_vfs_resolve_path(vfs, path);
    if (!ino) {
        if (errno == 0) errno = ENOENT;
        return -1;
    }

    s64_disk_inode din;
    if (s64_fs_read_inode(fs, ino->ino, &din) != 0) {
        return -1;
    }
    /* chown(2) uses all-ones uid/gid values as "leave unchanged". */
    s64_inode_stamp(&din, S64_CHANGE);
    if (uid != UINT32_MAX) din.uid = uid;
    if (gid != UINT32_MAX) din.gid = gid;
    return s64_fs_write_inode(fs, ino->ino, &din);
}

int s64_vfs_utimens_disk(s64_vfs *vfs, s64_fs *fs, const char *path,
                         const struct timespec tv[2]) {
    if (tv && tv[0].tv_nsec == UTIME_OMIT && tv[1].tv_nsec == UTIME_OMIT) return 0;
    s64_inode *ino = s64_vfs_resolve_path(vfs, path);
    if (!ino) {
        if (errno == 0) errno = ENOENT;
        return -1;
    }

    s64_disk_inode din;
    if (s64_fs_read_inode(fs, ino->ino, &din) != 0) {
        return -1;
    }
    s64_inode_stamp(&din, S64_CHANGE);
    for (int i = 0; i < 2; ++i) {
        if (tv && tv[i].tv_nsec == UTIME_OMIT) continue;
        uint64_t sec = din.ctime_sec;
        uint32_t nsec = din.ctime_nsec;
        if (tv && tv[i].tv_nsec != UTIME_NOW) {
            if (tv[i].tv_sec < 0 || tv[i].tv_nsec < 0 || tv[i].tv_nsec >= 1000000000L) {
                errno = EINVAL;
                return -1;
            }
            sec = (uint64_t)tv[i].tv_sec;
            nsec = (uint32_t)tv[i].tv_nsec;
        }
        if (i == 0) {
            din.atime_sec = sec;
            din.atime_nsec = nsec;
        } else {
            din.mtime_sec = sec;
            din.mtime_nsec = nsec;
        }
    }
    return s64_fs_write_inode(fs, ino->ino, &din);
}

int s64_vfs_utime_disk(s64_vfs *vfs, s64_fs *fs, const char *path,
                       uint64_t atime_sec, uint64_t mtime_sec) {
    /* Preserve the unsigned seconds API even when time_t is narrower. */
    s64_inode *ino = s64_vfs_resolve_path(vfs, path);
    if (!ino) {
        if (!errno) errno = ENOENT;
        return -1;
    }
    s64_disk_inode din;
    if (s64_fs_read_inode(fs, ino->ino, &din) != 0) return -1;
    din.atime_sec = atime_sec;
    din.mtime_sec = mtime_sec;
    din.atime_nsec = din.mtime_nsec = 0;
    s64_inode_stamp(&din, S64_CHANGE);
    return s64_fs_write_inode(fs, ino->ino, &din);
}


/* Read a directory payload, growing the buffer only as CRC-verified blocks
 * arrive: memory is bounded by data actually on disk, not by din->size.
 * Returns NULL with errno ENOMEM (allocation) or the read error. */
static uint8_t *s64_vfs_read_dir_payload(const s64_fs *fs, const s64_disk_inode *din,
                                         size_t size) {
    const size_t chunk = 64u * (size_t)S64_BLOCK_DATA_SIZE;
    uint8_t *buf = NULL;
    size_t done = 0;
    while (done < size) {
        size_t n = size - done < chunk ? size - done : chunk;
        uint8_t *grown = (uint8_t *)realloc(buf, done + n);
        if (!grown) {
            free(buf);
            errno = ENOMEM;
            return NULL;
        }
        buf = grown;
        if (s64_fs_inode_read_at(fs, din, (uint64_t)done, buf + done, n) != 0) {
            int err = errno ? errno : EIO;
            free(buf);
            errno = (err == ENOMEM) ? EIO : err;
            return NULL;
        }
        done += n;
    }
    if (!buf) {
        buf = (uint8_t *)malloc(1); /* size 0: empty but valid payload */
        if (!buf) errno = ENOMEM;
    }
    return buf;
}

static int s64_vfs_load_from_fs_impl(s64_vfs *vfs, s64_fs *fs, int strict) {
    if (!vfs || !fs || fs->fd < 0) {
        return -1;
    }
    vfs->metadata_reserve = 0;
    vfs->fs_view = fs;

    /* Reset inode table and meta. */
    if (vfs->meta.root) {
        s64_inode_table_remove(S64_IT(vfs), vfs->meta.root->ino);
        s64_inode_destroy(vfs->meta.root);
        vfs->meta.root = NULL;
    }
    s64_inode_table_destroy(S64_IT(vfs));
    s64_inode_table_init(S64_IT(vfs));
    s64_meta_destroy(&vfs->meta);
    vfs->meta.next_ino = 1;
    free(vfs->free_inos);
    vfs->free_inos  = NULL;
    vfs->free_count = 0;
    vfs->free_cap   = 0;

    uint64_t max_inodes = fs->sb.inode_count;
    if (max_inodes == 0) {
        S64_DBG("[s64] load_from_fs: inode_count==0\n");
        return -1;
    }

    s64_inode **inode_map = (s64_inode **)calloc(max_inodes + 1, sizeof(s64_inode *));
    if (!inode_map) {
        S64_DBG("[s64] load_from_fs: OOM allocating inode_map (%llu inodes)\n",
                (unsigned long long)max_inodes);
        return -1;
    }
    uint8_t *dirbuf = NULL;

    s64_disk_inode din;

    /* First pass: create inode objects and preload only symlink payloads.
     * Regular file payloads are disk-backed and loaded on demand. */
    for (uint64_t ino = 1; ino <= max_inodes; ++ino) {
        if (s64_fs_read_inode(fs, ino, &din) != 0) {
            S64_DBG("[s64] load_from_fs: read_inode failed at ino=%llu\n",
                    (unsigned long long)ino);
            goto fail;
        }
        if (din.mode == 0) continue;

        s64_inode_type t;
        if (S_ISDIR(din.mode)) {
            t = S64_INODE_DIR;
        } else if (S_ISREG(din.mode)) {
            t = S64_INODE_FILE;
        } else if (S_ISLNK(din.mode)) {
            t = S64_INODE_SYMLINK;
        } else {
            continue;
        }

        s64_inode *node = (s64_inode *)calloc(1, sizeof(s64_inode));
        if (!node) {
            S64_DBG("[s64] load_from_fs: OOM allocating inode ino=%llu\n",
                    (unsigned long long)ino);
            goto fail;
        }
        node->ino      = ino;
        node->type     = t;
        node->parent   = NULL;
        node->children = NULL;
        node->data     = NULL;
        node->size     = (size_t)din.size;

        if (t == S64_INODE_FILE) {
            node->data = NULL;
        } else if (t == S64_INODE_SYMLINK &&
                   din.first_block != 0 && din.size > 0 &&
                   /* Clamp before allocating: symlink targets are capped at
                    * creation; a larger claimed size is a crafted inode. */
                   din.size <= (uint64_t)S64_BLOCK_DATA_SIZE - 1u) {
            uint64_t total = din.size;
            char *data = (char *)malloc((size_t)total);
            if (data) {
                if (s64_fs_inode_read_all(fs, &din, data, (size_t)total) != 0) {
                    free(data);
                    S64_DBG("[s64] load: symlink inode %llu payload CRC/read failure, keeping empty\n",
                            (unsigned long long)ino);
                    node->data = NULL;
                    node->size = 0;
                } else {
                    node->data = data;
                    node->size = (size_t)total;
                }
            } else {
                node->data = NULL;
                node->size = 0;
            }
        }
        /* A symlink whose payload was not loaded (no block, oversized claim)
         * must not keep a nonzero size: readlink would copy from NULL. */
        if (t == S64_INODE_SYMLINK && !node->data) {
            node->size = 0;
        }

        if (s64_inode_table_add(S64_IT(vfs), ino, node) != 0) {
            s64_inode_destroy(node);
            goto fail;
        }
        inode_map[ino] = node;
        if (ino >= vfs->meta.next_ino) {
            vfs->meta.next_ino = ino + 1;
        }
    }

    const int enable_recovery_mutation = 1;

    /* Recovery repair: scan regular-file inodes for stale overflow blocks.
     *
     * After a SIGKILL the shadow restore reverts the inode table to the last
     * checkpoint state.  If an overflow-extent block was freed and reallocated
     * as a data block between that checkpoint and the crash, the inode still
     * points to it as an overflow table, but its content now has the wrong
     * magic.  s64_extent_map_decode() returns -1 for that inode, which makes
     * slim64fs-check report BAD_EXTENT_MAP and marks all of that inode's
     * blocks as UNREACHABLE.
     *
     * Fix: reconstruct the inode from inline extents only (strip overflow
     * reference, truncate size to inline coverage) and write the repaired
     * inode to disk.  Then reconcile the bitmap to clear any blocks that are
     * allocated but not reachable from any inode (which includes the stale
     * overflow block, the overflow's data blocks, and any other leaked blocks
     * from the same crash window).  Finally commit a new checkpoint so the
     * clean state persists across future mounts without re-triggering shadow
     * restore.
     *
     * Both repair and reconciliation are no-ops on a clean image where
     * s64_extent_map_decode() succeeds for every inode. */
    int extent_repairs = 0;
    int dirlog_repairs = 0;
    int stale_dir_repairs = 0;
    for (uint64_t rino = 1; rino <= max_inodes; ++rino) {
        s64_inode *rnode = inode_map[rino];
        if (!rnode || rnode->type != S64_INODE_FILE) continue;
        if (s64_fs_read_inode(fs, rino, &din) != 0) continue;

        const uint8_t *em = din.reserved;
        if (s64_le32_get(em + 0) != S64_EXT_INLINE_MAGIC) continue;
        if (s64_le64_get(em + 8) == 0) continue; /* no overflow block */

        s64_extent_rec rec_chk[S64_EXT_TOTAL_MAX];
        uint16_t cnt_chk = 0;
        uint64_t ovf_chk = 0;
        if (s64_extent_map_decode(fs, &din, rec_chk, &cnt_chk, &ovf_chk) == 0) continue;

        /* Decode failed: overflow block has been overwritten since the last
         * checkpoint.  Reconstruct from inline extents only. */
        uint64_t stale_ovf = s64_le64_get(em + 8);
        uint16_t inline_count = s64_le16_get(em + 6);
        if (inline_count > S64_EXT_INLINE_MAX) inline_count = 0;

        s64_extent_rec inline_rec[S64_EXT_INLINE_MAX];
        uint64_t inline_blocks = 0;
        uint64_t alloc_end = fs->sb.alloc_start + fs->sb.alloc_len;
        int extents_ok = 1;
        for (uint16_t ii = 0; ii < inline_count; ++ii) {
            inline_rec[ii].start = s64_le64_get(em + 16u + (size_t)ii * 16u);
            inline_rec[ii].len   = s64_le64_get(em + 16u + (size_t)ii * 16u + 8u);
            if (inline_rec[ii].len == 0 ||
                inline_rec[ii].start < fs->sb.alloc_start ||
                inline_rec[ii].start >= alloc_end ||
                inline_rec[ii].len > alloc_end - inline_rec[ii].start ||
                inline_blocks > UINT64_MAX - inline_rec[ii].len) {
                extents_ok = 0;
                break;
            }
            inline_blocks += inline_rec[ii].len;
        }
        if (!extents_ok) {
            errno = EIO;
            goto fail;
        }

        s64_extent_map_encode(&din, inline_count > 0 ? inline_rec : NULL, inline_count, 0);
        uint64_t max_bytes = inline_blocks * (uint64_t)S64_BLOCK_DATA_SIZE;
        if (din.size > max_bytes) din.size = max_bytes;
        rnode->size = (size_t)din.size;

        if (!enable_recovery_mutation) {
            continue;
        }
        if (s64_fs_write_inode(fs, rino, &din) != 0) {
            S64_DBG("[s64] recovery: write_inode failed ino=%llu\n",
                    (unsigned long long)rino);
            continue;
        }
        S64_DBG(
                "[s64] recovery: ino=%llu stale overflow_block=%llu stripped, "
                "%u inline extents, size=%llu\n",
                (unsigned long long)rino,
                (unsigned long long)stale_ovf,
                inline_count,
                (unsigned long long)din.size);
        extent_repairs++;
    }

    /* Populate free-inode list with holes below next_ino so recycled inode
     * slots are available immediately without scanning on every create. */
    for (uint64_t ino = 1; ino < vfs->meta.next_ino && ino <= max_inodes; ++ino) {
        if (!inode_map[ino]) {
            s64_vfs_push_free_ino(vfs, ino);
        }
    }

    /* Second pass: populate directory children lists. */
    for (uint64_t ino = 1; ino <= max_inodes; ++ino) {
        s64_inode *dir_node = inode_map[ino];
        if (!dir_node || dir_node->type != S64_INODE_DIR) continue;

        int stale_dirent_found = 0;

        if (s64_fs_read_inode(fs, ino, &din) != 0) continue;
        if (din.first_block != 0) {
            /* Clamp before allocating: a directory cannot be larger than the
             * whole allocatable region; a bigger claimed size is a crafted
             * inode angling for a memory-exhaustion allocation. */
            if (din.size > fs->sb.alloc_len * (uint64_t)S64_BLOCK_DATA_SIZE) {
                S64_DBG("[s64] load_from_fs: dir_ino=%llu claimed size %llu exceeds "
                        "allocatable region\n",
                        (unsigned long long)ino, (unsigned long long)din.size);
                if (strict) { errno = EIO; goto fail; }
                continue;
            }
            size_t dir_size = (size_t)din.size;
            dirbuf = s64_vfs_read_dir_payload(fs, &din, dir_size);
            if (!dirbuf && errno != ENOMEM) {
                int err = errno ? errno : EIO;
                if (strict) { errno = err; goto fail; }
                continue;
            }
            if (!dirbuf) {
                /* Fail closed for the trusted mount path: silently treating an
                 * unreadable directory as empty risks exposing a non-empty
                 * tree as vacant, after which namespace mutations could
                 * destroy live data. fsck and other diagnostic callers use
                 * the tolerant (non-strict) form to keep inspecting/repairing
                 * a corrupted image instead of refusing to open it at all. */
                if (strict) { errno = ENOMEM; goto fail; }
                continue;
            }

            size_t off = 0;
            size_t limit = dir_size;
            while (off + S64_DIRENT_HDR_SIZE <= limit) {
                uint64_t child_ino = 0;
                uint16_t reclen = 0;
                uint8_t namelen = 0;
                uint8_t type = 0;
                char name_buf[S64_NAME_MAX + 1u];
                const uint8_t *name = NULL;
                if (s64_dirent_header_decode(dirbuf + off, limit - off, &child_ino, &reclen, &namelen, &type) != 0) {
                    S64_DBG("[s64] load_from_fs: dirent_decode fail dir_ino=%llu off=%zu\n",
                            (unsigned long long)ino, off);
                    errno = EIO;
                    goto fail;
                }
                if (s64_dirent_validate_record(dirbuf, limit, off, reclen, (uint16_t)namelen, type) != 0) {
                    S64_DBG("[s64] load_from_fs: dirent_validate fail dir_ino=%llu off=%zu\n",
                            (unsigned long long)ino, off);
                    goto fail;
                }
                name = dirbuf + off + S64_DIRENT_HDR_SIZE;
                memcpy(name_buf, name, namelen);
                name_buf[namelen] = '\0';

                if (namelen == 1 && name_buf[0] == '.') {
                    /* "." */
                } else if (namelen == 2 && name_buf[0] == '.' && name_buf[1] == '.') {
                    /* ".." */
                } else {
                    if (child_ino == 0 || child_ino > max_inodes) {
                        S64_DBG("[s64] load_from_fs: invalid child_ino=%llu max=%llu dir=%llu name=%s\n",
                                (unsigned long long)child_ino, (unsigned long long)max_inodes,
                                (unsigned long long)ino, name_buf);
                        errno = EIO;
                        goto fail;
                    }
                    s64_inode *child = inode_map[child_ino];
                    if (child_ino == fs->sb.root_ino) {
                        /* The root has no parent; an entry naming it is corrupt
                         * or crafted and would make the tree a cycle. Drop it. */
                        S64_DBG("[s64] load_from_fs: dropping dirent to root dir=%llu name=%s\n",
                                (unsigned long long)ino, name_buf);
                        child = NULL;
                    }
                    if (!child) {
                        /* Stale dirent: inode not present in shadow (created after
                         * last checkpoint or zeroed by previous recovery).  The
                         * in-memory tree omits this entry; mark dir dirty so its
                         * on-disk data blocks are rewritten without the stale entry. */
                        S64_DBG("[s64] load_from_fs: skipping stale dirent dir=%llu name=%s ino=%llu\n",
                                (unsigned long long)ino, name_buf, (unsigned long long)child_ino);
                        stale_dirent_found = 1;
                        off += reclen;
                        continue;
                    }
                    if (s64_upsert_child_sorted(dir_node, child_ino, type, name_buf, NULL) != 0) {
                        S64_DBG("[s64] load_from_fs: upsert_child fail dir=%llu child=%llu name=%s\n",
                                (unsigned long long)ino, (unsigned long long)child_ino, name_buf);
                        goto fail;
                    }
                    if (!child->parent) {
                        child->parent = dir_node;
                    }
                }

                off += reclen;
            }
            if (off != limit) {
                S64_DBG("[s64] load_from_fs: dirent size mismatch dir=%llu off=%zu limit=%zu\n",
                        (unsigned long long)ino, off, limit);
                errno = EIO;
                goto fail;
            }
            free(dirbuf);
            dirbuf = NULL;
        }

        s64_dirlog_replay_ctx replay;
        memset(&replay, 0, sizeof(replay));
        replay.dir_node = dir_node;
        replay.inode_map = inode_map;
        replay.inode_count = max_inodes;
        uint64_t max_seq = 0;
        int replay_rc = s64_dirlog_replay_dir(fs, &din, ino, s64_dirlog_replay_cb_apply, &replay, &max_seq);
        int chain_valid = s64_dirlog_chain_ok(fs, &din);
        if (replay_rc != 0 && chain_valid) {
            /* Replay callback error (not a stale chain) — hard failure. */
            S64_DBG("[s64] load_from_fs: dirlog_replay fail dir_ino=%llu\n",
                    (unsigned long long)ino);
            free(replay.pending);
            goto fail;
        }
        if (replay_rc != 0 || !chain_valid) {
            /* Stale dirlog chain: block reused since last checkpoint.
             * Clear the head so the unmount checkpoint saves clean state. */
            if (enable_recovery_mutation) {
                s64_disk_inode fix_din;
                if (s64_fs_read_inode(fs, ino, &fix_din) == 0) {
                    s64_dirlog_head_set(&fix_din, 0);
                    if (s64_fs_write_inode(fs, ino, &fix_din) == 0) {
                        dirlog_repairs++;
                        S64_DBG("[s64] recovery: dir ino=%llu stale dirlog chain cleared\n",
                                (unsigned long long)ino);
                    }
                }
            }
        }
        free(replay.pending);
        /* Rewrite on-disk directory data if stale dirents were skipped above.
         * This ensures the checker sees no DIRENT_TO_FREE_INODE after unmount. */
        if (stale_dirent_found && enable_recovery_mutation) {
            if (s64_vfs_flush_dir_to_disk(fs, dir_node) == 0) {
                stale_dir_repairs++;
                S64_DBG("[s64] recovery: dir ino=%llu stale dirents flushed\n",
                        (unsigned long long)ino);
            }
        }
        s64_inode_entry *entry = s64_get_entry(vfs, ino);
        if (entry) {
            entry->rt.dirlog_next_seq = max_seq + 1u;
            if (entry->rt.dirlog_next_seq == 0) entry->rt.dirlog_next_seq = 1u;
        }
    }

    /* Orphan detection — deferred reclamation policy.
     *
     * After shadow restore + dirlog replay some inodes may have no parent.
     * Eagerly freeing them risks DIRENT_TO_FREE_INODE if a reachable dirent
     * was missed (e.g. stale dirlog masked the CREATE that kept the inode
     * referenced).  Policy: preserve orphans on disk, defer reclamation to an
     * explicit fsck/maintenance pass.  The checker reports these as
     * ORPHAN_INODE (UNREACHABLE, exit 1) — a non-corruption finding. */
    uint64_t orphan_count = 0;
    for (uint64_t ino = 1; ino <= max_inodes; ++ino) {
        s64_inode *node = inode_map[ino];
        if (!node) continue;
        if (node->parent != NULL || ino == fs->sb.root_ino || ino == 1u) continue;
        orphan_count++;
        S64_DBG(
                "[s64] recovery: orphan ino=%llu deferred (reclaim on explicit fsck)\n",
                (unsigned long long)ino);
    }
    if (orphan_count > 0) {
        S64_DBG(
                "[s64] mount: %llu orphaned inode(s) deferred "
                "(unflushed namespace mutations before last durability boundary; "
                "disk state preserved, reclaim on explicit fsck).\n",
                (unsigned long long)orphan_count);
    }

    /* Commit all recovery repairs: reconcile the bitmap against the inode
     * table (clears leaked blocks), then snapshot the clean state as a new
     * checkpoint generation so future mounts do not re-trigger shadow
     * restore and find stale artefacts. */
    if (enable_recovery_mutation &&
        (extent_repairs > 0 || dirlog_repairs > 0 || stale_dir_repairs > 0)) {
        if (s64_fs_reconcile_bitmap(fs) != 0)
            S64_DBG("[s64] recovery: bitmap reconciliation failed (non-fatal)\n");
        if (s64_fs_checkpoint(fs) != 0)
            S64_DBG("[s64] recovery: post-repair checkpoint failed (non-fatal)\n");
        else
            S64_DBG(
                    "[s64] recovery: gen advance (%d extent repair(s), "
                    "%d dirlog repair(s), %d stale-dir flush(es), "
                    "%llu orphan(s) deferred)\n",
                    extent_repairs, dirlog_repairs, stale_dir_repairs,
                    (unsigned long long)orphan_count);
    }

    /* Set root. */
    if (fs->sb.root_ino == 0 || fs->sb.root_ino > max_inodes) {
        vfs->meta.root = inode_map[1];
    } else {
        vfs->meta.root = inode_map[fs->sb.root_ino];
    }

    free(inode_map);
    inode_map = NULL;
    if (!vfs->meta.root) {
        S64_DBG("[s64] load_from_fs: root inode not found (root_ino=%llu)\n",
                (unsigned long long)fs->sb.root_ino);
        goto fail;
    }
    return 0;

fail:
    free(dirbuf);
    if (inode_map) free(inode_map);
    vfs->meta.root = NULL;
    vfs->meta.next_ino = 1;
    vfs->fs_view = NULL;
    s64_inode_table_destroy(S64_IT(vfs));
    s64_inode_table_init(S64_IT(vfs));
    return -1;
}

int s64_vfs_load_from_fs(s64_vfs *vfs, s64_fs *fs) {
    return s64_vfs_load_from_fs_impl(vfs, fs, 0);
}

int s64_vfs_load_from_fs_strict(s64_vfs *vfs, s64_fs *fs) {
    return s64_vfs_load_from_fs_impl(vfs, fs, 1);
}

int s64_vfs_list_dir(s64_vfs *vfs, const char *path, s64_dir_iter_cb cb, void *userdata) {
    if (!vfs || !path || path[0] != '/') return -1;
    s64_inode *dir = s64_vfs_resolve_path(vfs, path);
    if (!dir || dir->type != S64_INODE_DIR) return -1;
    return s64_meta_iter_dir(dir, cb, userdata);
}
