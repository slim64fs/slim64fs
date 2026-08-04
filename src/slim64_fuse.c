// SPDX-License-Identifier: MIT
#define FUSE_USE_VERSION 35
#include <fuse.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/syscall.h>

#include "s64_fs.h"
#include "s64_vfs.h"
#include "s64_debug.h"

/*
 * Slim64FS FUSE frontend (Phase 7-ish):
 * - Metadata-safe, rollback-friendly (Option A)
 * - rename() is supported (including RENAME_NOREPLACE via flags)
 * - Writes currently treated as "replace file contents" via vfs helper
 * - Truncate supports arbitrary non-negative size
 *
 * Option A integration:
 * - sync()/fsync() => metadata checkpoint boundary (durability line moves here)
 * - unmount does NOT implicitly checkpoint (keeps semantics explicit)
 */

typedef struct s64_ctx {
    s64_fs  fs;
    s64_vfs vfs;
    const char *img_path;
    pthread_mutex_t lock;
} s64_ctx;

#ifndef S64_CHECKPOINT_LOG
#define S64_CHECKPOINT_LOG 0
#endif

static inline s64_ctx *CTX(void) {
    return (s64_ctx *)fuse_get_context()->private_data;
}

static void s64_log(const char *msg) {
    S64_DBG("%s\n", msg);
}

/* Cached like s64_debug_enabled(): keeps getenv off the per-op path and the
 * flag stable for the mount's lifetime. */
static int s64_debug_ops_enabled(void) {
    static int cached = -1;
    if (cached < 0) cached = (getenv("S64_DEBUG_OPS") != NULL) ? 1 : 0;
    return cached;
}

static void s64_get_caller_info(pid_t caller_pid, char *comm, size_t comm_sz) {
    if (!comm || comm_sz == 0) return;
    comm[0] = '\0';
    char p[128];
    snprintf(p, sizeof(p), "/proc/%ld/comm", (long)caller_pid);
    FILE *f = fopen(p, "r");
    if (!f) {
        snprintf(comm, comm_sz, "unknown");
        return;
    }
    if (!fgets(comm, (int)comm_sz, f)) {
        fclose(f);
        snprintf(comm, comm_sz, "unknown");
        return;
    }
    fclose(f);
    size_t n = strlen(comm);
    if (n > 0 && comm[n - 1] == '\n') comm[n - 1] = '\0';
}

static int s64_errno_result(void);

/* ---------------- Option A: checkpoint hook ----------------
 * IMPORTANT: rename this function call if your fs layer uses a different name.
 *
 * Expected contract:
 * - Commits metadata checkpoint (directory entries, inode sizes, etc.)
 * - Data blocks may still be best-effort (Option A)
 */
static int s64_checkpoint_now(s64_ctx *ctx, const char *why) {
    if (!ctx) return -EINVAL;

#if S64_CHECKPOINT_LOG
    S64_DBG("[s64] checkpoint: begin (%s)\n", why ? why : "unknown");
#else
    (void)why;
#endif

    /* >>> CHANGE THIS NAME IF YOUR API DIFFERS <<< */
    int rc = s64_fs_checkpoint(&ctx->fs);

    if (rc == 0) {
        /* Dirlog blocks are crash-recovery scaffolding. Once the checkpoint
         * commits, the on-disk state is authoritative and the dirlog is safe
         * to discard. Free them now so statfs reflects accurate free counts. */
        s64_vfs_truncate_all_dirlogs(&ctx->vfs, &ctx->fs);
#if S64_CHECKPOINT_LOG
        S64_DBG("[s64] checkpoint: ok (%s)\n", why ? why : "unknown");
#endif
        return 0;
    }

#if S64_CHECKPOINT_LOG
    S64_DBG("[s64] checkpoint: FAIL rc=%d (%s)\n", rc, why ? why : "unknown");
#endif
    return -EIO;
}

static int s64_errno_result(void) {
    return errno ? -errno : -EIO;
}

/* ---- FUSE callbacks ---- */

