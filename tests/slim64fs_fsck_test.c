#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "s64_crc32c.h"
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

static int run_capture(const char *bin, const char *arg1, const char *arg2,
                       int *exit_out, char *buf, size_t cap) {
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

        if (arg1 && arg2) execl(bin, bin, arg1, arg2, (char *)NULL);
        else if (arg1) execl(bin, bin, arg1, (char *)NULL);
        else execl(bin, bin, (char *)NULL);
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
    if (WIFEXITED(status)) *exit_out = WEXITSTATUS(status);
    else *exit_out = 255;
    return 0;
}

static int set_bitmap_bit(const char *img, uint64_t blockno) {
    s64_fs fs;
    if (s64_fs_open(&fs, img) != 0) return -1;

    size_t bitmap_len = (size_t)fs.sb.bitmap_blocks * S64_BLOCK_SIZE;
    uint8_t *bitmap = (uint8_t *)malloc(bitmap_len);
    if (!bitmap) {
        s64_fs_close(&fs);
        return -1;
    }
    off_t off = (off_t)(fs.sb.bitmap_start * (uint64_t)S64_BLOCK_SIZE);
    if (pread(fs.fd, bitmap, bitmap_len, off) != (ssize_t)bitmap_len) {
        free(bitmap);
        s64_fs_close(&fs);
        return -1;
    }
    bitmap[blockno / 8u] |= (uint8_t)(1u << (blockno % 8u));
    if (pwrite(fs.fd, bitmap, bitmap_len, off) != (ssize_t)bitmap_len) {
        free(bitmap);
        s64_fs_close(&fs);
        return -1;
    }
    free(bitmap);
    s64_fs_close(&fs);
    return 0;
}

static int make_orphan_inode(const char *img) {
    s64_fs fs;
    if (s64_fs_open(&fs, img) != 0) return -1;

    s64_disk_inode din;
    memset(&din, 0, sizeof(din));
    din.mode = (uint16_t)S_IFREG;
    din.links = 1;
    din.uid = 0;
    din.gid = 0;
    din.size = 0;
    din.first_block = 0;

    int rc = s64_fs_write_inode(&fs, 2, &din);
    s64_fs_close(&fs);
    return rc;
}

static int parse_counts(const char *out, size_t *b, size_t *o, size_t *d, size_t *t) {
    const char *k = strstr(out, "repair_counts:");
    if (!k) return -1;
    if (sscanf(k, "repair_counts: bitmap=%zu orphan=%zu dirlog_tail=%zu total=%zu", b, o, d, t) != 4) {
        return -1;
    }
    return 0;
}

static int parse_kinds(const char *out, int *kinds, size_t cap, size_t *n_out) {
    size_t n = 0;
    const char *p = out;
    while ((p = strstr(p, "repair[")) != NULL) {
        const char *k = strstr(p, "kind=");
        if (!k) break;
        k += 5;
        if (n >= cap) return -1;
        if (strncmp(k, "REPAIR_BITMAP_LEAK", 18) == 0) {
            kinds[n++] = 1;
        } else if (strncmp(k, "REPAIR_ORPHAN", 13) == 0) {
            kinds[n++] = 2;
        } else if (strncmp(k, "REPAIR_DIRLOG_TAIL", 18) == 0) {
            kinds[n++] = 3;
        } else {
            return -1;
        }
        p = k;
    }
    *n_out = n;
    return 0;
}

int main(void) {
    const char *bin = getenv("SLIM64_FSCK_BIN");
    if (!bin || !*bin) bin = "/tmp/slim64fs-phase9/slim64fs-fsck";

    char img[256];
    char out1[32768];
    char out2[32768];
    int rc = 0;

    snprintf(img, sizeof(img), "/tmp/slim64fs_fsck_test_%lu.img", (unsigned long)getpid());
    unlink(img);

    if (s64_fs_format(img, 4096) != 0) return failf("format clean image failed");
    if (run_capture(bin, img, "--dry-run", &rc, out1, sizeof(out1)) != 0 || rc != 0) {
        return failf("clean --dry-run expected exit 0, got %d\n%s", rc, out1);
    }
    if (run_capture(bin, img, "--repair", &rc, out1, sizeof(out1)) != 0 || rc != 0) {
        return failf("clean --repair expected exit 0, got %d\n%s", rc, out1);
    }

    /* Deliberate in-place reformat (plain call now refuses with EEXIST). */
    if (s64_fs_format_force(img, 4096) != 0) return failf("format parity fixture failed");
    if (make_orphan_inode(img) != 0) return failf("make orphan fixture failed");
    if (set_bitmap_bit(img, 3000) != 0) return failf("set bitmap leak fixture failed");

    if (run_capture(bin, img, "--dry-run", &rc, out1, sizeof(out1)) != 0) {
        return failf("dry-run parity execution failed");
    }
    if (run_capture(bin, img, "--repair", &rc, out2, sizeof(out2)) != 0) {
        return failf("repair parity execution failed");
    }
    /* The orphan prevents loading the writable VFS. Check the child status
     * too, since a leak checker can override it after the report is printed. */
    if (rc != 4 || !strstr(out2, "failed to open writable filesystem context")) {
        return failf("expected writable context failure, got %d\n%s", rc, out2);
    }

    size_t b1 = 0, o1 = 0, d1 = 0, t1 = 0;
    size_t b2 = 0, o2 = 0, d2 = 0, t2 = 0;
    int k1[256], k2[256];
    size_t nk1 = 0, nk2 = 0;
    if (parse_counts(out1, &b1, &o1, &d1, &t1) != 0) {
        return failf("dry-run output missing repair_counts\n%s", out1);
    }
    if (parse_counts(out2, &b2, &o2, &d2, &t2) != 0) {
        return failf("repair output missing repair_counts\n%s", out2);
    }

    if (b1 != b2 || o1 != o2 || d1 != d2 || t1 != t2) {
        return failf("dry-run vs repair parity mismatch: dry=(%zu,%zu,%zu,%zu) repair=(%zu,%zu,%zu,%zu)",
                     b1, o1, d1, t1, b2, o2, d2, t2);
    }

    if (parse_kinds(out1, k1, sizeof(k1) / sizeof(k1[0]), &nk1) != 0 ||
        parse_kinds(out2, k2, sizeof(k2) / sizeof(k2[0]), &nk2) != 0) {
        return failf("failed to parse repair[] kinds");
    }
    if (nk1 != nk2) {
        return failf("dry-run vs repair repair[] length mismatch: %zu vs %zu", nk1, nk2);
    }
    for (size_t i = 0; i < nk1; ++i) {
        if (k1[i] != k2[i]) {
            return failf("dry-run vs repair repair[] ordering mismatch at index %zu: %d vs %d",
                         i, k1[i], k2[i]);
        }
    }

    unlink(img);
    printf("slim64fs_fsck_test: ok\n");
    return 0;
}
