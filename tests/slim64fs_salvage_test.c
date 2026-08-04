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

#include "s64_disk.h"
#include "s64_extent_map.h"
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
        close(pipefd[0]); close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[0]); close(pipefd[1]);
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

static int write_regular_inode(const char *img, uint64_t ino, const uint8_t *data, size_t len,
                               uint64_t *block_out) {
    s64_fs fs;
    if (s64_fs_open(&fs, img) != 0) return -1;

    uint64_t blk = 0;
    if (s64_fs_alloc_block(&fs, &blk) != 0) {
        s64_fs_close(&fs);
        return -1;
    }

    if (s64_fs_write_data_block(&fs, blk, data, len) != 0) {
        s64_fs_close(&fs);
        return -1;
    }

    s64_disk_inode din;
    memset(&din, 0, sizeof(din));
    din.mode = (uint16_t)S_IFREG;
    din.links = 1;
    din.size = (uint64_t)len;
    din.first_block = blk;

    s64_extent_rec rec[1];
    rec[0].start = blk;
    rec[0].len = 1;
    s64_extent_map_encode(&din, rec, 1, 0);

    if (s64_fs_write_inode(&fs, ino, &din) != 0 || s64_fs_checkpoint(&fs) != 0) {
        s64_fs_close(&fs);
        return -1;
    }

    s64_fs_close(&fs);
    if (block_out) *block_out = blk;
    return 0;
}