static int s64_getattr(const char *path, struct stat *st, struct fuse_file_info *fi) {
    s64_ctx *ctx = CTX();
    pthread_mutex_lock(&ctx->lock);

    /* When fstat(2) is called on an open fd, libfuse passes path=NULL and fi->fh set.
     * Use the stored inode number to serve the stat directly (handles orphan/nlink=0). */
    if (fi && fi->fh) {
        int rc = s64_vfs_getattr_by_ino(&ctx->vfs, (uint64_t)fi->fh, st);
        pthread_mutex_unlock(&ctx->lock);
        return rc ? s64_errno_result() : 0;
    }

    if (!path) {
        pthread_mutex_unlock(&ctx->lock);
        return -ENOENT;
    }

    int rc = s64_vfs_getattr(&ctx->vfs, path, st);
    pthread_mutex_unlock(&ctx->lock);
    if (rc != 0) {
        return s64_errno_result();
    }
    return rc;
}

typedef struct { void *buf; fuse_fill_dir_t filler; } s64_readdir_at_adapter;

static int s64_readdir_at_cb(const char *name, const struct stat *st,
                              off_t next_off, void *user) {
    s64_readdir_at_adapter *a = (s64_readdir_at_adapter *)user;
    return a->filler(a->buf, name, st, next_off, 0);
}

static int s64_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                       off_t offset, struct fuse_file_info *fi,
                       enum fuse_readdir_flags flags) {
    (void)flags;
    s64_readdir_at_adapter adapter = { .buf = buf, .filler = filler };
    uint64_t fh_ino = (fi && fi->fh) ? (uint64_t)fi->fh : 0;
    s64_ctx *ctx = CTX();
    pthread_mutex_lock(&ctx->lock);
    int rc = s64_vfs_readdir_offset(&ctx->vfs, path, fh_ino, offset,
                                     s64_readdir_at_cb, &adapter);
    pthread_mutex_unlock(&ctx->lock);
    return rc ? s64_errno_result() : 0;
}

static int s64_open(const char *path, struct fuse_file_info *fi) {
    s64_ctx *ctx = CTX();
    pthread_mutex_lock(&ctx->lock);
    int rc = s64_vfs_open(&ctx->vfs, path, fi ? fi->flags : 0);
    if (rc == 0 && fi && (fi->flags & O_TRUNC)) {
        rc = s64_vfs_truncate_disk(&ctx->vfs, &ctx->fs, path, 0);
    }
    if (rc == 0 && fi) {
        fi->fh = s64_vfs_ino_for_path(&ctx->vfs, path);
        /* Pin only after every open-time operation succeeds. */
        s64_vfs_handle_ref(&ctx->vfs, (uint64_t)fi->fh);
    }
    pthread_mutex_unlock(&ctx->lock);
    if (rc != 0) {
        return s64_errno_result();
    }
    return rc;
}

static int s64_read(const char *path, char *buf, size_t size, off_t offset,
                    struct fuse_file_info *fi) {
    (void)fi;

    s64_ctx *ctx = CTX();
    pthread_mutex_lock(&ctx->lock);
    ssize_t n = s64_vfs_read_file_at(&ctx->vfs, path, buf, size, offset);
    pthread_mutex_unlock(&ctx->lock);
    if (n < 0) {
        return s64_errno_result();
    }
    return (int)n;
}

static int s64_write(const char *path, const char *buf, size_t size,
                     off_t offset, struct fuse_file_info *fi) {
    (void)fi;

    s64_ctx *ctx = CTX();
    pthread_mutex_lock(&ctx->lock);
    /* mtime/ctime are stamped by the fs-layer write paths (extend, in-place,
     * rewrite), which already write the inode — no separate touch needed. */
    int rc = s64_vfs_write_file_at_disk(&ctx->vfs, &ctx->fs, path, buf, size, offset);
    pthread_mutex_unlock(&ctx->lock);
    if (rc != 0) {
        return s64_errno_result();
    }
    return (int)size;
}

