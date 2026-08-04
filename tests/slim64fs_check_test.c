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

static int run_check_capture(const char *bin, const char *arg1, const char *arg2,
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

        if (arg1 && arg2) {
            execl(bin, bin, arg1, arg2, (char *)NULL);
        } else if (arg1) {
            execl(bin, bin, arg1, (char *)NULL);
        } else {
            execl(bin, bin, (char *)NULL);
        }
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

static int read_super(int fd, s64_super *sb) {
    uint8_t disk[S64_DISK_SUPER_SIZE];
    if (pread(fd, disk, sizeof(disk), 0) != (ssize_t)sizeof(disk)) return -1;
    return s64_super_decode(sb, disk);
}

static int write_super(int fd, const s64_super *sb_in) {
    s64_super sb = *sb_in;
    sb.sb_crc32c = 0;
    uint8_t disk[S64_DISK_SUPER_SIZE];
    s64_super_encode(disk, &sb);
    sb.sb_crc32c = s64_crc32c(0, disk, S64_DISK_SUPER_SIZE);
    s64_super_encode(disk, &sb);
    if (pwrite(fd, disk, sizeof(disk), 0) != (ssize_t)sizeof(disk)) return -1;
    return 0;
}

static int mutate_warning_only(const char *img) {
    int fd = open(img, O_RDWR);
    if (fd < 0) return -1;
    s64_super sb;
    if (read_super(fd, &sb) != 0) {
        close(fd);
        return -1;
    }
    s64_le64_put(sb.reserved + 0, 0); /* force legacy single-slot warning */
    int rc = write_super(fd, &sb);
    close(fd);
    return rc;
}

static int mutate_bad_commit_crc(const char *img) {
    int fd = open(img, O_RDWR);
    if (fd < 0) return -1;
    s64_super sb;
    if (read_super(fd, &sb) != 0) {
        close(fd);
        return -1;
    }
    uint64_t block_a = sb.inode_table_start + sb.inode_table_blocks;
    uint8_t blk[S64_BLOCK_SIZE];
    if (pread(fd, blk, sizeof(blk), (off_t)(block_a * (uint64_t)S64_BLOCK_SIZE)) != (ssize_t)sizeof(blk)) {
        close(fd);
        return -1;
    }
    s64_commit c;
    if (s64_commit_decode(&c, blk) != 0) {
        close(fd);
        return -1;
    }
    c.commit_crc32c ^= 0x1u;
    memset(blk, 0, sizeof(blk));
    s64_commit_encode(blk, &c);
    if (pwrite(fd, blk, sizeof(blk), (off_t)(block_a * (uint64_t)S64_BLOCK_SIZE)) != (ssize_t)sizeof(blk)) {
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

static int mutate_bad_dirent(const char *img) {
    int fd = open(img, O_RDWR);
    if (fd < 0) return -1;
    s64_super sb;
    if (read_super(fd, &sb) != 0) {
        close(fd);
        return -1;
    }
    uint64_t root_ino = sb.root_ino;
    uint64_t inode_idx = root_ino - 1u;
    uint64_t inode_block = sb.inode_table_start + (inode_idx / S64_INODES_PER_BLOCK);
    uint64_t inode_off = (inode_idx % S64_INODES_PER_BLOCK) * S64_INODE_SIZE;
    uint8_t inode_blk[S64_BLOCK_SIZE];
    if (pread(fd, inode_blk, sizeof(inode_blk),
              (off_t)(inode_block * (uint64_t)S64_BLOCK_SIZE)) != (ssize_t)sizeof(inode_blk)) {
        close(fd);
        return -1;
    }
    s64_disk_inode root;
    if (s64_inode_decode(&root, inode_blk + inode_off) != 0) {
        close(fd);
        return -1;
    }
    root.first_block = sb.total_blocks - 1u;
    root.size = (uint64_t)S64_BLOCK_DATA_SIZE * 2u;
    s64_inode_encode(inode_blk + inode_off, &root);
    if (pwrite(fd, inode_blk, sizeof(inode_blk),
               (off_t)(inode_block * (uint64_t)S64_BLOCK_SIZE)) != (ssize_t)sizeof(inode_blk)) {
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

static int mutate_orphan_inode(const char *img) {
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

int main(void) {
    const char *bin = getenv("SLIM64_CHECK_BIN");
    if (!bin || !*bin) bin = "/tmp/slim64fs-phase9/slim64fs-check";

    char img[256];
    char out[32768];
    int rc = 0;

    snprintf(img, sizeof(img), "/tmp/slim64fs_check_test_%lu.img", (unsigned long)getpid());

    if (s64_fs_format_force(img, 4096) != 0) return failf("format clean image failed");
    if (run_check_capture(bin, img, NULL, &rc, out, sizeof(out)) != 0 || rc != 0) {
        return failf("clean image expected exit 0, got %d\n%s", rc, out);
    }

    if (s64_fs_format_force(img, 4096) != 0 || mutate_warning_only(img) != 0) {
        return failf("warning fixture setup failed");
    }
    if (run_check_capture(bin, img, NULL, &rc, out, sizeof(out)) != 0 || rc != 1) {
        return failf("warning-only expected exit 1, got %d\n%s", rc, out);
    }

    if (s64_fs_format_force(img, 4096) != 0 || mutate_bad_dirent(img) != 0) {
        return failf("corrupt fixture setup failed");
    }
    if (run_check_capture(bin, img, NULL, &rc, out, sizeof(out)) != 0 || rc != 2) {
        return failf("corrupt-only expected exit 2, got %d\n%s", rc, out);
    }

    if (strstr(out, "ino=") == NULL || strstr(out, "blk=") == NULL) {
        return failf("corrupt output missing inode/block attribution\n%s", out);
    }

    if (s64_fs_format_force(img, 4096) != 0 || mutate_bad_dirent(img) != 0 || mutate_orphan_inode(img) != 0) {
        return failf("corrupt+unreachable fixture setup failed");
    }
    if (run_check_capture(bin, img, NULL, &rc, out, sizeof(out)) != 0 || rc != 3) {
        return failf("corrupt+unreachable expected exit 3, got %d\n%s", rc, out);
    }
    if (strstr(out, "[CORRUPT") == NULL || strstr(out, "[UNREACHABLE") == NULL) {
        return failf("corrupt+unreachable fixture must emit both classes in one run\n%s", out);
    }

    if (run_check_capture(bin, "/does/not/exist.img", NULL, &rc, out, sizeof(out)) != 0 || rc != 4) {
        return failf("missing file expected exit 4, got %d\n%s", rc, out);
    }

    if (s64_fs_format_force(img, 4096) != 0) return failf("verify clean setup failed");
    if (run_check_capture(bin, "--verify", img, &rc, out, sizeof(out)) != 0 || rc != 0) {
        return failf("--verify clean expected exit 0, got %d\n%s", rc, out);
    }

    if (s64_fs_format_force(img, 4096) != 0 || mutate_bad_commit_crc(img) != 0) {
        return failf("verify bad-commit setup failed");
    }
    if (run_check_capture(bin, "--verify", img, &rc, out, sizeof(out)) != 0 || rc != 2) {
        return failf("--verify bad commit CRC expected exit 2, got %d\n%s", rc, out);
    }

    unlink(img);
    printf("slim64fs_check_test: ok\n");
    return 0;
}
