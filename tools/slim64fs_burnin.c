// SPDX-License-Identifier: MIT
/*
 * slim64fs_burnin — V8.1 barrier-targeted SIGKILL crash simulator
 *
 * Mounts Slim64FS, runs a workload, SIGKILLs the FUSE process at a named
 * barrier, remounts, and verifies the Option A durability contract.
 *
 * Usage:
 *   slim64fs_burnin --image IMG --mount MNT --mkfs BIN --fuse BIN
 *                   [--check BIN] [--dump BIN]
 *                   [--forensic-dir DIR] [--trace-io]
 *                   --workload write|write-large|mkdir|rename|rename-cross|
 *                               unlink|rmdir|truncate-shrink|truncate-grow|mixed
 *                   --barrier pre-fsync|post-fsync|mid-write|no-fsync
 *                   --iterations N [--seed S]
 *
 * PASS/FAIL semantics:
 *   FAIL:corrupt  — slim64fs-check failed or baseline corrupted (always a bug)
 *   FAIL:mismatch — operation result contradicts contract claim (useful finding)
 *   PASS          — contract claim holds for this iteration
 */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* --- constants --- */
#define BASELINE_FNAME    "baseline"
#define BASELINE_DATA     "SLIM64FS_BURNIN_BASELINE_V8\n"
#define BASELINE_LEN      29
#define CKPT_FNAME        ".burnin_ckpt"
#define WORKFILE_FNAME    "workfile"
#define WORKDIR_FNAME     "workdir"
#define RENAME_SRC_FNAME  "rename_src"
#define RENAME_DST_FNAME  "rename_dst"
#define CROSSDIR_FNAME    "crossdir"

#define BLOCK_SZ          4096U
#define LARGE_BLOCKS      8U
#define LARGE_SZ          (BLOCK_SZ * LARGE_BLOCKS)

#define MOUNT_POLL_US     50000    /* 50ms */
#define MOUNT_TIMEOUT_US  5000000  /* 5s */

/* --- types --- */
typedef enum {
    WL_WRITE = 0, WL_WRITE_LARGE, WL_MKDIR, WL_RENAME, WL_RENAME_CROSS,
    WL_UNLINK, WL_RMDIR, WL_TRUNC_SHRINK, WL_TRUNC_GROW, WL_MIXED
} workload_t;

typedef enum {
    BAR_PRE_FSYNC = 0, BAR_POST_FSYNC, BAR_MID_WRITE, BAR_NO_FSYNC
} barrier_t;

typedef struct {
    const char *image;
    const char *mount;
    const char *mkfs_bin;
    const char *fuse_bin;
    const char *check_bin;
    const char *dump_bin;
    const char *forensic_dir;
    int         forensic;
    int         trace_io;
    workload_t  workload;
    const char *workload_str;
    barrier_t   barrier;
    const char *barrier_str;
    int         iterations;
} burnin_cfg;

/* --- error helpers --- */

_Noreturn static void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "burnin: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    exit(1);
}

/* --- process helpers --- */

/* fork+exec argv[0]; redirect child stdout/stderr to /dev/null; return exit code */
static int run_cmd(const char *const argv[]) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, STDOUT_FILENO); dup2(dn, STDERR_FILENO); close(dn); }
        if (argv && argv[0]) execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* fork+exec argv[0]; redirect child stdout/stderr to file; return exit code */
static int run_cmd_to_file(const char *const argv[], const char *out_path) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            close(fd);
        }
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* spawn FUSE in foreground single-threaded mode; return pid */
static pid_t start_fuse(const char *fuse_bin, const char *image, const char *mnt) {
    pid_t pid = fork();
    if (pid < 0) die("fork fuse: %s", strerror(errno));
    if (pid == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, STDOUT_FILENO); dup2(dn, STDERR_FILENO); close(dn); }
        char *const args[] = { (char *)fuse_bin, (char *)image, (char *)mnt,
                               "-f", "-s", NULL };
        execv(fuse_bin, args);
        _exit(127);
    }
    return pid;
}