static int s64_create(const char *path, mode_t mode, struct fuse_file_info *fi) {
    s64_ctx *ctx = CTX();
    pthread_mutex_lock(&ctx->lock);
    if (fi && (fi->flags & O_EXCL)) {
        int exists = s64_vfs_exists(&ctx->vfs, path);
        if (exists < 0) {
            pthread_mutex_unlock(&ctx->lock);
            return s64_errno_result();
        }
        if (exists > 0) {
            pthread_mutex_unlock(&ctx->lock);
            return -EEXIST;
        }
    }
    int rc = s64_vfs_write_file_disk(&ctx->vfs, &ctx->fs, path, "", 0);
    if (rc == 0 && mode != 0) {
        rc = s64_vfs_chmod_disk(&ctx->vfs, &ctx->fs, path, (uint16_t)mode);
    }
    if (rc == 0) {
        /* Stamp caller ownership — required for default_permissions to give
         * the creating user access to its own files. */
        struct fuse_context *fc = fuse_get_context();
        rc = s64_vfs_chown_disk(&ctx->vfs, &ctx->fs, path,
                                (uint32_t)(fc ? fc->uid : 0),
                                (uint32_t)(fc ? fc->gid : 0));
    }
    if (rc == 0 && fi) {
        fi->fh = s64_vfs_ino_for_path(&ctx->vfs, path);
        s64_vfs_handle_ref(&ctx->vfs, (uint64_t)fi->fh);
    }
    pthread_mutex_unlock(&ctx->lock);
    if (rc != 0) {
        return s64_errno_result();
    }
    return 0;
}

static int s64_truncate(const char *path, off_t size, struct fuse_file_info *fi) {
    (void)fi;

    if (size < 0) {
        return -EINVAL;
    }

    s64_ctx *ctx = CTX();
    pthread_mutex_lock(&ctx->lock);
    int rc = s64_vfs_truncate_disk(&ctx->vfs, &ctx->fs, path, (uint64_t)size);
    pthread_mutex_unlock(&ctx->lock);
    if (rc != 0) {
        return s64_errno_result();
    }
    return 0;
}

static int s64_mkdir(const char *path, mode_t mode) {
    s64_ctx *ctx = CTX();
    pthread_mutex_lock(&ctx->lock);
    int rc = s64_vfs_mkdir_disk(&ctx->vfs, &ctx->fs, path);
    if (rc == 0 && mode != 0) {
        rc = s64_vfs_chmod_disk(&ctx->vfs, &ctx->fs, path, (uint16_t)mode);
    }
    if (rc == 0) {
        struct fuse_context *fc = fuse_get_context();
        rc = s64_vfs_chown_disk(&ctx->vfs, &ctx->fs, path,
                                (uint32_t)(fc ? fc->uid : 0),
                                (uint32_t)(fc ? fc->gid : 0));
    }
    /* mtime/ctime for both the new directory and its parent are stamped by
     * s64_vfs_mkdir_disk's own inode writes above — no separate touch needed. */
    pthread_mutex_unlock(&ctx->lock);
    if (rc != 0) {
        return s64_errno_result();
    }
    return 0;
}

static int s64_unlink(const char *path) {
    s64_ctx *ctx = CTX();
    struct fuse_context *fc = fuse_get_context();
    pthread_mutex_lock(&ctx->lock);
    int rc = s64_vfs_unlink_disk(&ctx->vfs, &ctx->fs, path);
    pthread_mutex_unlock(&ctx->lock);
    if (s64_debug_ops_enabled()) {
        char comm[32];
        s64_get_caller_info(fc ? fc->pid : 0, comm, sizeof(comm));
        fprintf(stderr, "[s64] caller op=unlink comm=%s pid=%ld uid=%ld gid=%ld path=%s rc=%d err=%d\n",
                comm, (long)(fc ? fc->pid : 0), (long)(fc ? fc->uid : 0), (long)(fc ? fc->gid : 0),
                path ? path : "(null)", rc, errno);
    }
    if (rc != 0) {
        return s64_errno_result();
    }
    return 0;
}

static int s64_rmdir(const char *path) {
    s64_ctx *ctx = CTX();
    struct fuse_context *fc = fuse_get_context();
    pthread_mutex_lock(&ctx->lock);
    int rc = s64_vfs_rmdir_disk(&ctx->vfs, &ctx->fs, path);
    pthread_mutex_unlock(&ctx->lock);
    if (s64_debug_ops_enabled()) {
        char comm[32];
        s64_get_caller_info(fc ? fc->pid : 0, comm, sizeof(comm));
        fprintf(stderr, "[s64] caller op=rmdir comm=%s pid=%ld uid=%ld gid=%ld path=%s rc=%d err=%d\n",
                comm, (long)(fc ? fc->pid : 0), (long)(fc ? fc->uid : 0), (long)(fc ? fc->gid : 0),
                path ? path : "(null)", rc, errno);
    }
    if (rc != 0) {
        return s64_errno_result();
    }
    return 0;
}

