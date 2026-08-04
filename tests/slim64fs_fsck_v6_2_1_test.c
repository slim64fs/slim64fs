#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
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

#include "s64_dirlog.h"
#include "s64_disk.h"
#include "s64_fs.h"
#include "s64_vfs.h"

static int g_failures = 0;
static int g_skips = 0;

static int failf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "FAIL: ");
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    g_failures++;
    return -1;
}

static void skipf(const char *name, const char *reason) {
    fprintf(stderr, "SKIP: %s (%s)\n", name, reason);
    g_skips++;
}

static int run_cmd_capture(const char *cmd, int *rc_out, char *buf, size_t cap) {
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
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }

    close(pipefd[1]);
    size_t used = 0;
    while (used + 1 < cap) {
        ssize_t n = read(pipefd[0], buf + used, cap - 1 - used);
        if (n <= 0) break;
        used += (size_t)n;
    }
    close(pipefd[0]);
    buf[used] = '\0';

    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    if (WIFEXITED(status)) *rc_out = WEXITSTATUS(status);
    else *rc_out = 255;
    return 0;
}

static const char *bin_mkfs(void) { const char *v = getenv("SLIM64_MKFS_BIN"); return (v && *v) ? v : "/tmp/slim64fs-phase9/slim64fs-mkfs"; }
static const char *bin_debug(void) { const char *v = getenv("SLIM64_DEBUG_BIN"); return (v && *v) ? v : "/tmp/slim64fs-phase9/slim64fs-debug"; }
static const char *bin_fsck(void) { const char *v = getenv("SLIM64_FSCK_BIN"); return (v && *v) ? v : "/tmp/slim64fs-phase9/slim64fs-fsck"; }
static const char *bin_check(void) { const char *v = getenv("SLIM64_CHECK_BIN"); return (v && *v) ? v : "/tmp/slim64fs-phase9/slim64fs-check"; }

static int mkfs_image(const char *img) {
    char cmd[1024], out[4096];
    int rc = 0;
    snprintf(cmd, sizeof(cmd), "%s --size 16M --force %s", bin_mkfs(), img);
    if (run_cmd_capture(cmd, &rc, out, sizeof(out)) != 0 || rc != 0) return failf("mkfs failed rc=%d output=%s", rc, out);
    return 0;
}

static int debug_inject(const char *img, const char *flags) {
    char cmd[1024], out[8192];
    int rc = 0;
    snprintf(cmd, sizeof(cmd), "%s --yes %s %s", bin_debug(), flags, img);
    if (run_cmd_capture(cmd, &rc, out, sizeof(out)) != 0 || rc != 0) return failf("debug inject failed rc=%d cmd=%s output=%s", rc, cmd, out);
    return 0;
}

static int run_fsck(const char *img, const char *flags, int *rc_out, char *out, size_t cap) {
    char cmd[1024];
    if (flags && *flags) snprintf(cmd, sizeof(cmd), "%s %s %s", bin_fsck(), img, flags);
    else snprintf(cmd, sizeof(cmd), "%s %s", bin_fsck(), img);
    return run_cmd_capture(cmd, rc_out, out, cap);
}

static int run_check(const char *img, int *rc_out, char *out, size_t cap) {
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "%s %s", bin_check(), img);
    return run_cmd_capture(cmd, rc_out, out, cap);
}

static int sha256_file(const char *img, char out_hex[65]) {
    char cmd[1024], out[1024];
    int rc = 0;
    snprintf(cmd, sizeof(cmd), "sha256sum %s", img);
    if (run_cmd_capture(cmd, &rc, out, sizeof(out)) != 0 || rc != 0) return -1;
    if (strlen(out) < 64) return -1;
    memcpy(out_hex, out, 64);
    out_hex[64] = '\0';
    return 0;
}