static pid_t start_fuse_with_trace(const burnin_cfg *cfg, int iter) {
    pid_t pid = fork();
    if (pid < 0) die("fork traced fuse: %s", strerror(errno));
    if (pid == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, STDOUT_FILENO); dup2(dn, STDERR_FILENO); close(dn); }
        char prefix[PATH_MAX];
        snprintf(prefix, sizeof(prefix), "%s/iter_%03d.trace", cfg->forensic_dir, iter);
        char *const args[] = {
            "strace", "-ff", "-tt", "-o", prefix,
            "-e", "trace=openat,pwrite64,write,fdatasync,fsync,close",
            (char *)cfg->fuse_bin, (char *)cfg->image, (char *)cfg->mount, "-f", "-s",
            NULL
        };
        execvp("strace", args);
        _exit(127);
    }
    return pid;
}

/* poll statvfs until FUSE mount is responsive or timeout */
static int is_mountpoint_active(const char *mnt) {
    const char *a[] = { "mountpoint", "-q", mnt, NULL };
    return run_cmd(a) == 0;
}

static int wait_for_mount(const char *mnt, pid_t fuse_pid) {
    if (!mnt) return -1;
    for (int elapsed = 0; elapsed < MOUNT_TIMEOUT_US; elapsed += MOUNT_POLL_US) {
        struct statvfs sv;
        if (fuse_pid > 0 && kill(fuse_pid, 0) != 0) return -1;
        if (is_mountpoint_active(mnt) && statvfs(mnt, &sv) == 0 && sv.f_blocks > 0) return 0;
        usleep((useconds_t)MOUNT_POLL_US);
    }
    return -1;
}

/* Crash-kill FUSE: SIGKILL first so destroy/unmount durability hooks cannot run.
 * Lazy-unmount is cleanup only after process death. */
static void kill_fuse(pid_t pid, const char *mnt) {
    if (pid <= 0) return;
    kill(pid, SIGKILL);
    int st;
    waitpid(pid, &st, 0);
    (void)st;
    if (mnt) {
        const char *a[] = { "fusermount3", "-uz", mnt, NULL };
        run_cmd(a);
        usleep(100000U);
    }
}

/* lazy unmount (safe after SIGKILL; clears kernel mount state) */
static void lazy_unmount(const char *mnt) {
    const char *a[] = { "fusermount3", "-uz", mnt, NULL };
    run_cmd(a);
    usleep(200000U);
}


static int do_mkfs(const burnin_cfg *c) {
    const char *a[] = { c->mkfs_bin, c->image, "--size", "64M", "--force", NULL };
    return run_cmd(a);
}

static void forensic_snapshot(const burnin_cfg *cfg, int iter, const char *phase) {
    if (!cfg->forensic || !cfg->forensic_dir || !cfg->dump_bin || !cfg->check_bin) return;

    char base[PATH_MAX];
    char dump_out[PATH_MAX];
    char check_out[PATH_MAX];
    int n1 = snprintf(base, sizeof(base), "%s/iter_%03d_%s", cfg->forensic_dir, iter, phase);
    if (n1 < 0 || (size_t)n1 >= sizeof(base)) return;
    int n2 = snprintf(dump_out, sizeof(dump_out), "%s.dump.txt", base);
    if (n2 < 0 || (size_t)n2 >= sizeof(dump_out)) return;
    int n3 = snprintf(check_out, sizeof(check_out), "%s.check.txt", base);
    if (n3 < 0 || (size_t)n3 >= sizeof(check_out)) return;

    const char *dump_args[] = { cfg->dump_bin, "--superblock", "--commits", "--txn",
                                "--inodes", "--dirlog", "1", "--bitmap", cfg->image, NULL };
    const char *check_args[] = { cfg->check_bin, "--verify", cfg->image, NULL };
    (void)run_cmd_to_file(dump_args, dump_out);
    (void)run_cmd_to_file(check_args, check_out);
}

static int parse_check_report(const char *path,
                              int *has_corrupt,
                              int *has_unreachable,
                              int *has_dirty_bitmap,
                              int *has_dirty_inode) {
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    char line[1024];
    *has_corrupt = 0;
    *has_unreachable = 0;
    *has_dirty_bitmap = 0;
    *has_dirty_inode = 0;
    while (fgets(line, sizeof(line), fp)) {
        if (strstr(line, "[CORRUPT")) *has_corrupt = 1;
        if (strstr(line, "[UNREACHABLE")) *has_unreachable = 1;
        if (strstr(line, "DIRTY_BITMAP")) *has_dirty_bitmap = 1;
        if (strstr(line, "DIRTY_INODE_TABLE")) *has_dirty_inode = 1;
    }
    fclose(fp);
    return 0;
}

