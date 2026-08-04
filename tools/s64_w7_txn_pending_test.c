// SPDX-License-Identifier: MIT
// W7 recovery test: crash with txn_block in PENDING state.
// Verifies that remount clears the PENDING block and the filesystem is intact.
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "s64_fs.h"
#include "s64_txn.h"
#include "s64_vfs.h"

static const char *TEST_PATH = "/w7file";
static const char TEST_DATA[] = "W7_RECOVERY_OK";
static const size_t TEST_LEN  = 14; /* strlen("W7_RECOVERY_OK") */

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s <image>\n", argv[0]);
        return 2;
    }
    const char *img = argv[1];

    /* Phase 1: write + checkpoint → clean state on disk */
    {
        s64_fs  fs;
        s64_vfs vfs;
        if (s64_vfs_init(&vfs) != 0)            { perror("vfs_init p1"); return 1; }
        if (s64_fs_open(&fs, img) != 0)          { perror("open p1");     return 1; }
        if (s64_vfs_load_from_fs(&vfs, &fs) != 0){ perror("load p1");     return 1; }

        if (s64_vfs_write_file_disk(&vfs, &fs, TEST_PATH, TEST_DATA, TEST_LEN) != 0) {
            perror("write p1");
            s64_fs_close(&fs); s64_vfs_destroy(&vfs);
            return 1;
        }
        if (s64_vfs_flush_all_dirty_dirs(&vfs, &fs) != 0) {
            perror("flush p1");
            s64_fs_close(&fs); s64_vfs_destroy(&vfs);
            return 1;
        }
        if (s64_fs_checkpoint(&fs) != 0) {
            perror("checkpoint p1");
            s64_fs_close(&fs); s64_vfs_destroy(&vfs);
            return 1;
        }

        /* Inject PENDING txn block — simulates crash after PENDING written
         * but before COMMITTED (and before the next checkpoint). */
        s64_format_layout layout;
        if (s64_fs_compute_layout(fs.sb.total_blocks, &layout) != 0) {
            perror("compute_layout p1");
            s64_fs_close(&fs); s64_vfs_destroy(&vfs);
            return 1;
        }

        s64_txn_header txn;
        memset(&txn, 0, sizeof(txn));
        txn.magic               = S64_TXN_MAGIC;
        txn.txn_id              = (uint64_t)fs.sb.generation + 1u;
        txn.parent_checkpoint_gen = (uint64_t)fs.sb.generation;
        txn.kind                = S64_TXN_KIND_EXTEND;
        txn.state               = S64_TXN_STATE_PENDING;
        txn.crc32c              = s64_txn_crc(&txn);

        uint8_t blk[S64_BLOCK_SIZE];
        s64_txn_encode_block(blk, &txn);

        off_t off = (off_t)(layout.txn_block * (uint64_t)S64_BLOCK_SIZE);
        if (pwrite(fs.fd, blk, S64_BLOCK_SIZE, off) != (ssize_t)S64_BLOCK_SIZE) {
            perror("inject pending p1");
            s64_fs_close(&fs); s64_vfs_destroy(&vfs);
            return 1;
        }
        if (fsync(fs.fd) != 0) { perror("fsync inject"); return 1; }

        s64_fs_close(&fs);
        s64_vfs_destroy(&vfs);
    }

    /* Phase 2: remount — should succeed and clear the PENDING block */
    {
        s64_fs  fs;
        s64_vfs vfs;
        if (s64_vfs_init(&vfs) != 0) { perror("vfs_init p2"); return 1; }
        if (s64_fs_open(&fs, img) != 0) {
            fprintf(stderr, "W7 FAIL: remount after PENDING injection failed\n");
            s64_vfs_destroy(&vfs);
            return 1;
        }
        if (s64_vfs_load_from_fs(&vfs, &fs) != 0) { perror("load p2"); return 1; }

        /* File must be intact (from last checkpoint before injection) */
        char buf[32];
        memset(buf, 0, sizeof(buf));
        ssize_t n = s64_vfs_read_file(&vfs, TEST_PATH, buf, sizeof(buf));
        if (n != (ssize_t)TEST_LEN || memcmp(buf, TEST_DATA, (size_t)n) != 0) {
            fprintf(stderr, "W7 FAIL: file corrupt after PENDING recovery: "
                    "got '%.*s' (%zd), expected '%s' (%zu)\n",
                    (int)n, buf, n, TEST_DATA, TEST_LEN);
            s64_fs_close(&fs); s64_vfs_destroy(&vfs);
            return 1;
        }

        /* txn_block must be zero after recovery */
        s64_format_layout layout;
        if (s64_fs_compute_layout(fs.sb.total_blocks, &layout) != 0) {
            perror("compute_layout p2"); return 1;
        }
        uint8_t blk[S64_BLOCK_SIZE];
        off_t off = (off_t)(layout.txn_block * (uint64_t)S64_BLOCK_SIZE);
        if (pread(fs.fd, blk, S64_BLOCK_SIZE, off) != (ssize_t)S64_BLOCK_SIZE) {
            perror("read txn_block p2"); return 1;
        }
        if (!s64_txn_block_is_zero(blk)) {
            fprintf(stderr, "W7 FAIL: txn_block not cleared after PENDING recovery\n");
            s64_fs_close(&fs); s64_vfs_destroy(&vfs);
            return 1;
        }

        s64_fs_close(&fs);
        s64_vfs_destroy(&vfs);
    }

    printf("W7 txn PENDING recovery ok\n");
    return 0;
}