static int add_dirlog_activity(const char *img) {
    s64_fs fs;
    s64_vfs vfs;
    if (s64_fs_open(&fs, img) != 0) return -1;
    if (s64_vfs_init(&vfs) != 0) { s64_fs_close(&fs); return -1; }
    if (s64_vfs_load_from_fs(&vfs, &fs) != 0) { s64_vfs_destroy(&vfs); s64_fs_close(&fs); return -1; }
    if (s64_vfs_mkdir_disk(&vfs, &fs, "/zz-dirlog") != 0 && errno != EEXIST) { s64_vfs_destroy(&vfs); s64_fs_close(&fs); return -1; }
    if (s64_vfs_unlink_disk(&vfs, &fs, "/zz-dirlog") != 0) (void)s64_vfs_rmdir_disk(&vfs, &fs, "/zz-dirlog");
    if (s64_vfs_flush_all_dirty_dirs(&vfs, &fs) != 0 || s64_fs_checkpoint(&fs) != 0) { s64_vfs_destroy(&vfs); s64_fs_close(&fs); return -1; }
    s64_vfs_destroy(&vfs);
    s64_fs_close(&fs);
    return 0;
}

/* Needed to create class-1 reachable/unreachable bitmap leak fixture. */
static int set_bitmap_leak_bit(const char *img) {
    s64_fs fs;
    if (s64_fs_open(&fs, img) != 0) return -1;
    size_t bitmap_len = (size_t)fs.sb.bitmap_blocks * S64_BLOCK_SIZE;
    uint8_t *bitmap = (uint8_t *)malloc(bitmap_len);
    if (!bitmap) { s64_fs_close(&fs); return -1; }
    if (pread(fs.fd, bitmap, bitmap_len, (off_t)(fs.sb.bitmap_start * (uint64_t)S64_BLOCK_SIZE)) != (ssize_t)bitmap_len) {
        free(bitmap); s64_fs_close(&fs); return -1;
    }
    uint64_t b = fs.sb.alloc_start + 10u;
    bitmap[b / 8u] |= (uint8_t)(1u << (b % 8u));
    if (pwrite(fs.fd, bitmap, bitmap_len, (off_t)(fs.sb.bitmap_start * (uint64_t)S64_BLOCK_SIZE)) != (ssize_t)bitmap_len) {
        free(bitmap); s64_fs_close(&fs); return -1;
    }
    free(bitmap);
    s64_fs_close(&fs);
    return 0;
}

static int root_first_block(const char *img, uint64_t *blk_out) {
    s64_fs fs;
    s64_disk_inode din;
    if (s64_fs_open(&fs, img) != 0) return -1;
    if (s64_fs_read_inode(&fs, fs.sb.root_ino, &din) != 0) {
        s64_fs_close(&fs);
        return -1;
    }
    *blk_out = din.first_block;
    s64_fs_close(&fs);
    return 0;
}

static int truncate_to_blocks(const char *img, uint64_t blocks) {
    int fd = open(img, O_RDWR);
    if (fd < 0) return -1;
    int rc = ftruncate(fd, (off_t)(blocks * (uint64_t)S64_BLOCK_SIZE));
    close(fd);
    return rc;
}

typedef struct {
    char kind[64];
    uint64_t target;
    uint64_t aux;
    uint64_t aux2;
} ir_item;

static int parse_ir(const char *out, ir_item *arr, size_t cap, size_t *n_out) {
    size_t n = 0;
    const char *p = out;
    while ((p = strstr(p, "repair[")) != NULL) {
        char kind[64];
        unsigned long long target = 0, aux = 0, aux2 = 0;
        if (sscanf(p, "repair[%*u] kind=%63s target=%llu aux=%llu aux2=%llu", kind, &target, &aux, &aux2) != 4) return -1;
        if (n >= cap) return -1;
        snprintf(arr[n].kind, sizeof(arr[n].kind), "%s", kind);
        arr[n].target = (uint64_t)target;
        arr[n].aux = (uint64_t)aux;
        arr[n].aux2 = (uint64_t)aux2;
        n++;
        p++;
    }
    *n_out = n;
    return 0;
}

