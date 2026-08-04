#include <stdarg.h>
#include <stdbool.h>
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

static int run_capture(const char *bin, int argc, const char **args,
                       int *rc_out, char *buf, size_t cap) {
    char *argv[64];
    if ((size_t)argc + 2 > sizeof(argv) / sizeof(argv[0])) return -1;
    argv[0] = (char *)bin;
    for (int i = 0; i < argc; ++i) argv[i + 1] = (char *)args[i];
    argv[argc + 1] = NULL;

    int pipefd[2];
    if (pipe(pipefd) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) return -1;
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
    *rc_out = WIFEXITED(status) ? WEXITSTATUS(status) : 255;
    return 0;
}

int main(void) {
    const char *bench_bin = getenv("SLIM64_BENCH_BIN");
    if (!bench_bin || !*bench_bin) bench_bin = "/tmp/slim64fs-phase9/slim64fs-bench";

    char out[131072];
    int rc = 0;

    {
        const char *a[] = {"--help"};
        if (run_capture(bench_bin, 1, a, &rc, out, sizeof(out)) != 0 || rc != 0 ||
            strstr(out, "Usage: slim64fs_bench") == NULL) {
            return failf("--help failed\n%s", out);
        }
    }

    {
        if (run_capture(bench_bin, 0, NULL, &rc, out, sizeof(out)) != 0 || rc != 1) {
            return failf("missing mountpoint should exit 1\n%s", out);
        }
    }

    {
        const char *a[] = {"/dev/null"};
        if (run_capture(bench_bin, 1, a, &rc, out, sizeof(out)) != 0 || rc != 1) {
            return failf("non-directory mountpoint should exit 1\n%s", out);
        }
    }

    {
        const char *a[] = {"--jay-count", "0", "/tmp"};
        if (run_capture(bench_bin, 3, a, &rc, out, sizeof(out)) != 0 || rc != 1) {
            return failf("--jay-count 0 should exit 1\n%s", out);
        }
    }

    {
        const char *a[] = {"--jay-size", "1m", "/tmp"};
        if (run_capture(bench_bin, 3, a, &rc, out, sizeof(out)) != 0 || rc != 1) {
            return failf("lowercase suffix should exit 1\n%s", out);
        }
    }

    {
        const char *a[] = {
            "--jay", "--jay-count", "2", "--jay-size", "4K", "--chris-seconds", "1", "/tmp"
        };
        if (run_capture(bench_bin, 8, a, &rc, out, sizeof(out)) != 0 || rc != 0 ||
            strstr(out, "=== JAY WORKLOAD ===") == NULL ||
            strstr(out, "directory_size_delta") == NULL) {
            return failf("jay-only run failed\n%s", out);
        }
    }

    {
        const char *a[] = {
            "--chris", "--chris-seconds", "1", "--chris-chunk", "4K", "--chris-fsync-every", "0", "/tmp"
        };
        if (run_capture(bench_bin, 8, a, &rc, out, sizeof(out)) != 0 || rc != 0 ||
            strstr(out, "=== CHRIS WORKLOAD ===") == NULL ||
            strstr(out, "p99_fsync_ms:         N/A") == NULL) {
            return failf("chris-only run failed\n%s", out);
        }
    }

    {
        const char *a[] = {
            "--jay-count", "1", "--jay-size", "4K", "--chris-seconds", "1", "--chris-chunk", "4K", "/tmp"
        };
        if (run_capture(bench_bin, 9, a, &rc, out, sizeof(out)) != 0 || rc != 0) {
            return failf("combined default run failed\n%s", out);
        }
        const char *jay = strstr(out, "=== JAY WORKLOAD ===");
        const char *chris = strstr(out, "=== CHRIS WORKLOAD ===");
        if (!jay || !chris || jay > chris) {
            return failf("combined run should print jay then chris\n%s", out);
        }
    }

    {
        const char *a[] = {"--profile", "full", "--help"};
        if (run_capture(bench_bin, 3, a, &rc, out, sizeof(out)) != 0 || rc != 0 ||
            strstr(out, "canonical Jay/Chris baseline") == NULL) {
            return failf("profile full parse/help failed\n%s", out);
        }
    }

    {
        const char *a[] = {
            "--jay", "--jay-count", "1", "--jay-size", "4K", "--csv", "/tmp"
        };
        if (run_capture(bench_bin, 7, a, &rc, out, sizeof(out)) != 0 || rc != 0 ||
            strstr(out, "workload,metric,value,unit,threshold,verdict") == NULL) {
            return failf("csv header missing\n%s", out);
        }
    }

    puts("slim64fs_bench_test: ok");
    return 0;
}