static int check_image_classified(const burnin_cfg *cfg,
                                  int *has_corrupt,
                                  int *has_unreachable,
                                  int *has_dirty_primary) {
    char tmp[] = "/tmp/s64burnin-check-XXXXXX";
    int fd = mkstemp(tmp);
    if (fd < 0) return -1;
    close(fd);

    const char *args[] = { cfg->check_bin, cfg->image, NULL };
    (void)run_cmd_to_file(args, tmp);

    int has_dirty_bitmap = 0, has_dirty_inode = 0;
    int rc = parse_check_report(tmp, has_corrupt, has_unreachable,
                                &has_dirty_bitmap, &has_dirty_inode);
    unlink(tmp);
    if (rc != 0) return -1;
    *has_dirty_primary = (has_dirty_bitmap || has_dirty_inode) ? 1 : 0;
    return 0;
}

/* --- filesystem helpers --- */

/*
 * Trigger a checkpoint by writing and fsyncing a temp file.
 * slim64fs calls s64_fs_checkpoint in s64_fsync — any file fd works.
 * Important: do NOT mutate namespace after fsync in post-fsync tests.
 * Leave the marker file in place so crash timing represents "after fsync return".
 */
static int trigger_checkpoint(const char *mnt) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", mnt, CKPT_FNAME);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    ssize_t n = write(fd, "C", 1);
    int rc = (n == 1) ? fsync(fd) : -1;
    if (close(fd) != 0) return -1;
    return rc;
}

/* write baseline sentinel and fsync it */
static int write_baseline(const char *mnt) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", mnt, BASELINE_FNAME);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    ssize_t n = write(fd, BASELINE_DATA, BASELINE_LEN);
    int rc = (n == (ssize_t)BASELINE_LEN) ? fsync(fd) : -1;
    if (close(fd) != 0) return -1;
    return rc;
}

/* verify baseline sentinel content is exact */
static int verify_baseline(const char *mnt) {
    char path[PATH_MAX], buf[BASELINE_LEN + 1];
    snprintf(path, sizeof(path), "%s/%s", mnt, BASELINE_FNAME);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, BASELINE_LEN + 1);
    close(fd);
    if (n != (ssize_t)BASELINE_LEN) return -1;
    return memcmp(buf, BASELINE_DATA, (size_t)BASELINE_LEN) == 0 ? 0 : -1;
}

/* --- worker (executes in forked child process) --- */

static void worker_signal(int fd) { char b = 'B'; ssize_t w = write(fd, &b, 1); (void)w; }