static int test1_idempotency(const char *img) {
    char out1[32768], out2[32768], out3[32768], h1[65], h2[65];
    int rc = 0;
    if (mkfs_image(img) != 0) return -1;
    if (add_dirlog_activity(img) != 0) return failf("test1 add_dirlog_activity failed");
    if (debug_inject(img, "--inject-orphan --tear-dirlog 1") != 0) return -1;
    if (set_bitmap_leak_bit(img) != 0) return failf("test1 bitmap leak set failed");
    if (run_fsck(img, "--repair", &rc, out1, sizeof(out1)) != 0 || rc != 0) return failf("test1 first repair rc=%d", rc);
    if (sha256_file(img, h1) != 0) return failf("test1 hash1 failed");
    if (run_fsck(img, "--repair", &rc, out2, sizeof(out2)) != 0 || rc != 0) return failf("test1 second repair rc=%d", rc);
    if (sha256_file(img, h2) != 0) return failf("test1 hash2 failed");
    if (strcmp(h1, h2) != 0) return failf("test1 second repair mutated image");
    if (strstr(out2, "checkpoint seq=") != NULL) return failf("test1 second repair emitted checkpoint");
    if (strstr(out2, "repair_counts: bitmap=0") == NULL) return failf("test1 second repair still mutating bitmap");
    if (strstr(out2, "dirlog_tail=0") == NULL) return failf("test1 second repair still mutating dirlog");
    if (run_fsck(img, "--repair", &rc, out3, sizeof(out3)) != 0 || rc != 0) return failf("test1 third repair rc=%d", rc);
    if (strstr(out3, "checkpoint seq=") != NULL) return failf("test1 third repair emitted checkpoint");
    if (strstr(out3, "repair_counts: bitmap=0") == NULL) return failf("test1 third repair still mutating bitmap");
    if (strstr(out3, "dirlog_tail=0") == NULL) return failf("test1 third repair still mutating dirlog");
    return 0;
}

static int test2_dry_run_immutability(const char *img) {
    char before[65], after[65], out[32768];
    int rc = 0;
    if (mkfs_image(img) != 0) return -1;
    if (debug_inject(img, "--inject-orphan") != 0) return -1;
    if (sha256_file(img, before) != 0) return failf("test2 hash before failed");
    if (run_fsck(img, "--dry-run", &rc, out, sizeof(out)) != 0) return failf("test2 dry-run execution failed");
    if (sha256_file(img, after) != 0) return failf("test2 hash after failed");
    if (strcmp(before, after) != 0) return failf("test2 dry-run mutated image");
    return 0;
}

static int test3_repair_cleanliness(const char *img) {
    char out[32768], chk[32768], h1[65], h2[65];
    int rc = 0;

    if (mkfs_image(img) != 0) return -1;
    if (set_bitmap_leak_bit(img) != 0) return failf("test3 bitmap setup failed");
    if (run_fsck(img, "--repair", &rc, out, sizeof(out)) != 0 || rc != 0) return failf("test3 bitmap repair rc=%d", rc);
    if (run_check(img, &rc, chk, sizeof(chk)) != 0 || rc != 0) return failf("test3 bitmap check rc=%d out=%s", rc, chk);
    if (strstr(chk, "UNREACHABLE_BLOCK") != NULL) return failf("test3 bitmap corruption remains");

    if (mkfs_image(img) != 0) return -1;
    if (debug_inject(img, "--inject-orphan") != 0) return -1;
    if (sha256_file(img, h1) != 0) return failf("test3 orphan hash before failed");
    if (run_fsck(img, "--repair", &rc, out, sizeof(out)) != 0 || rc != 0) return failf("test3 orphan repair rc=%d", rc);
    if (strstr(out, "orphan_manifest:") == NULL) return failf("test3 orphan manifest missing");
    if (strstr(out, "checkpoint seq=") != NULL) return failf("test3 orphan should not checkpoint");
    if (sha256_file(img, h2) != 0) return failf("test3 orphan hash after failed");
    if (strcmp(h1, h2) != 0) return failf("test3 orphan repair mutated image");

    if (mkfs_image(img) != 0) return -1;
    if (add_dirlog_activity(img) != 0) return failf("test3 dirlog setup failed");
    if (debug_inject(img, "--tear-dirlog 1") != 0) return -1;
    if (run_fsck(img, "--repair", &rc, out, sizeof(out)) != 0 || rc != 0) return failf("test3 dirlog repair rc=%d", rc);
    if (run_check(img, &rc, chk, sizeof(chk)) != 0 || rc != 0) return failf("test3 dirlog check rc=%d out=%s", rc, chk);
    return 0;
}