static int s64_rename(const char *from, const char *to, unsigned int flags) {
    if (flags & ~(1u)) return -EINVAL;
    s64_ctx *ctx = CTX();
    struct fuse_context *fc = fuse_get_context();
    pthread_mutex_lock(&ctx->lock);
    int rc = s64_vfs_rename_disk(&ctx->vfs, &ctx->fs, from, to, flags);
    pthread_mutex_unlock(&ctx->lock);
    if (s64_debug_ops_enabled()) {
        char comm[32];
        s64_get_caller_info(fc ? fc->pid : 0, comm, sizeof(comm));
        fprintf(stderr, "[s64] caller op=rename comm=%s pid=%ld uid=%ld gid=%ld from=%s to=%s rc=%d err=%d\n",
                comm, (long)(fc ? fc->pid : 0), (long)(fc ? fc->uid : 0), (long)(fc ? fc->gid : 0),
                from ? from : "(null)", to ? to : "(null)", rc, errno);
    }
    if (rc != 0) {
        return s64_errno_result();
    }
    return 0;
}

static int s64_link(const char *from, const char *to) {
    (void)from;
    (void)to;
    return -EOPNOTSUPP;
}

static int s64_symlink(const char *target, const char *linkpath) {
    s64_ctx *ctx = CTX();
    pthread_mutex_lock(&ctx->lock);
    int rc = s64_vfs_symlink_disk(&ctx->vfs, &ctx->fs, target, linkpath);
    if (rc == 0) {
        struct fuse_context *fc = fuse_get_context();
        rc = s64_vfs_chown_disk(&ctx->vfs, &ctx->fs, linkpath,
                                (uint32_t)(fc ? fc->uid : 0),
                                (uint32_t)(fc ? fc->gid : 0));
    }
    pthread_mutex_unlock(&ctx->lock);
    if (rc != 0) return s64_errno_result();
    return 0;
}

static int s64_readlink(const char *path, char *buf, size_t size) {
    s64_ctx *ctx = CTX();
    pthread_mutex_lock(&ctx->lock);
    ssize_t n = s64_vfs_readlink_disk(&ctx->vfs, path, buf, size);
    if (n < 0) {
        pthread_mutex_unlock(&ctx->lock);
        return s64_errno_result();
    }
    if ((size_t)n < size) buf[n] = '\0';
    pthread_mutex_unlock(&ctx->lock);
    return 0;
}

static int s64_chmod(const char *path, mode_t mode, struct fuse_file_info *fi) {
    (void)fi;
    s64_ctx *ctx = CTX();
    pthread_mutex_lock(&ctx->lock);
    if (s64_vfs_chmod_disk(&ctx->vfs, &ctx->fs, path, (uint16_t)mode) != 0) {
        pthread_mutex_unlock(&ctx->lock);
        return s64_errno_result();
    }
    pthread_mutex_unlock(&ctx->lock);
    return 0;
}

static int s64_chown(const char *path, uid_t uid, gid_t gid, struct fuse_file_info *fi) {
    (void)fi;
    s64_ctx *ctx = CTX();
    pthread_mutex_lock(&ctx->lock);
    if (s64_vfs_chown_disk(&ctx->vfs, &ctx->fs, path, (uint32_t)uid, (uint32_t)gid) != 0) {
        pthread_mutex_unlock(&ctx->lock);
        return s64_errno_result();
    }
    pthread_mutex_unlock(&ctx->lock);
    return 0;
}