static void worker_run(const char *mnt, workload_t wl, barrier_t bar, int sig_fd) {
    char workfile[PATH_MAX], workdir[PATH_MAX], rename_src[PATH_MAX],
         rename_dst[PATH_MAX], crossdir[PATH_MAX], cross_dst[PATH_MAX];
    snprintf(workfile,   sizeof(workfile),   "%s/%s", mnt, WORKFILE_FNAME);
    snprintf(workdir,    sizeof(workdir),    "%s/%s", mnt, WORKDIR_FNAME);
    snprintf(rename_src, sizeof(rename_src), "%s/%s", mnt, RENAME_SRC_FNAME);
    snprintf(rename_dst, sizeof(rename_dst), "%s/%s", mnt, RENAME_DST_FNAME);
    snprintf(crossdir,   sizeof(crossdir),   "%s/%s", mnt, CROSSDIR_FNAME);
    snprintf(cross_dst,  sizeof(cross_dst),  "%s/%s/%s", mnt, CROSSDIR_FNAME, WORKFILE_FNAME);

    char small[64];
    memset(small, 'X', sizeof(small));

    char *large = malloc((size_t)LARGE_SZ);
    if (!large) _exit(1);
    memset(large, 'L', (size_t)LARGE_SZ);

    int do_sync = (bar == BAR_POST_FSYNC);
    int fd;
    ssize_t n;

    switch (wl) {
    case WL_WRITE:
        fd = open(workfile, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) _exit(1);
        n = write(fd, small, sizeof(small));
        if (n != (ssize_t)sizeof(small)) _exit(1);
        if (do_sync && fsync(fd) != 0) _exit(1);
        if (close(fd) != 0) _exit(1);
        break;

    case WL_WRITE_LARGE:
        fd = open(workfile, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) _exit(1);
        if (bar == BAR_MID_WRITE) {
            /* write first half, signal kill, exit — second half never sent */
            n = write(fd, large, LARGE_SZ / 2U);
            if (n != (ssize_t)(LARGE_SZ / 2U)) _exit(1);
            if (close(fd) != 0) _exit(1);
            free(large);
            worker_signal(sig_fd);
            _exit(0);
        }
        n = write(fd, large, (size_t)LARGE_SZ);
        if (n != (ssize_t)LARGE_SZ) _exit(1);
        if (do_sync && fsync(fd) != 0) _exit(1);
        if (close(fd) != 0) _exit(1);
        break;

    case WL_MKDIR:
        if (mkdir(workdir, 0755) != 0) _exit(1);
        if (do_sync && trigger_checkpoint(mnt) != 0) _exit(1);
        break;

    case WL_RENAME:
        fd = open(rename_src, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) _exit(1);
        n = write(fd, small, sizeof(small));
        if (n != (ssize_t)sizeof(small)) _exit(1);
        if (close(fd) != 0) _exit(1);
        if (rename(rename_src, rename_dst) != 0) _exit(1);
        if (do_sync && trigger_checkpoint(mnt) != 0) _exit(1);
        break;

    case WL_RENAME_CROSS:
        if (mkdir(crossdir, 0755) != 0) _exit(1);
        fd = open(workfile, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) _exit(1);
        n = write(fd, small, sizeof(small));
        if (n != (ssize_t)sizeof(small)) _exit(1);
        if (close(fd) != 0) _exit(1);
        if (rename(workfile, cross_dst) != 0) _exit(1);
        if (do_sync && trigger_checkpoint(mnt) != 0) _exit(1);
        break;

    case WL_UNLINK:
        fd = open(workfile, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) _exit(1);
        n = write(fd, small, sizeof(small));
        if (n != (ssize_t)sizeof(small)) _exit(1);
        if (do_sync && fsync(fd) != 0) _exit(1);
        if (close(fd) != 0) _exit(1);
        if (unlink(workfile) != 0) _exit(1);
        if (do_sync && trigger_checkpoint(mnt) != 0) _exit(1);
        break;

    case WL_RMDIR:
        if (mkdir(workdir, 0755) != 0) _exit(1);
        if (rmdir(workdir) != 0) _exit(1);
        if (do_sync && trigger_checkpoint(mnt) != 0) _exit(1);
        break;

    case WL_TRUNC_SHRINK:
        fd = open(workfile, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) _exit(1);
        n = write(fd, large, (size_t)LARGE_SZ);
        if (n != (ssize_t)LARGE_SZ) _exit(1);
        if (close(fd) != 0) _exit(1);
        if (truncate(workfile, (off_t)BLOCK_SZ) != 0) _exit(1);
        if (do_sync) {
            fd = open(workfile, O_WRONLY);
            if (fd < 0 || fsync(fd) != 0 || close(fd) != 0) _exit(1);
        }
        break;

    case WL_TRUNC_GROW:
        fd = open(workfile, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) _exit(1);
        n = write(fd, small, sizeof(small));
        if (n != (ssize_t)sizeof(small)) _exit(1);
        if (close(fd) != 0) _exit(1);
        if (truncate(workfile, (off_t)LARGE_SZ) != 0) _exit(1);
        if (do_sync) {
            fd = open(workfile, O_WRONLY);
            if (fd < 0 || fsync(fd) != 0 || close(fd) != 0) _exit(1);
        }
        break;

    case WL_MIXED:
        fd = open(workfile, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) _exit(1);
        n = write(fd, small, sizeof(small));
        if (n != (ssize_t)sizeof(small)) _exit(1);
        if (close(fd) != 0) _exit(1);
        if (mkdir(workdir, 0755) != 0) _exit(1);
        if (rename(workfile, rename_dst) != 0) _exit(1);
        if (do_sync && trigger_checkpoint(mnt) != 0) _exit(1);
        break;
    }

    free(large);
    worker_signal(sig_fd);
    _exit(0);
}

/* --- verification --- */

/*
 * Return 0 if the post-crash state matches the contract expectation.
 *
 * A survive-vs-rollback mismatch is a [FAIL:mismatch] — a contract finding,
 * not a corruption bug. slim64fs-check handles structural corruption.
 */