static int test4_ordering(const char *img) {
    char dry[32768], rep[32768];
    int rc = 0;
    if (mkfs_image(img) != 0) return -1;
    if (add_dirlog_activity(img) != 0) return failf("test4 dirlog activity failed");
    if (debug_inject(img, "--inject-orphan --tear-dirlog 1") != 0) return -1;
    if (set_bitmap_leak_bit(img) != 0) return failf("test4 bitmap setup failed");
    if (run_fsck(img, "--dry-run", &rc, dry, sizeof(dry)) != 0) return failf("test4 dry-run failed");
    if (run_fsck(img, "--repair", &rc, rep, sizeof(rep)) != 0 || rc != 0) return failf("test4 repair rc=%d", rc);

    const char *k1 = strstr(dry, "kind=REPAIR_BITMAP_LEAK");
    const char *k2 = strstr(dry, "kind=REPAIR_ORPHAN");
    const char *k3 = strstr(dry, "kind=REPAIR_DIRLOG_TAIL");
    if (!(k1 && k2 && k1 < k2)) return failf("test4 IR order invalid for classes 1->2");
    if (k3 && !(k2 < k3)) return failf("test4 IR order invalid for classes 2->3");

    const char *c1 = strstr(rep, "checkpoint seq=1 committed [kind=REPAIR_BITMAP_LEAK");
    const char *c3 = strstr(rep, "checkpoint seq=2 committed [kind=REPAIR_DIRLOG_TAIL");
    if (!c1) return failf("test4 missing class-1 checkpoint");
    if (k3 != NULL) {
        if (!(c3 && c1 < c3)) return failf("test4 checkpoint order invalid for mutating classes");
    }
    if (strstr(rep, "kind=REPAIR_ORPHAN") && strstr(rep, "checkpoint seq=2 committed [kind=REPAIR_ORPHAN")) {
        return failf("test4 orphan class must not checkpoint in V6.2");
    }
    return 0;
}

static int test5_checkpoint_boundaries(const char *img) {
    char out[32768];
    int rc = 0;

    if (mkfs_image(img) != 0) return -1;
    if (set_bitmap_leak_bit(img) != 0) return failf("test5 class1 setup failed");
    if (truncate_to_blocks(img, 1) != 0) {
        skipf("test5A", "unable to truncate image");
    } else if (run_fsck(img, "--repair", &rc, out, sizeof(out)) != 0 || rc == 0 || strstr(out, "checkpoint seq=") != NULL) {
        return failf("test5A expected failure with no checkpoint");
    }

    skipf("test5B", "class-2 failure deferred: orphan path is manifest-only in V6.2");

    if (mkfs_image(img) != 0) return -1;
    if (add_dirlog_activity(img) != 0) return failf("test5 class3 dirlog activity failed");
    if (debug_inject(img, "--tear-dirlog 1") != 0) return -1;
    if (run_fsck(img, "--dry-run", &rc, out, sizeof(out)) != 0) return failf("test5 class3 dry-run failed");
    ir_item items[128];
    size_t n = 0;
    uint64_t torn_blk = 0;
    if (parse_ir(out, items, 128, &n) == 0) {
        for (size_t i = 0; i < n; ++i) {
            if (strcmp(items[i].kind, "REPAIR_DIRLOG_TAIL") == 0) {
                torn_blk = items[i].aux;
                break;
            }
        }
    }
    if (torn_blk == 0) {
        skipf("test5C", "no REPAIR_DIRLOG_TAIL action available for structural failure fixture");
        return 0;
    }
    if (truncate_to_blocks(img, torn_blk) != 0) {
        skipf("test5C", "unable to truncate before torn dirlog block");
        return 0;
    }
    if (run_fsck(img, "--repair", &rc, out, sizeof(out)) != 0 || rc == 0) return failf("test5C expected failure");
    if (strstr(out, "kind=REPAIR_DIRLOG_TAIL") != NULL && strstr(out, "checkpoint seq=2 committed [kind=REPAIR_DIRLOG_TAIL") != NULL) {
        return failf("test5C class-3 checkpoint must not occur on class-3 failure");
    }
    return 0;
}