static int s64_utimens(const char *path, const struct timespec tv[2],
                       struct fuse_file_info *fi) {
    (void)fi;
    s64_ctx *ctx = CTX();
    pthread_mutex_lock(&ctx->lock);
    struct stat st;
    struct timespec now;
    if (s64_vfs_getattr(&ctx->vfs, path, &st) != 0 ||
        clock_gettime(CLOCK_REALTIME, &now) != 0) {
        pthread_mutex_unlock(&ctx->lock);
        return s64_errno_result();
    }
    uint64_t sec[2] = { (uint64_t)st.st_atime, (uint64_t)st.st_mtime };
    for (size_t i = 0; tv && i < 2; ++i) {
        if (tv[i].tv_nsec == UTIME_OMIT) continue;
        if (tv[i].tv_nsec == UTIME_NOW) {
            sec[i] = (uint64_t)now.tv_sec;
            continue;
        }
        if (tv[i].tv_sec < 0 || tv[i].tv_nsec < 0 || tv[i].tv_nsec >= 1000000000L) {
            pthread_mutex_unlock(&ctx->lock);
            return -EINVAL;
        }
        sec[i] = (uint64_t)tv[i].tv_sec;
    }
    if (!tv) sec[0] = sec[1] = (uint64_t)now.tv_sec;
    if (s64_vfs_utime_disk(&ctx->vfs, &ctx->fs, path, sec[0], sec[1]) != 0) {
        pthread_mutex_unlock(&ctx->lock);
        return s64_errno_result();
    }
    pthread_mutex_unlock(&ctx->lock);
    return 0;
}

static int s64_release(const char *path, struct fuse_file_info *fi) {
    (void)path;
    if (!fi || !fi->fh) return 0;
    s64_ctx *ctx = CTX();
    pthread_mutex_lock(&ctx->lock);
    s64_vfs_handle_unref(&ctx->vfs, (uint64_t)fi->fh);
    s64_vfs_release_orphan(&ctx->vfs, &ctx->fs, (uint64_t)fi->fh);
    pthread_mutex_unlock(&ctx->lock);
    return 0;
}

static int s64_opendir(const char *path, struct fuse_file_info *fi) {
    s64_ctx *ctx = CTX();
    pthread_mutex_lock(&ctx->lock);
    s64_inode *node = s64_vfs_resolve_path(&ctx->vfs, path);
    if (!node) {
        pthread_mutex_unlock(&ctx->lock);
        return -ENOENT;
    }
    if (node->type != S64_INODE_DIR) {
        pthread_mutex_unlock(&ctx->lock);
        return -ENOTDIR;
    }
    if (fi) {
        fi->fh = node->ino;
        /* Pin the ino against recycling while this handle is open. */
        s64_vfs_handle_ref(&ctx->vfs, node->ino);
    }
    pthread_mutex_unlock(&ctx->lock);
    return 0;
}

static int s64_releasedir(const char *path, struct fuse_file_info *fi) {
    (void)path;
    if (!fi || !fi->fh) return 0;
    /* Directory handles never own orphan lifecycle — only the recycle pin. */
    s64_ctx *ctx = CTX();
    pthread_mutex_lock(&ctx->lock);
    s64_vfs_handle_unref(&ctx->vfs, (uint64_t)fi->fh);
    pthread_mutex_unlock(&ctx->lock);
    return 0;
}

static int s64_statfs(const char *path, struct statvfs *st) {
    (void)path;
    s64_ctx *ctx = CTX();
    pthread_mutex_lock(&ctx->lock);
    memset(st, 0, sizeof(*st));
    st->f_bsize = ctx->fs.sb.block_size;
    st->f_frsize = ctx->fs.sb.block_size;
    st->f_blocks = ctx->fs.sb.total_blocks;
    uint64_t free_blocks = 0, used_inodes = 0;
    if (s64_fs_count_free_blocks(&ctx->fs, &free_blocks) == 0) {
        st->f_bfree = free_blocks;
        st->f_bavail = free_blocks;
    }
    st->f_files = ctx->fs.sb.inode_count;
    if (s64_fs_count_used_inodes(&ctx->fs, &used_inodes) == 0) {
        st->f_ffree = (ctx->fs.sb.inode_count > used_inodes)
            ? (ctx->fs.sb.inode_count - used_inodes) : 0;
    }
    st->f_fsid = (unsigned long)(ctx->fs.sb.magic ^ (ctx->fs.sb.magic >> 32));
    st->f_namemax = S64_NAME_MAX;
    pthread_mutex_unlock(&ctx->lock);
    return 0;
}

/* -------- Option A: sync boundary plumbing --------
 * These hooks are where Linux userspace calls land:
 * - `sync` -> syncfs()
 * - `fsync(fd)` / editors -> fsync()
 * - close() sometimes -> flush()
 *
 * In Option A we checkpoint METADATA here.
 */