static int verify_result(const char *mnt, workload_t wl, barrier_t bar,
                          char *note_out, size_t note_cap) {
    char workfile[PATH_MAX], workdir[PATH_MAX], rename_dst[PATH_MAX],
         crossdir[PATH_MAX], cross_dst[PATH_MAX];
    snprintf(workfile,   sizeof(workfile),   "%s/%s", mnt, WORKFILE_FNAME);
    snprintf(workdir,    sizeof(workdir),    "%s/%s", mnt, WORKDIR_FNAME);
    snprintf(rename_dst, sizeof(rename_dst), "%s/%s", mnt, RENAME_DST_FNAME);
    snprintf(crossdir,   sizeof(crossdir),   "%s/%s", mnt, CROSSDIR_FNAME);
    snprintf(cross_dst,  sizeof(cross_dst),  "%s/%s/%s", mnt, CROSSDIR_FNAME, WORKFILE_FNAME);

    struct stat st;

    if (bar == BAR_MID_WRITE) {
        snprintf(note_out, note_cap, "slim64fs-check only");
        return 0;
    }

    if (bar == BAR_POST_FSYNC) {
        /* operation must have survived */
        switch (wl) {
        case WL_WRITE:
            if (stat(workfile, &st) != 0) {
                snprintf(note_out, note_cap, "workfile missing after post-fsync");
                return -1;
            }
            return 0;
        case WL_WRITE_LARGE:
            if (stat(workfile, &st) != 0) {
                snprintf(note_out, note_cap, "workfile missing after post-fsync");
                return -1;
            }
            return 0;
        case WL_MKDIR:
            if (stat(workdir, &st) != 0) {
                snprintf(note_out, note_cap, "workdir missing after post-fsync");
                return -1;
            }
            return 0;
        case WL_RENAME:
            if (stat(rename_dst, &st) != 0) {
                snprintf(note_out, note_cap, "rename_dst missing after post-fsync");
                return -1;
            }
            return 0;
        case WL_RENAME_CROSS:
            if (stat(crossdir, &st) != 0 || stat(cross_dst, &st) != 0) {
                snprintf(note_out, note_cap, "cross-dir rename target missing after post-fsync");
                return -1;
            }
            return 0;
        case WL_UNLINK:
            if (stat(workfile, &st) == 0) {
                snprintf(note_out, note_cap, "unlinked workfile still exists after post-fsync");
                return -1;
            }
            return 0;
        case WL_RMDIR:
            if (stat(workdir, &st) == 0) {
                snprintf(note_out, note_cap, "rmdired workdir still exists after post-fsync");
                return -1;
            }
            return 0;
        case WL_TRUNC_SHRINK:
            if (stat(workfile, &st) != 0) {
                snprintf(note_out, note_cap, "workfile missing after post-fsync truncate-shrink");
                return -1;
            }
            if (st.st_size != (off_t)BLOCK_SZ) {
                snprintf(note_out, note_cap, "size %lld != %u after truncate-shrink",
                         (long long)st.st_size, BLOCK_SZ);
                return -1;
            }
            return 0;
        case WL_TRUNC_GROW:
            if (stat(workfile, &st) != 0) {
                snprintf(note_out, note_cap, "workfile missing after post-fsync truncate-grow");
                return -1;
            }
            if (st.st_size != (off_t)LARGE_SZ) {
                snprintf(note_out, note_cap, "size %lld != %u after truncate-grow",
                         (long long)st.st_size, LARGE_SZ);
                return -1;
            }
            return 0;
        case WL_MIXED:
            if (stat(workdir, &st) != 0 || stat(rename_dst, &st) != 0) {
                snprintf(note_out, note_cap, "mixed op artifacts missing after post-fsync");
                return -1;
            }
            return 0;
        }
    }

    /* pre-fsync / no-fsync: contract claims rollback — file must not exist.
     * If it exists, slim64fs committed more aggressively than claimed (finding, not corruption). */
    switch (wl) {
    case WL_WRITE:
    case WL_WRITE_LARGE:
        if (stat(workfile, &st) == 0) {
            int fd = open(workfile, O_RDONLY);
            char c = '?';
            ssize_t rn = (fd >= 0) ? read(fd, &c, 1) : -1;
            if (fd >= 0) close(fd);
            snprintf(note_out, note_cap,
                     "workfile survived %s size=%lld first_byte=%c (contract claims rollback — implementation is stronger)",
                     bar == BAR_NO_FSYNC ? "no-fsync" : "pre-fsync",
                     (long long)st.st_size,
                     (rn == 1 && c >= 32 && c <= 126) ? c : '?');
            return -1;
        }
        return 0;
    case WL_MKDIR:
        if (stat(workdir, &st) == 0) {
            snprintf(note_out, note_cap,
                     "workdir survived %s mode=0%o (contract claims rollback)",
                     bar == BAR_NO_FSYNC ? "no-fsync" : "pre-fsync", st.st_mode);
            return -1;
        }
        return 0;
    case WL_RMDIR:
        /* after rmdir, workdir should be gone; slim64fs-check handles consistency */
        return 0;
    default:
        /* rename/unlink/truncate/mixed: partial state possible; check is the judge */
        return 0;
    }
}