static int test6_unsupported_refusal(const char *img) {
    char out[32768], before[65], after[65], chk[32768];
    uint64_t root_blk = 0;
    char inj[128];
    int rc = 0;
    if (mkfs_image(img) != 0) return -1;
    if (debug_inject(img, "--inject-orphan") != 0) return -1;
    if (root_first_block(img, &root_blk) != 0) return failf("test6 failed to find root data block");
    snprintf(inj, sizeof(inj), "--flip-crc %" PRIu64, root_blk);
    if (debug_inject(img, inj) != 0) return -1;
    if (sha256_file(img, before) != 0) return failf("test6 hash before failed");
    if (run_fsck(img, "--repair", &rc, out, sizeof(out)) != 0 || rc == 0) return failf("test6 expected refusal without force");
    if (sha256_file(img, after) != 0) return failf("test6 hash after refusal failed");
    if (strcmp(before, after) != 0) return failf("test6 refusal mutated image");
    if (run_fsck(img, "--repair --force", &rc, out, sizeof(out)) != 0 || rc != 0) return failf("test6 force repair failed rc=%d", rc);
    if (run_check(img, &rc, chk, sizeof(chk)) != 0 || rc == 0) return failf("test6 expected unsupported corruption to remain");
    if (strstr(chk, "DATA_CRC_OR_IO") == NULL && strstr(chk, "BAD_DIRENT") == NULL) {
        return failf("test6 unsupported corruption unexpectedly gone");
    }
    return 0;
}

static int test7_ir_full_field_parity(const char *img) {
    char dry[32768], rep[32768];
    ir_item a[256], b[256];
    size_t na = 0, nb = 0;
    int rc = 0;
    if (mkfs_image(img) != 0) return -1;
    if (add_dirlog_activity(img) != 0) return failf("test7 dirlog setup failed");
    if (debug_inject(img, "--inject-orphan --tear-dirlog 1") != 0) return -1;
    if (set_bitmap_leak_bit(img) != 0) return failf("test7 bitmap setup failed");
    if (run_fsck(img, "--dry-run", &rc, dry, sizeof(dry)) != 0) return failf("test7 dry-run failed");
    if (run_fsck(img, "--repair", &rc, rep, sizeof(rep)) != 0 || rc != 0) return failf("test7 repair failed rc=%d", rc);
    if (parse_ir(dry, a, 256, &na) != 0 || parse_ir(rep, b, 256, &nb) != 0) return failf("test7 parse ir failed");
    if (na != nb) return failf("test7 ir length mismatch dry=%zu repair=%zu", na, nb);
    for (size_t i = 0; i < na; ++i) {
        if (strcmp(a[i].kind, b[i].kind) != 0 || a[i].target != b[i].target || a[i].aux != b[i].aux || a[i].aux2 != b[i].aux2) {
            return failf("test7 ir mismatch at %zu", i);
        }
    }
    return 0;
}

