#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "s64_dirlog.h"
#include "s64_disk.h"
#include "s64_fs.h"

static int failf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    return 1;
}

static int run_capture_argv(const char *bin, char *const argv[], int *exit_out,
                            char *buf, size_t cap) {
    int pipefd[2];
    if (pipe(pipefd) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[0]);
        close(pipefd[1]);
        execv(bin, argv);
        _exit(127);
    }

    close(pipefd[1]);
    size_t used = 0;
    while (used + 1 < cap) {
        ssize_t n = read(pipefd[0], buf + used, cap - 1 - used);
        if (n <= 0) break;
        used += (size_t)n;
    }
    buf[used] = '\0';
    close(pipefd[0]);

    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    *exit_out = WIFEXITED(status) ? WEXITSTATUS(status) : 255;
    return 0;
}

static int run_capture(const char *bin, int *rc, char *out, size_t outcap,
                       int argc, const char **args) {
    char *argv[32];
    if (argc + 2 > (int)(sizeof(argv) / sizeof(argv[0]))) return -1;
    argv[0] = (char *)bin;
    for (int i = 0; i < argc; ++i) argv[i + 1] = (char *)args[i];
    argv[argc + 1] = NULL;
    return run_capture_argv(bin, argv, rc, out, outcap);
}

static int get_layout_blocks(const char *img, uint64_t *commit_a, uint64_t *commit_b, uint64_t *txn) {
    int fd = open(img, O_RDONLY);
    if (fd < 0) return -1;
    uint8_t sb_disk[S64_DISK_SUPER_SIZE];
    if (pread(fd, sb_disk, sizeof(sb_disk), 0) != (ssize_t)sizeof(sb_disk)) {
        close(fd);
        return -1;
    }
    close(fd);

    s64_super sb;
    if (s64_super_decode(&sb, sb_disk) != 0) return -1;
    *commit_a = sb.inode_table_start + sb.inode_table_blocks;
    *commit_b = s64_le64_get(sb.reserved + 0);
    *txn = (*commit_b == 0) ? 0 : (*commit_b + 1u);
    return 0;
}

static int parse_applied_orphan_ino(const char *out, uint64_t *ino_out) {
    const char *p = strstr(out, "applied: inject-orphan ino=");
    if (!p) return -1;
    p += strlen("applied: inject-orphan ino=");
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(p, &end, 10);
    if (errno != 0 || !end) return -1;
    *ino_out = (uint64_t)v;
    return 0;
}