/* --- iteration --- */

#define FAIL(msg) do { \
    snprintf(reason, sizeof(reason), "%s", (msg)); \
    fail_type = "corrupt"; \
    result = -1; goto done; \
} while (0)

#define FAIL_MISMATCH(msg) do { \
    snprintf(reason, sizeof(reason), "%s", (msg)); \
    fail_type = "mismatch"; \
    result = -1; goto done; \
} while (0)

static int run_iteration(const burnin_cfg *cfg, int iter) {
    char        reason[512];
    char        note[256];
    const char *fail_type = "corrupt";
    pid_t       fuse_pid   = -1;
    pid_t       worker_pid = -1;
    int         pipe_rd    = -1;
    int         pipe_wr    = -1;
    int         pipe_fds[2];
    int         result     = 0;
    int         wst;
    int         pre_has_corrupt = 0, pre_has_unreachable = 0, pre_has_dirty = 0;
    int         post_has_corrupt = 0, post_has_unreachable = 0, post_has_dirty = 0;
    int         pass_warn_c1 = 0, pass_warn_c2 = 0;

    reason[0] = '\0';
    note[0]   = '\0';

    /* clean up any leftover mount from a previous iteration or test run */
    lazy_unmount(cfg->mount);

    if (do_mkfs(cfg) != 0) FAIL("mkfs failed");

    if (cfg->forensic && cfg->trace_io) {
        fuse_pid = start_fuse_with_trace(cfg, iter);
    } else {
        fuse_pid = start_fuse(cfg->fuse_bin, cfg->image, cfg->mount);
    }
    if (wait_for_mount(cfg->mount, fuse_pid) != 0) {
        kill_fuse(fuse_pid, cfg->mount); fuse_pid = -1;
        FAIL("mount timeout");
    }

    if (write_baseline(cfg->mount) != 0) FAIL("baseline write failed");

    if (pipe(pipe_fds) != 0) die("pipe: %s", strerror(errno));
    pipe_rd = pipe_fds[0];
    pipe_wr = pipe_fds[1];

    worker_pid = fork();
    if (worker_pid < 0) die("fork worker: %s", strerror(errno));
    if (worker_pid == 0) {
        close(pipe_rd);
        worker_run(cfg->mount, cfg->workload, cfg->barrier, pipe_wr);
        _exit(0);
    }
    close(pipe_wr); pipe_wr = -1;

    /* wait for worker to reach barrier */
    char barrier_byte;
    ssize_t nr;
    do { nr = read(pipe_rd, &barrier_byte, 1); } while (nr < 0 && errno == EINTR);
    if (nr != 1 || barrier_byte != 'B') {
        fail_type = "workload";
        snprintf(reason, sizeof(reason), "worker did not reach barrier");
        result = -1;
        goto done;
    }
    close(pipe_rd); pipe_rd = -1;

    /* SIGKILL the FUSE process at the barrier (lazy-unmount wakes it first) */
    kill_fuse(fuse_pid, cfg->mount); fuse_pid = -1;

    /* reap worker — worker may have held refs on the mount; release them now */
    waitpid(worker_pid, &wst, 0); worker_pid = -1; (void)wst;

    /* second lazy-unmount after worker exit: releases any residual kernel mount refs */
    lazy_unmount(cfg->mount);

    /* Capture raw image state before any remount/replay path runs. */
    forensic_snapshot(cfg, iter, "postcrash_preremount");

    /* Pre-remount archaeology classification (never a hard gate by itself). */
    if (check_image_classified(cfg, &pre_has_corrupt, &pre_has_unreachable, &pre_has_dirty) != 0) {
        FAIL("slim64fs-check classification failed after crash");
    }

    /* remount and verify */
    if (cfg->forensic && cfg->trace_io) {
        fuse_pid = start_fuse_with_trace(cfg, iter);
    } else {
        fuse_pid = start_fuse(cfg->fuse_bin, cfg->image, cfg->mount);
    }
    if (wait_for_mount(cfg->mount, fuse_pid) != 0) {
        kill_fuse(fuse_pid, cfg->mount); fuse_pid = -1;
        FAIL("remount timeout");
    }

    if (verify_baseline(cfg->mount) != 0) FAIL("baseline corrupted after remount");

    if (verify_result(cfg->mount, cfg->workload, cfg->barrier, note, sizeof(note)) != 0)
        FAIL_MISMATCH(note);

    /* Stop verification FUSE. lazy-unmount wakes it from fuse_dev_do_read,
     * SIGKILL as belt-and-suspenders. Image is already consistent. */
    kill_fuse(fuse_pid, cfg->mount); fuse_pid = -1;

    /* Final gate: classify image after remount verification. */
    if (check_image_classified(cfg, &post_has_corrupt, &post_has_unreachable, &post_has_dirty) != 0) {
        FAIL("slim64fs-check classification failed after verification unmount");
    }
    if (post_has_corrupt || post_has_unreachable) {
        FAIL("slim64fs-check failed after remount verification");
    }

    if ((cfg->barrier == BAR_PRE_FSYNC || cfg->barrier == BAR_NO_FSYNC) && pre_has_dirty) {
        pass_warn_c1 = 1;
    }
    if (cfg->barrier == BAR_MID_WRITE && pre_has_dirty) {
        pass_warn_c2 = 1;
    }

done:
    if (pipe_rd  >= 0) close(pipe_rd);
    if (pipe_wr  >= 0) close(pipe_wr);
    if (worker_pid > 0) { kill(worker_pid, SIGKILL); waitpid(worker_pid, &wst, 0); }
    if (fuse_pid   > 0) { kill_fuse(fuse_pid, cfg->mount); }

    if (result != 0) {
        printf("[FAIL:%s] %s/%s  iter=%03d  reason=%s\n",
               fail_type, cfg->workload_str, cfg->barrier_str, iter, reason);
    } else {
        if (pass_warn_c1) {
            printf("[PASS:WARN_C1_RECOVERABLE_DIRTY_PRIMARY] %s/%s  iter=%03d\n",
                   cfg->workload_str, cfg->barrier_str, iter);
        } else if (pass_warn_c2) {
            printf("[PASS:WARN_C2_MIDWRITE_RECOVERABLE] %s/%s  iter=%03d\n",
                   cfg->workload_str, cfg->barrier_str, iter);
        } else {
            printf("[PASS] %s/%s  iter=%03d\n",
                   cfg->workload_str, cfg->barrier_str, iter);
        }
    }
    fflush(stdout);
    return result;
}