static int corrupt_inode_extent_decode(const char *img, uint64_t ino) {
    int fd = open(img, O_RDWR);
    if (fd < 0) return -1;

    uint8_t sb_disk[S64_DISK_SUPER_SIZE];
    if (pread(fd, sb_disk, sizeof(sb_disk), 0) != (ssize_t)sizeof(sb_disk)) {
        close(fd);
        return -1;
    }
    s64_super sb;
    if (s64_super_decode(&sb, sb_disk) != 0) {
        close(fd);
        return -1;
    }

    uint64_t idx = ino - 1u;
    uint64_t block = sb.inode_table_start + (idx / S64_INODES_PER_BLOCK);
    uint64_t off = (idx % S64_INODES_PER_BLOCK) * S64_INODE_SIZE;
    uint8_t iblk[S64_BLOCK_SIZE];
    if (pread(fd, iblk, sizeof(iblk), (off_t)(block * (uint64_t)S64_BLOCK_SIZE)) != (ssize_t)sizeof(iblk)) {
        close(fd);
        return -1;
    }

    s64_disk_inode din;
    if (s64_inode_decode(&din, iblk + off) != 0) {
        close(fd);
        return -1;
    }

    s64_le32_put(din.reserved + 0, S64_EXT_INLINE_MAGIC);
    s64_le16_put(din.reserved + 4, S64_EXT_INLINE_VERSION);
    s64_le16_put(din.reserved + 6, 1);
    s64_le64_put(din.reserved + 16, din.first_block);
    s64_le64_put(din.reserved + 24, 0); /* invalid zero length -> decode error */

    s64_inode_encode(iblk + off, &din);
    if (pwrite(fd, iblk, sizeof(iblk), (off_t)(block * (uint64_t)S64_BLOCK_SIZE)) != (ssize_t)sizeof(iblk)) {
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

static int corrupt_data_crc(const char *img, uint64_t blk) {
    int fd = open(img, O_RDWR);
    if (fd < 0) return -1;
    uint8_t raw[S64_BLOCK_SIZE];
    if (pread(fd, raw, sizeof(raw), (off_t)(blk * (uint64_t)S64_BLOCK_SIZE)) != (ssize_t)sizeof(raw)) {
        close(fd);
        return -1;
    }
    s64_data_block_crc_set(raw, s64_data_block_crc_get(raw) ^ 0x1u);
    if (pwrite(fd, raw, sizeof(raw), (off_t)(blk * (uint64_t)S64_BLOCK_SIZE)) != (ssize_t)sizeof(raw)) {
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

static int setup_reachability_fixture(const char *img, uint64_t *reachable_ino_out,
                                      uint64_t *orphan_ino_out, uint64_t *bad_dir_ino_out) {
    s64_fs fs;
    if (s64_fs_open(&fs, img) != 0) return -1;

    s64_disk_inode root;
    if (s64_fs_read_inode(&fs, fs.sb.root_ino, &root) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    if (!S_ISDIR(root.mode) || root.first_block == 0) {
        uint64_t rootblkno = 0;
        if (s64_fs_alloc_block(&fs, &rootblkno) != 0) {
            s64_fs_close(&fs);
            return -1;
        }
        memset(&root, 0, sizeof(root));
        root.mode = (uint16_t)S_IFDIR;
        root.links = 2;
        root.first_block = rootblkno;
    }

    uint8_t rootblk[S64_BLOCK_DATA_SIZE];
    memset(rootblk, 0, sizeof(rootblk));
    size_t off = 0;
    size_t w = 0;
    if (s64_dirent_pack(rootblk + off, sizeof(rootblk) - off, fs.sb.root_ino, 2, ".", &w) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    off += w;
    if (s64_dirent_pack(rootblk + off, sizeof(rootblk) - off, fs.sb.root_ino, 2, "..", &w) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    off += w;

    uint64_t reachable_ino = 2;
    uint64_t bad_dir_ino = 3;
    uint64_t orphan_ino = 4;

    if (s64_dirent_pack(rootblk + off, sizeof(rootblk) - off, reachable_ino, 1, "reachable", &w) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    off += w;
    if (s64_dirent_pack(rootblk + off, sizeof(rootblk) - off, bad_dir_ino, 2, "badsub", &w) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    off += w;

    root.size = (uint64_t)off;
    if (s64_fs_write_data_block(&fs, root.first_block, rootblk, off) != 0 ||
        s64_fs_write_inode(&fs, fs.sb.root_ino, &root) != 0) {
        s64_fs_close(&fs);
        return -1;
    }

    {
        uint8_t data[128];
        memset(data, 'R', sizeof(data));
        uint64_t blk = 0;
        if (s64_fs_alloc_block(&fs, &blk) != 0) {
            s64_fs_close(&fs);
            return -1;
        }
        if (s64_fs_write_data_block(&fs, blk, data, sizeof(data)) != 0) {
            s64_fs_close(&fs);
            return -1;
        }
        s64_disk_inode din;
        memset(&din, 0, sizeof(din));
        din.mode = (uint16_t)S_IFREG;
        din.links = 1;
        din.size = sizeof(data);
        din.first_block = blk;
        s64_extent_rec rec[1];
        rec[0].start = blk;
        rec[0].len = 1;
        s64_extent_map_encode(&din, rec, 1, 0);
        if (s64_fs_write_inode(&fs, reachable_ino, &din) != 0) {
            s64_fs_close(&fs);
            return -1;
        }
    }

    {
        s64_disk_inode bad;
        memset(&bad, 0, sizeof(bad));
        bad.mode = (uint16_t)S_IFDIR;
        bad.links = 2;
        bad.first_block = fs.sb.total_blocks - 1u;
        bad.size = (uint64_t)S64_BLOCK_DATA_SIZE * 2u; /* out of range to force untraversed */
        if (s64_fs_write_inode(&fs, bad_dir_ino, &bad) != 0) {
            s64_fs_close(&fs);
            return -1;
        }
    }

    {
        uint8_t data[96];
        memset(data, 'O', sizeof(data));
        uint64_t blk = 0;
        if (s64_fs_alloc_block(&fs, &blk) != 0) {
            s64_fs_close(&fs);
            return -1;
        }
        if (s64_fs_write_data_block(&fs, blk, data, sizeof(data)) != 0) {
            s64_fs_close(&fs);
            return -1;
        }
        s64_disk_inode din;
        memset(&din, 0, sizeof(din));
        din.mode = (uint16_t)S_IFREG;
        din.links = 1;
        din.size = sizeof(data);
        din.first_block = blk;
        s64_extent_rec rec[1];
        rec[0].start = blk;
        rec[0].len = 1;
        s64_extent_map_encode(&din, rec, 1, 0);
        if (s64_fs_write_inode(&fs, orphan_ino, &din) != 0) {
            s64_fs_close(&fs);
            return -1;
        }
    }

    if (s64_fs_checkpoint(&fs) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    s64_fs_close(&fs);

    *reachable_ino_out = reachable_ino;
    *orphan_ino_out = orphan_ino;
    *bad_dir_ino_out = bad_dir_ino;
    return 0;
}

int main(void) {
    const char *bin = getenv("SLIM64_SALVAGE_BIN");
    if (!bin || !*bin) bin = "/tmp/slim64fs-phase9/slim64fs-salvage";

    char img[256], outdir[256], out[65536], inode_arg[32];
    int rc = 0;
    snprintf(img, sizeof(img), "/tmp/slim64fs_salvage_test_%lu.img", (unsigned long)getpid());
    snprintf(outdir, sizeof(outdir), "/tmp/slim64fs_salvage_out_%lu", (unsigned long)getpid());
    (void)mkdir(outdir, 0755);

    const char *a1[] = {img};
    if (run_capture(bin, &rc, out, sizeof(out), 1, a1) != 0 || rc != 4) {
        return failf("no mode should fail rc=4 got=%d\n%s", rc, out);
    }

    const char *a2[] = {"--orphans", "--all-reachable", img};
    if (run_capture(bin, &rc, out, sizeof(out), 3, a2) != 0 || rc != 4) {
        return failf("double mode should fail rc=4 got=%d\n%s", rc, out);
    }

    if (s64_fs_format_force(img, 4096) != 0) return failf("format failed");
    uint8_t data[64];
    memset(data, 'A', sizeof(data));
    uint64_t blk = 0;
    if (write_regular_inode(img, 2, data, sizeof(data), &blk) != 0) return failf("write inode failed");

    snprintf(inode_arg, sizeof(inode_arg), "2");
    const char *a3[] = {"--inode", inode_arg, img};
    if (run_capture(bin, &rc, out, sizeof(out), 3, a3) != 0 || rc != 4) {
        return failf("wet run missing output-dir should fail rc=4 got=%d\n%s", rc, out);
    }

    const char *a4[] = {"--inode", inode_arg, "--output-dir", outdir, img};
    if (run_capture(bin, &rc, out, sizeof(out), 5, a4) != 0 || rc != 0) {
        return failf("inode export should succeed rc=0 got=%d\n%s", rc, out);
    }
    {
        char pbin[512], pmeta[512];
        struct stat st;
        snprintf(pbin, sizeof(pbin), "%s/ino_2.bin", outdir);
        snprintf(pmeta, sizeof(pmeta), "%s/ino_2.meta", outdir);
        if (stat(pbin, &st) != 0 || (size_t)st.st_size != sizeof(data)) {
            return failf("ino_2.bin missing/wrong size");
        }
        if (stat(pmeta, &st) != 0) return failf("ino_2.meta missing");
    }

    const char *a5[] = {"--inode", "1", "--output-dir", outdir, img};
    if (run_capture(bin, &rc, out, sizeof(out), 5, a5) != 0 || rc != 1) {
        return failf("inode dir should be skipped warning rc=1 got=%d\n%s", rc, out);
    }
    {
        char pbin[512], pmeta[512];
        struct stat st;
        snprintf(pbin, sizeof(pbin), "%s/ino_1.bin", outdir);
        snprintf(pmeta, sizeof(pmeta), "%s/ino_1.meta", outdir);
        if (stat(pbin, &st) == 0) return failf("ino_1.bin should not exist");
        if (stat(pmeta, &st) != 0) return failf("ino_1.meta missing");
    }

    if (corrupt_inode_extent_decode(img, 2) != 0) return failf("corrupt inode extent failed");
    const char *a6[] = {"--inode", "2", "--output-dir", outdir, img};
    if (run_capture(bin, &rc, out, sizeof(out), 5, a6) != 0 || rc != 2) {
        return failf("inode decode error should be corrupt rc=2 got=%d\n%s", rc, out);
    }

    if (s64_fs_format_force(img, 4096) != 0) return failf("reformat failed");
    if (write_regular_inode(img, 3, data, sizeof(data), &blk) != 0) return failf("write inode 3 failed");
    if (corrupt_data_crc(img, blk) != 0) return failf("corrupt crc failed");
    const char *a7[] = {"--inode", "3", "--output-dir", outdir, img};
    if (run_capture(bin, &rc, out, sizeof(out), 5, a7) != 0 || rc != 1) {
        return failf("partial crc stop should warn rc=1 got=%d\n%s", rc, out);
    }

    const char *a8[] = {"--inode", "3", "--dry-run", img};
    if (run_capture(bin, &rc, out, sizeof(out), 4, a8) != 0 || rc != 0) {
        return failf("dry run should be clean rc=0 got=%d\n%s", rc, out);
    }
    if (strstr(out, "dry-run: no files written") == NULL) {
        return failf("dry-run output missing marker\n%s", out);
    }

    /* no-overwrite by default */
    if (s64_fs_format_force(img, 4096) != 0) return failf("reformat 2 failed");
    if (write_regular_inode(img, 4, data, sizeof(data), &blk) != 0) return failf("write inode 4 failed");
    {
        char pbin[512];
        int fd;
        snprintf(pbin, sizeof(pbin), "%s/ino_4.bin", outdir);
        fd = open(pbin, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        if (fd >= 0) close(fd);
    }
    const char *a9[] = {"--inode", "4", "--output-dir", outdir, img};
    if (run_capture(bin, &rc, out, sizeof(out), 5, a9) != 0 || rc != 1) {
        return failf("existing output should refuse overwrite warning rc=1 got=%d\n%s", rc, out);
    }

    /* reachability scanner coverage: --orphans/--all-reachable/bad-dir tolerance/uncertainty */
    if (s64_fs_format_force(img, 4096) != 0) return failf("reformat 3 failed");
    uint64_t reachable_ino = 0, orphan_ino = 0, bad_dir_ino = 0;
    if (setup_reachability_fixture(img, &reachable_ino, &orphan_ino, &bad_dir_ino) != 0) {
        return failf("reachability fixture setup failed");
    }
    {
        char outdir2[256];
        char s_reach[32], s_orphan[32], s_bad[32];
        struct stat st;
        snprintf(outdir2, sizeof(outdir2), "/tmp/slim64fs_salvage_out2_%lu", (unsigned long)getpid());
        (void)mkdir(outdir2, 0755);
        snprintf(s_reach, sizeof(s_reach), "%" PRIu64, reachable_ino);
        snprintf(s_orphan, sizeof(s_orphan), "%" PRIu64, orphan_ino);
        snprintf(s_bad, sizeof(s_bad), "%" PRIu64, bad_dir_ino);

        const char *o1[] = {"--orphans", "--output-dir", outdir2, img};
        if (run_capture(bin, &rc, out, sizeof(out), 4, o1) != 0 || rc != 1) {
            return failf("--orphans should complete with warning rc=1 got=%d\n%s", rc, out);
        }
        {
            char p_orphan[512], p_reach[512];
            snprintf(p_orphan, sizeof(p_orphan), "%s/ino_%s.bin", outdir2, s_orphan);
            snprintf(p_reach, sizeof(p_reach), "%s/ino_%s.bin", outdir2, s_reach);
            if (stat(p_orphan, &st) != 0) return failf("--orphans must export orphan regular");
            if (stat(p_reach, &st) == 0) return failf("--orphans must exclude reachable regular");
        }
    }
    {
        char outdir3[256];
        char s_reach[32], s_bad[32];
        struct stat st;
        snprintf(outdir3, sizeof(outdir3), "/tmp/slim64fs_salvage_out3_%lu", (unsigned long)getpid());
        (void)mkdir(outdir3, 0755);
        snprintf(s_reach, sizeof(s_reach), "%" PRIu64, reachable_ino);
        snprintf(s_bad, sizeof(s_bad), "%" PRIu64, bad_dir_ino);

        const char *o2[] = {"--all-reachable", "--output-dir", outdir3, img};
        if (run_capture(bin, &rc, out, sizeof(out), 4, o2) != 0 || rc != 1) {
            return failf("--all-reachable should complete with warning rc=1 got=%d\n%s", rc, out);
        }
        {
            char p_reach[512], p_bad_bin[512], p_bad_meta[512], p_reach_meta[512];
            FILE *fp;
            char meta[1024];
            size_t n;
            snprintf(p_reach, sizeof(p_reach), "%s/ino_%s.bin", outdir3, s_reach);
            snprintf(p_bad_bin, sizeof(p_bad_bin), "%s/ino_%s.bin", outdir3, s_bad);
            snprintf(p_bad_meta, sizeof(p_bad_meta), "%s/ino_%s.meta", outdir3, s_bad);
            snprintf(p_reach_meta, sizeof(p_reach_meta), "%s/ino_%s.meta", outdir3, s_reach);
            if (stat(p_reach, &st) != 0) return failf("--all-reachable must export reachable regular");
            if (stat(p_bad_bin, &st) == 0) return failf("--all-reachable must not export directory as .bin");
            if (stat(p_bad_meta, &st) != 0) return failf("--all-reachable should write sidecar for skipped dir");
            if (strstr(out, "untraversed subtrees:") == NULL) {
                return failf("expected untraversed subtree summary\n%s", out);
            }

            fp = fopen(p_reach_meta, "r");
            if (!fp) return failf("open reachable meta failed");
            n = fread(meta, 1, sizeof(meta) - 1, fp);
            fclose(fp);
            meta[n] = '\0';
            if (strstr(meta, "reachable=unknown") == NULL) {
                return failf("reachable export should propagate uncertainty in .meta\n%s", meta);
            }
        }
    }

    unlink(img);
    printf("slim64fs_salvage_test: ok\n");
    return 0;
}