static int setup_dir_with_dirlog(const char *img, uint64_t *dir_ino_out) {
    s64_fs fs;
    if (s64_fs_open(&fs, img) != 0) return -1;

    uint64_t dir_ino = 0;
    for (uint64_t ino = 2; ino <= fs.sb.inode_count; ++ino) {
        s64_disk_inode din;
        if (s64_fs_read_inode(&fs, ino, &din) != 0) {
            s64_fs_close(&fs);
            return -1;
        }
        if (din.mode == 0) {
            dir_ino = ino;
            break;
        }
    }
    if (dir_ino == 0) {
        s64_fs_close(&fs);
        return -1;
    }

    s64_disk_inode dir;
    memset(&dir, 0, sizeof(dir));
    dir.mode = (uint16_t)(S_IFDIR | 0755);
    dir.links = 2;
    dir.size = 0;
    dir.first_block = 0;
    if (s64_fs_write_inode(&fs, dir_ino, &dir) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    if (s64_dirlog_append_record(&fs, dir_ino, 1, 1, S64_DIROP_CREATE, "", 0, NULL) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    if (s64_fs_checkpoint(&fs) != 0) {
        s64_fs_close(&fs);
        return -1;
    }

    s64_fs_close(&fs);
    *dir_ino_out = dir_ino;
    return 0;
}

int main(void) {
    const char *debug_bin = getenv("SLIM64_DEBUG_BIN");
    if (!debug_bin || !*debug_bin) debug_bin = "/tmp/slim64fs-phase9/slim64fs-debug";
    const char *check_bin = getenv("SLIM64_CHECK_BIN");
    if (!check_bin || !*check_bin) check_bin = "/tmp/slim64fs-phase9/slim64fs-check";
    const char *salvage_bin = getenv("SLIM64_SALVAGE_BIN");
    if (!salvage_bin || !*salvage_bin) salvage_bin = "/tmp/slim64fs-phase9/slim64fs-salvage";
    const char *dump_bin = getenv("SLIM64_DUMP_BIN");
    if (!dump_bin || !*dump_bin) dump_bin = "/tmp/slim64fs-phase9/slim64fs-dump";
    const char *info_bin = getenv("SLIM64_INFO_BIN");
    if (!info_bin || !*info_bin) info_bin = "/tmp/slim64fs-phase9/slim64fs-info";

    char img[256], out[131072], outdir[256];
    int rc = 0;
    uint64_t commit_a = 0, commit_b = 0, txn_block = 0;

    snprintf(img, sizeof(img), "/tmp/slim64fs_debug_test_%lu.img", (unsigned long)getpid());
    snprintf(outdir, sizeof(outdir), "/tmp/slim64fs_debug_out_%lu", (unsigned long)getpid());
    (void)mkdir(outdir, 0755);

    {
        const char *a[] = {"--flip-crc", "1", img};
        if (run_capture(debug_bin, &rc, out, sizeof(out), 3, a) != 0 || rc != 1 ||
            strstr(out, "--yes") == NULL) {
            return failf("missing --yes should fail\n%s", out);
        }
    }

    {
        const char *a[] = {"--yes", img};
        if (run_capture(debug_bin, &rc, out, sizeof(out), 2, a) != 0 || rc != 1) {
            return failf("--yes only should fail rc=1\n%s", out);
        }
    }

    {
        const char *a[] = {"--burnin", "1", img};
        if (run_capture(debug_bin, &rc, out, sizeof(out), 3, a) != 0 || rc != 1 ||
            strstr(out, "deferred") == NULL) {
            return failf("--burnin deferred message expected\n%s", out);
        }
    }

    {
        const char *a[] = {"--yes", "--invalidate-slot", "X", img};
        if (run_capture(debug_bin, &rc, out, sizeof(out), 4, a) != 0 || rc != 1) {
            return failf("invalid slot should fail\n%s", out);
        }
    }

    if (s64_fs_format_force(img, 4096) != 0) return failf("format failed");
    if (get_layout_blocks(img, &commit_a, &commit_b, &txn_block) != 0) return failf("layout read failed");

    {
        char blkarg[32];
        snprintf(blkarg, sizeof(blkarg), "%" PRIu64, commit_a);
        const char *a[] = {"--yes", "--flip-crc", blkarg, img};
        if (run_capture(debug_bin, &rc, out, sizeof(out), 4, a) != 0 || rc != 0) {
            return failf("flip-crc should succeed\n%s", out);
        }
        if (strstr(out, "applied: flip-crc") == NULL) return failf("flip-crc applied line missing");
        {
            const char *c[] = {"--verify", img};
            if (run_capture(check_bin, &rc, out, sizeof(out), 2, c) != 0 || rc != 2) {
                return failf("verify after flip-crc should be corrupt rc=2\n%s", out);
            }
        }
    }

    if (s64_fs_format_force(img, 4096) != 0) return failf("reformat failed");
    {
        const char *a[] = {"--yes", "--invalidate-slot", "A", img};
        if (run_capture(debug_bin, &rc, out, sizeof(out), 4, a) != 0 || rc != 0) {
            return failf("invalidate-slot A should succeed\n%s", out);
        }
        {
            const char *c[] = {"--verify", img};
            if (run_capture(check_bin, &rc, out, sizeof(out), 2, c) != 0 || rc == 4) {
                return failf("verify after invalidate-slot A should not tool-fail\n%s", out);
            }
        }
    }

    if (s64_fs_format_force(img, 4096) != 0) return failf("reformat 2 failed");
    {
        uint64_t orphan_ino = 0;
        const char *a[] = {"--yes", "--inject-orphan", img};
        if (run_capture(debug_bin, &rc, out, sizeof(out), 3, a) != 0 || rc != 0) {
            return failf("inject-orphan should succeed\n%s", out);
        }
        if (parse_applied_orphan_ino(out, &orphan_ino) != 0) {
            return failf("unable to parse orphan ino from output\n%s", out);
        }
        {
            const char *c[] = {img};
            if (run_capture(check_bin, &rc, out, sizeof(out), 1, c) != 0 || strstr(out, "UNREACHABLE") == NULL) {
                return failf("check should report unreachable orphan\n%s", out);
            }
        }
        {
            const char *s[] = {"--orphans", "--output-dir", outdir, img};
            char pbin[512];
            struct stat st;
            snprintf(pbin, sizeof(pbin), "%s/ino_%" PRIu64 ".bin", outdir, orphan_ino);
            if (run_capture(salvage_bin, &rc, out, sizeof(out), 4, s) != 0 || (rc != 0 && rc != 1)) {
                return failf("salvage --orphans should recover injected orphan\n%s", out);
            }
            if (stat(pbin, &st) != 0) {
                return failf("salvage did not recover orphan payload: %s", pbin);
            }
        }
    }

    if (s64_fs_format_force(img, 4096) != 0) return failf("reformat 3 failed");
    {
        uint64_t dir_ino = 0;
        if (setup_dir_with_dirlog(img, &dir_ino) != 0) return failf("dirlog fixture setup failed");
        char inoarg[32];
        snprintf(inoarg, sizeof(inoarg), "%" PRIu64, dir_ino);
        {
            const char *a[] = {"--yes", "--tear-dirlog", inoarg, img};
            if (run_capture(debug_bin, &rc, out, sizeof(out), 4, a) != 0 || rc != 0) {
                return failf("tear-dirlog should succeed\n%s", out);
            }
        }
        {
            const char *d[] = {"--dirlog", inoarg, img};
            if (run_capture(dump_bin, &rc, out, sizeof(out), 3, d) != 0 || rc != 0 ||
                strstr(out, "crc=0x00000000") == NULL) {
                return failf("dump should show torn dirlog tail\n%s", out);
            }
        }
        {
            const char *c[] = {"--verify", img};
            if (run_capture(check_bin, &rc, out, sizeof(out), 2, c) != 0 || rc == 4) {
                return failf("verify should still be readable after dirlog tear\n%s", out);
            }
        }
    }

    if (s64_fs_format_force(img, 4096) != 0) return failf("reformat 4 failed");
    {
        const char *a[] = {"--yes", "--torn-txn", img};
        if (run_capture(debug_bin, &rc, out, sizeof(out), 3, a) != 0 || rc != 0) {
            return failf("torn-txn should succeed\n%s", out);
        }
        {
            const char *i[] = {img};
            if (run_capture(info_bin, &rc, out, sizeof(out), 1, i) != 0 || rc != 0 ||
                strstr(out, "txn=PENDING") == NULL || strstr(out, "dirty=yes") == NULL) {
                return failf("info should report pending txn dirty=yes\n%s", out);
            }
        }
    }

    if (s64_fs_format_force(img, 4096) != 0) return failf("reformat 5 failed");
    if (get_layout_blocks(img, &commit_a, &commit_b, &txn_block) != 0) return failf("layout read 2 failed");
    {
        char blkarg[32];
        snprintf(blkarg, sizeof(blkarg), "%" PRIu64, commit_a);
        const char *a[] = {"--yes", "--flip-crc", blkarg, "--torn-txn", img};
        if (run_capture(debug_bin, &rc, out, sizeof(out), 5, a) != 0 || rc != 0) {
            return failf("combined mutators should succeed\n%s", out);
        }
        if (strstr(out, "applied: flip-crc") == NULL || strstr(out, "applied: torn-txn") == NULL) {
            return failf("combined output missing applied lines\n%s", out);
        }
    }

    unlink(img);
    printf("slim64fs_debug_test: ok\n");
    return 0;
}
