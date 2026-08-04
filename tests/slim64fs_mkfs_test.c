#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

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
    if (WIFEXITED(status)) {
        *exit_out = WEXITSTATUS(status);
    } else {
        *exit_out = 255;
    }
    return 0;
}

static int run_mkfs(const char *bin, int *rc, char *out, size_t outcap,
                    int argc, char **args) {
    char *argv[32];
    if (argc + 2 > (int)(sizeof(argv) / sizeof(argv[0]))) return -1;
    argv[0] = (char *)bin;
    for (int i = 0; i < argc; ++i) argv[i + 1] = args[i];
    argv[argc + 1] = NULL;
    return run_capture_argv(bin, argv, rc, out, outcap);
}

static int run_single(const char *bin, const char *arg1, const char *arg2,
                      int *rc, char *out, size_t outcap) {
    char *argv[4];
    argv[0] = (char *)bin;
    argv[1] = (char *)arg1;
    argv[2] = (char *)arg2;
    argv[3] = NULL;
    return run_capture_argv(bin, argv, rc, out, outcap);
}

static int file_exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0;
}

int main(void) {
    const char *mkfs_bin = getenv("SLIM64_MKFS_BIN");
    if (!mkfs_bin || !*mkfs_bin) mkfs_bin = "/tmp/slim64fs-phase9/slim64fs-mkfs";
    const char *mkfs_compat = getenv("SLIM64_MKFS_COMPAT_BIN");
    if (!mkfs_compat || !*mkfs_compat) mkfs_compat = "/tmp/slim64fs-phase9/mkfs.slim64fs";
    const char *check_bin = getenv("SLIM64_CHECK_BIN");
    if (!check_bin || !*check_bin) check_bin = "/tmp/slim64fs-phase9/slim64fs-check";
    const char *info_bin = getenv("SLIM64_INFO_BIN");
    if (!info_bin || !*info_bin) info_bin = "/tmp/slim64fs-phase9/slim64fs-info";

    char out[65536];
    int rc = 0;

    char img[256];
    snprintf(img, sizeof(img), "/tmp/slim64fs_mkfs_test_%lu.img", (unsigned long)getpid());
    unlink(img);

    /* 1. Missing target */
    {
        char *args[] = { "--size", "64M" };
        if (run_mkfs(mkfs_bin, &rc, out, sizeof(out), 2, args) != 0 || rc != 1) {
            return failf("missing target expected exit 1, got %d\\n%s", rc, out);
        }
    }

    /* 2. Bad size formats */
    {
        char *args1[] = { "--size", "0M", img };
        if (run_mkfs(mkfs_bin, &rc, out, sizeof(out), 3, args1) != 0 || rc != 1) {
            return failf("size 0M expected exit 1, got %d", rc);
        }
        char *args2[] = { "--size", "abc", img };
        if (run_mkfs(mkfs_bin, &rc, out, sizeof(out), 3, args2) != 0 || rc != 1) {
            return failf("size abc expected exit 1, got %d", rc);
        }
        char *args3[] = { "--size", "-1G", img };
        if (run_mkfs(mkfs_bin, &rc, out, sizeof(out), 3, args3) != 0 || rc != 1) {
            return failf("size -1G expected exit 1, got %d", rc);
        }
        char *args4[] = { "--size", "18446744073709551615G", img };
        if (run_mkfs(mkfs_bin, &rc, out, sizeof(out), 3, args4) != 0 || rc != 1) {
            return failf("size overflow expected exit 1, got %d", rc);
        }
    }

    /* 3. Unknown flag */
    {
        char *args[] = { "--wat", img };
        if (run_mkfs(mkfs_bin, &rc, out, sizeof(out), 2, args) != 0 || rc != 1) {
            return failf("unknown flag expected exit 1, got %d", rc);
        }
    }

    /* 4. --label missing value */
    {
        char *args[] = { "--label", img };
        if (run_mkfs(mkfs_bin, &rc, out, sizeof(out), 2, args) != 0 || rc != 1) {
            return failf("--label missing value expected exit 1, got %d", rc);
        }
    }

    /* 5. Existing non-empty file no --force => exit 3 */
    {
        FILE *f = fopen(img, "wb");
        if (!f) return failf("fopen fixture: %s", strerror(errno));
        fputc('x', f);
        fclose(f);
        char *args[] = { "--size", "64M", img };
        if (run_mkfs(mkfs_bin, &rc, out, sizeof(out), 3, args) != 0 || rc != 3) {
            return failf("overwrite refusal expected exit 3, got %d\\n%s", rc, out);
        }
    }

    /* 6. Existing non-empty file + --force => exit 0 */
    {
        char *args[] = { "--size", "64M", "--force", img };
        if (run_mkfs(mkfs_bin, &rc, out, sizeof(out), 4, args) != 0 || rc != 0) {
            return failf("forced overwrite expected exit 0, got %d\\n%s", rc, out);
        }
    }

    /* 7. New file + --size => exit 0 */
    {
        unlink(img);
        char *args[] = { "--size", "64M", img };
        if (run_mkfs(mkfs_bin, &rc, out, sizeof(out), 3, args) != 0 || rc != 0) {
            return failf("new file format expected exit 0, got %d\\n%s", rc, out);
        }
    }

    /* 8. --dry-run new path: no create, exit 0 */
    {
        unlink(img);
        char *args[] = { "--dry-run", "--size", "64M", img };
        if (run_mkfs(mkfs_bin, &rc, out, sizeof(out), 4, args) != 0 || rc != 0) {
            return failf("dry-run new expected exit 0, got %d\\n%s", rc, out);
        }
        if (file_exists(img)) {
            return failf("dry-run must not create file");
        }
        if (strstr(out, "dry-run: no files written") == NULL) {
            return failf("dry-run output missing marker\\n%s", out);
        }
    }

    /* 9. dry-run existing non-empty no force => still 0 + would_refuse */
    {
        FILE *f = fopen(img, "wb");
        if (!f) return failf("fopen fixture2: %s", strerror(errno));
        fputc('x', f);
        fclose(f);
        char *args[] = { "--dry-run", "--size", "64M", img };
        if (run_mkfs(mkfs_bin, &rc, out, sizeof(out), 4, args) != 0 || rc != 0) {
            return failf("dry-run refusal info expected exit 0, got %d\\n%s", rc, out);
        }
        if (strstr(out, "would_refuse_without_force=yes") == NULL) {
            return failf("dry-run refusal indicator missing\\n%s", out);
        }
    }

    /* 10. dry-run + label => warning + layout */
    {
        char *args[] = { "--dry-run", "--size", "64M", "--label", "camA", img };
        if (run_mkfs(mkfs_bin, &rc, out, sizeof(out), 6, args) != 0 || rc != 0) {
            return failf("dry-run label expected exit 0, got %d\\n%s", rc, out);
        }
        if (strstr(out, "label persistence is deferred") == NULL) {
            return failf("label warning missing\\n%s", out);
        }
    }

    /* 11/12. Output contains required fields and consistency anchors */
    {
        char *args[] = { "--size", "64M", "--force", img };
        if (run_mkfs(mkfs_bin, &rc, out, sizeof(out), 4, args) != 0 || rc != 0) {
            return failf("layout print run expected exit 0, got %d\\n%s", rc, out);
        }
        if (!strstr(out, "formatted:") ||
            !strstr(out, "total blocks:") ||
            !strstr(out, "inode count:") ||
            !strstr(out, "alloc start:") ||
            !strstr(out, "commit slots:") ||
            !strstr(out, "txn block:") ||
            !strstr(out, "shadow region:")) {
            return failf("layout output missing required fields\\n%s", out);
        }
    }

    /* 13. Interop: fresh image -> check --verify CLEAN/0 */
    {
        char *args[] = { "--size", "64M", "--force", img };
        if (run_mkfs(mkfs_bin, &rc, out, sizeof(out), 4, args) != 0 || rc != 0) {
            return failf("interop mkfs failed %d\\n%s", rc, out);
        }
        if (run_single(check_bin, "--verify", img, &rc, out, sizeof(out)) != 0 || rc != 0) {
            return failf("check --verify expected exit 0, got %d\\n%s", rc, out);
        }
        if (strstr(out, "health: CLEAN") == NULL) {
            return failf("check output missing CLEAN\\n%s", out);
        }
    }

    /* 14. Interop: fresh image -> slim64fs-info CLEAN/0 */
    {
        if (run_single(info_bin, img, NULL, &rc, out, sizeof(out)) != 0 || rc != 0) {
            return failf("slim64fs-info expected exit 0, got %d\\n%s", rc, out);
        }
        if (strstr(out, "health=CLEAN") == NULL) {
            return failf("info output missing health=CLEAN\\n%s", out);
        }
    }

    /* 15. Compatibility binary behaves identically */
    {
        char *args[] = { "--size", "64M", "--force", img };
        if (run_mkfs(mkfs_compat, &rc, out, sizeof(out), 4, args) != 0 || rc != 0) {
            return failf("compat binary expected exit 0, got %d\\n%s", rc, out);
        }
        if (strstr(out, "formatted:") == NULL) {
            return failf("compat output missing formatted line\\n%s", out);
        }
    }

    unlink(img);
    printf("slim64fs_mkfs_test: ok\n");
    return 0;
}
