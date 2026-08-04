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

#include "s64_crc32c.h"
#include "s64_disk.h"
#include "s64_fs.h"

#define S64_DIRLOG_BLOCK_HDR_SIZE 16u
#define S64_DIRLOG_REC_HDR_SIZE 44u

static int failf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    return 1;
}

static int run_capture3(const char *bin, const char *a1, const char *a2, const char *a3,
                        int *exit_out, char *buf, size_t cap) {
    int pipefd[2];
    if (pipe(pipefd) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]); close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[0]); close(pipefd[1]);
        if (a1 && a2 && a3) execl(bin, bin, a1, a2, a3, (char *)NULL);
        if (a1 && a2) execl(bin, bin, a1, a2, (char *)NULL);
        if (a1) execl(bin, bin, a1, (char *)NULL);
        execl(bin, bin, (char *)NULL);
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

static int setup_bad_magic_dirlog(const char *img, uint64_t dir_ino) {
    s64_fs fs;
    if (s64_fs_open(&fs, img) != 0) return -1;

    s64_disk_inode dir;
    memset(&dir, 0, sizeof(dir));
    if (s64_fs_read_inode(&fs, dir_ino, &dir) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    dir.mode = (uint16_t)S_IFDIR;
    dir.links = 2;
    dir.size = 0;
    dir.first_block = 0;

    uint64_t dirlog_block = 0;
    if (s64_fs_alloc_block(&fs, &dirlog_block) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    s64_le64_put(dir.reserved + 0, dirlog_block);
    if (s64_fs_write_inode(&fs, dir_ino, &dir) != 0) {
        s64_fs_close(&fs);
        return -1;
    }

    uint8_t dblk[S64_BLOCK_DATA_SIZE] = {0};
    /* next=0, used has one minimal record area */
    s64_le64_put(dblk + 0, 0);
    s64_le16_put(dblk + 8, (uint16_t)S64_DIRLOG_REC_HDR_SIZE);
    s64_le64_put(dblk + S64_DIRLOG_BLOCK_HDR_SIZE + 0, 0x1111111111111111ULL); /* bad magic */
    if (s64_fs_write_data_block(&fs, dirlog_block, dblk, S64_DIRLOG_BLOCK_HDR_SIZE + S64_DIRLOG_REC_HDR_SIZE) != 0) {
        s64_fs_close(&fs);
        return -1;
    }

    if (s64_fs_checkpoint(&fs) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    s64_fs_close(&fs);
    return 0;
}

int main(void) {
    const char *bin = getenv("SLIM64_DUMP_BIN");
    if (!bin || !*bin) bin = "/tmp/slim64fs-phase9/slim64fs-dump";

    char img[256];
    char ino_arg[32];
    char out[65536];
    int rc = 0;
    uint64_t dir_ino = 1;
    snprintf(img, sizeof(img), "/tmp/slim64fs_dump_test_%lu.img", (unsigned long)getpid());

    if (s64_fs_format_force(img, 4096) != 0) return failf("format failed");

    if (run_capture3(bin, "--superblock", img, NULL, &rc, out, sizeof(out)) != 0 || rc != 0) {
        return failf("--superblock failed rc=%d\n%s", rc, out);
    }
    if (!strstr(out, "[superblock]")) return failf("missing superblock section\n%s", out);

    if (run_capture3(bin, "--all", img, NULL, &rc, out, sizeof(out)) != 0 || rc != 0) {
        return failf("--all failed rc=%d\n%s", rc, out);
    }
    if (!strstr(out, "[superblock]") || !strstr(out, "[commits]") || !strstr(out, "[txn]") ||
        !strstr(out, "[inodes]") || !strstr(out, "[bitmap]")) {
        return failf("--all missing required sections\n%s", out);
    }
    if (strstr(out, "[dirlog]") || strstr(out, "[extents]") || strstr(out, "[block]") || strstr(out, "[bitmap-full]")) {
        return failf("--all includes excluded sections\n%s", out);
    }

    if (run_capture3(bin, "--block", "1", img, &rc, out, sizeof(out)) != 0 || rc != 0) {
        return failf("--block failed rc=%d\n%s", rc, out);
    }
    if (!strstr(out, "[block]") || !strstr(out, "raw_crc32c=")) return failf("--block missing raw output\n%s", out);

    if (setup_bad_magic_dirlog(img, dir_ino) != 0) return failf("bad dirlog fixture setup failed");
    snprintf(ino_arg, sizeof(ino_arg), "%" PRIu64, dir_ino);
    if (run_capture3(bin, "--dirlog", ino_arg, img, &rc, out, sizeof(out)) != 0 || rc != 0) {
        return failf("--dirlog failed rc=%d\n%s", rc, out);
    }
    if (!strstr(out, "bad record magic")) {
        return failf("--dirlog bad magic not detected\n%s", out);
    }

    if (run_capture3(bin, "--bogus", img, NULL, &rc, out, sizeof(out)) != 0 || rc == 0) {
        return failf("bad args expected nonzero\n%s", out);
    }

    unlink(img);
    printf("slim64fs_dump_test: ok\n");
    return 0;
}