static int s64_fsync(const char *path, int isdatasync, struct fuse_file_info *fi) {
    (void)path;
    (void)isdatasync;
    (void)fi;
    s64_ctx *ctx = CTX();
    pthread_mutex_lock(&ctx->lock);
    /*
     * Durability contract (v4 — split model):
     *
     * Data blocks:       disk = truth   written through immediately, CRC per block
     * Inode size/mode:   disk = truth   written through on every file write
     * Directory entries: RAM = truth    deferred to durability boundary
     *
     * Directory entries are RAM-authoritative after namespace mutation.
     * Dirty directories are flushed at durability boundaries.
     *
     * A checkpoint must never be written while dirty directories remain
     * unflushed, and never after partial flush failure.
     */
    /* v4: global flush. TODO(v5): target only the file's parent directory. */
    int rc = s64_vfs_flush_all_dirty_dirs(&ctx->vfs, &ctx->fs);
    if (rc == 0) {
        if (s64_vfs_has_dirty_dirs(&ctx->vfs)) {
            rc = -EIO;
        } else {
            rc = s64_checkpoint_now(ctx, "fsync");
        }
    } else {
        rc = s64_errno_result();
    }
    pthread_mutex_unlock(&ctx->lock);
    return rc;
}

/* Optional: some apps rely on flush/close patterns.
 * Keeping it enabled improves usability, but if you want a stricter model,
 * you can remove this and rely only on sync/fsync.
 */
static int s64_flush(const char *path, struct fuse_file_info *fi) {
    (void)path;
    (void)fi;
    /* In Option A, close/flush is not a durability boundary. */
    return 0;
}

/* Lifecycle hooks: keep logs here, not in hot-path callbacks. */
static void *s64_init(struct fuse_conn_info *conn, struct fuse_config *cfg) {
    /* Keep kernel caches conservative during early development. */
    cfg->kernel_cache = 0;
    /* entry_timeout=0: force fresh FUSE_LOOKUP on each access so the kernel
     * maintains lookup_count ≥ 2 for files/dirs that are opened after creation.
     * This is required for libfuse's "open while deleted" hiding mechanism to
     * trigger on rename-over (it only hides when nlookup > 1). */
    cfg->entry_timeout = 0.0;
    cfg->attr_timeout  = 0.0;
    cfg->negative_timeout = 0.0;
    if (conn) {
        /* Raise max_write to 1MB to reduce FUSE round-trips for large sequential
         * writes. The write handler is already size-agnostic; this is safe. */
        conn->max_write = 1u << 20;
        /* Let the kernel clear setuid/setgid on write, truncate, and chown. */
        conn->want &= ~(unsigned)FUSE_CAP_HANDLE_KILLPRIV;
#ifdef FUSE_CAP_RENAME_EXCHANGE
        conn->want &= ~FUSE_CAP_RENAME_EXCHANGE;
#endif
    }

    s64_ctx *ctx = CTX();
    S64_DBG("[s64] mount ok: image=%s\n", ctx->img_path);
    S64_DBG("[s64] crc32c: %s\n", s64_crc32c_impl_name());
    S64_DBG("[s64] note: rename() supports non-overwrite moves in Phase 7\n");
    S64_DBG("[s64] durability: metadata persists after sync/fsync (Option A)\n");
    return ctx;
}

static void s64_destroy(void *private_data) {
    s64_ctx *ctx = (s64_ctx *)private_data;
    if (!ctx) return;

    s64_log("[s64] unmount: begin cleanup");

    /*
     * Durability contract (v4 — split model):
     * Flush all dirty directories before checkpoint at clean umount.
     * On flush failure, skip checkpoint (partial truth is worse than none).
     */
    int flush_rc = s64_vfs_flush_all_dirty_dirs(&ctx->vfs, &ctx->fs);
    if (flush_rc != 0) {
        S64_DBG(
                "[s64] umount: dirty dir flush failed rc=%d; skipping checkpoint. "
                "Namespace may be incomplete.\n",
                flush_rc);
    } else if (s64_vfs_has_dirty_dirs(&ctx->vfs)) {
        S64_DBG("[s64] umount: dirty dirs remain after flush; skipping checkpoint.\n");
    } else {
        (void)s64_checkpoint_now(ctx, "umount");
    }
    s64_vfs_destroy(&ctx->vfs);
    s64_fs_close(&ctx->fs);
    pthread_mutex_destroy(&ctx->lock);

    s64_log("[s64] unmount: cleanup complete");
    free(ctx);
}