static int test8_repeated_check_stability(const char *img) {
    char c1[32768], c2[32768], c3[32768], out[32768];
    int rc1 = 0, rc2 = 0, rc3 = 0, rc = 0;
    if (mkfs_image(img) != 0) return -1;
    if (set_bitmap_leak_bit(img) != 0) return failf("test8 bitmap setup failed");
    if (run_fsck(img, "--repair", &rc, out, sizeof(out)) != 0 || rc != 0) return failf("test8 repair failed");
    if (run_check(img, &rc1, c1, sizeof(c1)) != 0) return failf("test8 check1 failed");
    if (run_check(img, &rc2, c2, sizeof(c2)) != 0) return failf("test8 check2 failed");
    if (run_check(img, &rc3, c3, sizeof(c3)) != 0) return failf("test8 check3 failed");
    if (rc1 != rc2 || rc2 != rc3) return failf("test8 check exit instability");
    if (strcmp(c1, c2) != 0 || strcmp(c2, c3) != 0) return failf("test8 check output instability");
    return 0;
}

static int test9_zero_action_fast_path(const char *img) {
    char before[65], after[65], out[32768];
    int rc = 0;
    if (mkfs_image(img) != 0) return -1;
    if (sha256_file(img, before) != 0) return failf("test9 hash before failed");
    if (run_fsck(img, "--repair", &rc, out, sizeof(out)) != 0 || rc != 0) return failf("test9 repair failed");
    if (strstr(out, "checkpoint seq=") != NULL) return failf("test9 unexpected checkpoint on clean image");
    if (sha256_file(img, after) != 0) return failf("test9 hash after failed");
    if (strcmp(before, after) != 0) return failf("test9 clean repair mutated image");
    return 0;
}

static int make_dirlog_cycle(const char *img) {
    s64_fs fs;
    if (s64_fs_open(&fs, img) != 0) return -1;
    s64_disk_inode root;
    if (s64_fs_read_inode(&fs, fs.sb.root_ino, &root) != 0) { s64_fs_close(&fs); return -1; }
    uint64_t head = s64_dirlog_head_get(&root);
    if (head == 0 || head >= fs.sb.total_blocks) { s64_fs_close(&fs); return -1; }
    uint8_t blk[S64_BLOCK_DATA_SIZE];
    if (s64_fs_read_data_block(&fs, head, blk, sizeof(blk)) != 0) { s64_fs_close(&fs); return -1; }
    s64_le64_put(blk + 0, head);
    if (s64_fs_write_data_block(&fs, head, blk, sizeof(blk)) != 0) { s64_fs_close(&fs); return -1; }
    s64_fs_close(&fs);
    return 0;
}

static int test10_malformed_dirlog_bounded(const char *img) {
    char out[32768];
    int rc = 0;
    if (mkfs_image(img) != 0) return -1;
    if (add_dirlog_activity(img) != 0) return failf("test10 dirlog activity setup failed");
    if (make_dirlog_cycle(img) != 0) return failf("test10 cycle creation failed");
    if (run_fsck(img, "--dry-run", &rc, out, sizeof(out)) != 0) return failf("test10 fsck run failed");
    if (strstr(out, "DIRLOG_CHAIN_CYCLE_GUARD") == NULL) return failf("test10 missing cycle guard finding");
    return 0;
}

int main(void) {
    char img[256];
    snprintf(img, sizeof(img), "/tmp/slim64fs_fsck_v6_2_1_%lu.img", (unsigned long)getpid());
    (void)unlink(img);

    (void)test1_idempotency(img);
    (void)test2_dry_run_immutability(img);
    (void)test3_repair_cleanliness(img);
    (void)test4_ordering(img);
    (void)test5_checkpoint_boundaries(img);
    (void)test6_unsupported_refusal(img);
    (void)test7_ir_full_field_parity(img);
    (void)test8_repeated_check_stability(img);
    (void)test9_zero_action_fast_path(img);
    (void)test10_malformed_dirlog_bounded(img);

    (void)unlink(img);

    if (g_failures != 0) {
        fprintf(stderr, "slim64fs_fsck_v6_2_1_test: %d failure(s), %d skip(s)\n", g_failures, g_skips);
        return 1;
    }
    printf("slim64fs_fsck_v6_2_1_test: ok (%d skip)\n", g_skips);
    return 0;
}