/* --- arg parsing and main --- */

int main(int argc, char **argv) {
    burnin_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.iterations = -1;

    for (int i = 1; i < argc; i++) {
        if      (!strcmp(argv[i], "--image")      && i + 1 < argc) { cfg.image      = argv[++i]; }
        else if (!strcmp(argv[i], "--mount")      && i + 1 < argc) { cfg.mount      = argv[++i]; }
        else if (!strcmp(argv[i], "--mkfs")       && i + 1 < argc) { cfg.mkfs_bin   = argv[++i]; }
        else if (!strcmp(argv[i], "--fuse")       && i + 1 < argc) { cfg.fuse_bin   = argv[++i]; }
        else if (!strcmp(argv[i], "--check")      && i + 1 < argc) { cfg.check_bin  = argv[++i]; }
        else if (!strcmp(argv[i], "--dump")       && i + 1 < argc) { cfg.dump_bin   = argv[++i]; }
        else if (!strcmp(argv[i], "--forensic-dir") && i + 1 < argc) {
            cfg.forensic_dir = argv[++i];
            cfg.forensic = 1;
        }
        else if (!strcmp(argv[i], "--trace-io")) { cfg.trace_io = 1; }
        else if (!strcmp(argv[i], "--iterations") && i + 1 < argc) { cfg.iterations = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "--seed")       && i + 1 < argc) { srand((unsigned int)atoi(argv[++i])); }
        else if (!strcmp(argv[i], "--workload")   && i + 1 < argc) {
            const char *s = argv[++i];
            cfg.workload_str = s;
            if      (!strcmp(s, "write"))           { cfg.workload = WL_WRITE; }
            else if (!strcmp(s, "write-large"))     { cfg.workload = WL_WRITE_LARGE; }
            else if (!strcmp(s, "mkdir"))           { cfg.workload = WL_MKDIR; }
            else if (!strcmp(s, "rename"))          { cfg.workload = WL_RENAME; }
            else if (!strcmp(s, "rename-cross"))    { cfg.workload = WL_RENAME_CROSS; }
            else if (!strcmp(s, "unlink"))          { cfg.workload = WL_UNLINK; }
            else if (!strcmp(s, "rmdir"))           { cfg.workload = WL_RMDIR; }
            else if (!strcmp(s, "truncate-shrink")) { cfg.workload = WL_TRUNC_SHRINK; }
            else if (!strcmp(s, "truncate-grow"))   { cfg.workload = WL_TRUNC_GROW; }
            else if (!strcmp(s, "mixed"))           { cfg.workload = WL_MIXED; }
            else                                    { die("unknown workload: %s", s); }
        }
        else if (!strcmp(argv[i], "--barrier") && i + 1 < argc) {
            const char *s = argv[++i];
            cfg.barrier_str = s;
            if      (!strcmp(s, "pre-fsync"))  { cfg.barrier = BAR_PRE_FSYNC; }
            else if (!strcmp(s, "post-fsync")) { cfg.barrier = BAR_POST_FSYNC; }
            else if (!strcmp(s, "mid-write"))  { cfg.barrier = BAR_MID_WRITE; }
            else if (!strcmp(s, "no-fsync"))   { cfg.barrier = BAR_NO_FSYNC; }
            else                               { die("unknown barrier: %s", s); }
        }
        else { die("unknown argument: %s", argv[i]); }
    }

    if (!cfg.image || !cfg.mount || !cfg.mkfs_bin || !cfg.fuse_bin)
        die("required: --image --mount --mkfs --fuse");
    if (!cfg.workload_str) die("required: --workload");
    if (!cfg.barrier_str)  die("required: --barrier");
    if (cfg.iterations <= 0) die("required: --iterations N (N > 0)");

    /* default check_bin: slim64fs-check in same directory as fuse_bin */
    static char check_default[PATH_MAX];
    if (!cfg.check_bin) {
        const char *slash = strrchr(cfg.fuse_bin, '/');
        if (slash) {
            int dir_len = (int)(slash - cfg.fuse_bin + 1);
            snprintf(check_default, sizeof(check_default),
                     "%.*sslim64fs-check", dir_len, cfg.fuse_bin);
        } else {
            snprintf(check_default, sizeof(check_default), "slim64fs-check");
        }
        cfg.check_bin = check_default;
    }

    static char dump_default[PATH_MAX];
    if (!cfg.dump_bin) {
        const char *slash = strrchr(cfg.fuse_bin, '/');
        if (slash) {
            int dir_len = (int)(slash - cfg.fuse_bin + 1);
            snprintf(dump_default, sizeof(dump_default),
                     "%.*sslim64fs-dump", dir_len, cfg.fuse_bin);
        } else {
            snprintf(dump_default, sizeof(dump_default), "slim64fs-dump");
        }
        cfg.dump_bin = dump_default;
    }

    if (cfg.forensic) {
        if (!cfg.forensic_dir) die("forensic mode requires --forensic-dir");
        if (mkdir(cfg.forensic_dir, 0755) != 0 && errno != EEXIST) {
            die("mkdir forensic-dir: %s", strerror(errno));
        }
    }

    if (cfg.barrier == BAR_MID_WRITE && cfg.workload != WL_WRITE_LARGE) {
        fprintf(stderr, "burnin: note: mid-write barrier with non-large workload "
                        "— timing is best-effort, slim64fs-check judges result\n");
    }

    int pass = 0, fail = 0;
    for (int i = 1; i <= cfg.iterations; i++) {
        if (run_iteration(&cfg, i) == 0) pass++;
        else fail++;
    }

    printf("\n%s/%s: %d passed, %d failed of %d\n",
           cfg.workload_str, cfg.barrier_str, pass, fail, cfg.iterations);
    return fail > 0 ? 1 : 0;
}