static struct fuse_operations s64_ops = {
    .getattr  = s64_getattr,
    .readdir  = s64_readdir,
    .open     = s64_open,
    .read     = s64_read,
    .write    = s64_write,
    .create   = s64_create,
    .truncate = s64_truncate,
    .mkdir    = s64_mkdir,
    .unlink   = s64_unlink,
    .rmdir    = s64_rmdir,
    .rename   = s64_rename,
    .link     = s64_link,
    .symlink  = s64_symlink,
    .readlink = s64_readlink,
    .chmod    = s64_chmod,
    .chown    = s64_chown,
    .utimens  = s64_utimens,
    .statfs   = s64_statfs,

    .release    = s64_release,
    .opendir    = s64_opendir,
    .releasedir = s64_releasedir,

    /* Option A durability hooks */
    .fsync    = s64_fsync,
    .flush    = s64_flush,

    .init     = s64_init,
    .destroy  = s64_destroy,
};

/*
 * Entry point:
 *   slim64_fuse <image_file> <mountpoint> [FUSE options...]
 *
 * We remove <image_file> from argv before calling fuse_main.
 */
int main(int argc, char *argv[]) {
    if (argc < 3) {
        S64_DBG("Usage: %s <image_file> <mountpoint> [FUSE options...]\n", argv[0]);
        return 1;
    }

    const char *img_path = argv[1];

    s64_ctx *ctx = (s64_ctx *)calloc(1, sizeof(*ctx));
    if (!ctx) {
        S64_DBG("out of memory\n");
        return 1;
    }
    ctx->img_path = img_path;
    pthread_mutex_init(&ctx->lock, NULL);

    if (s64_fs_open(&ctx->fs, img_path) != 0) {
        perror("s64_fs_open");
        pthread_mutex_destroy(&ctx->lock);
        free(ctx);
        return 1;
    }
    if (s64_fs_validate(&ctx->fs) != 0) {
        perror("s64_fs_validate");
        s64_fs_close(&ctx->fs);
        pthread_mutex_destroy(&ctx->lock);
        free(ctx);
        return 1;
    }

    if (s64_vfs_init(&ctx->vfs) != 0) {
        perror("s64_vfs_init");
        s64_fs_close(&ctx->fs);
        pthread_mutex_destroy(&ctx->lock);
        free(ctx);
        return 1;
    }
    if (s64_vfs_load_from_fs_strict(&ctx->vfs, &ctx->fs) != 0) {
        S64_DBG("s64_vfs_load_from_fs_strict failed\n");
        s64_vfs_destroy(&ctx->vfs);
        s64_fs_close(&ctx->fs);
        pthread_mutex_destroy(&ctx->lock);
        free(ctx);
        return 1;
    }

    /* Build fuse argv: drop argv[1] (image path), keep mountpoint + options.
     * Always append -o default_permissions: the FS layer performs no access
     * checks itself, so the kernel must enforce the stored uid/gid/mode —
     * this is what keeps an allow_other mount from being a full bypass. */
    static char opt_o[] = "-o";
    static char opt_dp[] = "default_permissions";
    int fuse_argc = argc - 1;
    char **fuse_argv = (char **)calloc((size_t)fuse_argc + 2u, sizeof(char *));
    if (!fuse_argv) {
        S64_DBG("out of memory\n");
        s64_vfs_destroy(&ctx->vfs);
        s64_fs_close(&ctx->fs);
        pthread_mutex_destroy(&ctx->lock);
        free(ctx);
        return 1;
    }

    fuse_argv[0] = argv[0];
    for (int i = 2; i < argc; ++i) {
        fuse_argv[i - 1] = argv[i];
    }
    fuse_argv[fuse_argc++] = opt_o;
    fuse_argv[fuse_argc++] = opt_dp;

    int ret = fuse_main(fuse_argc, fuse_argv, &s64_ops, ctx);

    free(fuse_argv);
    return ret;
}
