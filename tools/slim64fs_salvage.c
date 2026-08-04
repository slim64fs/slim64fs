// SPDX-License-Identifier: MIT
/* slim64fs_salvage — read-only file recovery utility.
 * MUST NOT call s64_fs_open(), checkpoint, fsync, or any write path on source image.
 * Source image opened via s64_fs_open_readonly() only.
 * Writes permitted only to --output-dir on local filesystem.
 *
 * Recovery policy (non-negotiable):
 *   - Partial truthful output over silent invented bytes
 *   - Never pad zeros for missing blocks
 *   - Never skip bad block and continue within same file
 *   - Stop at first bad block, keep verified prefix, continue to next file
 *   - Every exported file gets a .meta sidecar — no exceptions
 *
 * --inode N is namespace-independent: reads inode directly, no directory traversal.
 * This is intentional: --inode N must work when namespace metadata is damaged. */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "s64_disk.h"
#include "s64_extent_map.h"
#include "s64_fs.h"

extern int s64_dirent_validate_record(const uint8_t *block, size_t block_size, size_t offset,
                                      uint16_t reclen, uint16_t namelen, uint8_t type);

typedef enum {
    MODE_NONE = 0,
    MODE_ORPHANS,
    MODE_INODE,
    MODE_ALL_REACHABLE,
} salvage_mode;

typedef enum {
    ST_OK = 0,
    ST_PARTIAL_CRC_STOP,
    ST_DECODE_ERROR,
    ST_SKIPPED_NONREGULAR,
    ST_OVERWRITE_REFUSED,
} file_status;

typedef enum {
    REACH_YES = 0,
    REACH_NO,
    REACH_UNKNOWN,
} reach_state;

typedef struct {
    salvage_mode mode;
    uint64_t inode_no;
    const char *output_dir;
    int dry_run;
    const char *image;
} opts_t;

typedef struct {
    size_t ok;
    size_t partial;
    size_t skipped;
    size_t errors;
    int has_warning;
    int has_corrupt;
    int has_orphan_or_uncertain;
    uint64_t untraversed_subtree_count;
} run_state;

typedef struct {
    uint64_t ino;
    uint64_t source_size;
    uint64_t exported_size;
    uint16_t extent_count;
    uint64_t first_bad_block;
    file_status status;
    reach_state reachable;
    mode_t mode;
} export_result;

static void usage(const char *argv0, FILE *out) {
    fprintf(out,
            "Usage: %s [--orphans | --inode N | --all-reachable]\n"
            "              [--output-dir <path>] [--dry-run] [--help] <image>\n",
            argv0);
}

static int parse_u64(const char *s, uint64_t *out) {
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || !end || *end != '\0') return -1;
    *out = (uint64_t)v;
    return 0;
}

static int parse_args(int argc, char **argv, opts_t *o) {
    memset(o, 0, sizeof(*o));
    int i = 1;
    int mode_count = 0;
    while (i < argc) {
        const char *a = argv[i];
        if (strcmp(a, "--orphans") == 0) {
            o->mode = MODE_ORPHANS;
            mode_count++;
        } else if (strcmp(a, "--all-reachable") == 0) {
            o->mode = MODE_ALL_REACHABLE;
            mode_count++;
        } else if (strcmp(a, "--inode") == 0) {
            if (i + 1 >= argc) return -1;
            if (parse_u64(argv[i + 1], &o->inode_no) != 0) return -1;
            o->mode = MODE_INODE;
            mode_count++;
            i++;
        } else if (strcmp(a, "--output-dir") == 0) {
            if (i + 1 >= argc) return -1;
            o->output_dir = argv[++i];
        } else if (strcmp(a, "--dry-run") == 0) {
            o->dry_run = 1;
        } else if (strcmp(a, "--help") == 0) {
            return 1;
        } else if (a[0] == '-') {
            return -1;
        } else {
            if (o->image != NULL) return -1;
            o->image = a;
        }
        i++;
    }

    if (mode_count != 1) return -1;
    if (!o->image) return -1;
    if (!o->dry_run && !o->output_dir) return -1;
    return 0;
}

static const char *status_name(file_status st) {
    switch (st) {
        case ST_OK: return "ok";
        case ST_PARTIAL_CRC_STOP: return "partial_crc_stop";
        case ST_DECODE_ERROR: return "decode_error";
        case ST_SKIPPED_NONREGULAR: return "skipped_nonregular";
        case ST_OVERWRITE_REFUSED: return "decode_error";
        default: return "decode_error";
    }
}

static const char *reach_name(reach_state r) {
    if (r == REACH_YES) return "yes";
    if (r == REACH_NO) return "no";
    return "unknown";
}

static int write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, p + done, len - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

static int mkdir_output(const char *path) {
    struct stat st;
    if (stat(path, &st) == 0) return S_ISDIR(st.st_mode) ? 0 : -1;
    if (mkdir(path, 0755) != 0) return -1;
    return 0;
}

static int read_dirent_reachable(s64_fs *fs, uint64_t dir_ino, const s64_disk_inode *din,
                                 uint8_t *seen, uint8_t *reach, uint64_t inode_count,
                                 uint64_t *queue, size_t *qt, size_t qcap,
                                 uint64_t *untraversed) {
    if (din->first_block >= fs->sb.total_blocks) {
        (*untraversed)++;
        return -1;
    }

    uint64_t blocks = (din->size + S64_BLOCK_DATA_SIZE - 1u) / S64_BLOCK_DATA_SIZE;
    if (blocks == 0) blocks = 1;
    if (din->first_block + blocks > fs->sb.total_blocks) {
        (*untraversed)++;
        return -1;
    }

    uint8_t blk[S64_BLOCK_DATA_SIZE];
    uint64_t remaining = din->size;
    for (uint64_t bi = 0; bi < blocks; ++bi) {
        uint64_t blkno = din->first_block + bi;
        if (s64_fs_read_data_block(fs, blkno, blk, sizeof(blk)) != 0) {
            (*untraversed)++;
            return -1;
        }

        size_t off = 0;
        size_t limit = remaining > S64_BLOCK_DATA_SIZE ? S64_BLOCK_DATA_SIZE : (size_t)remaining;
        while (off + S64_DIRENT_HDR_SIZE <= limit) {
            uint64_t de_ino = 0;
            uint16_t de_reclen = 0;
            uint8_t de_namelen = 0;
            uint8_t de_type = 0;
            if (s64_dirent_header_decode(blk + off, limit - off, &de_ino, &de_reclen, &de_namelen, &de_type) != 0 ||
                s64_dirent_validate_record(blk, limit, off, de_reclen, (uint16_t)de_namelen, de_type) != 0) {
                (*untraversed)++;
                return -1;
            }
            if (de_ino == 0 || de_ino > inode_count) {
                (*untraversed)++;
                return -1;
            }

            char de_name[S64_NAME_MAX + 1u];
            memcpy(de_name, blk + off + S64_DIRENT_HDR_SIZE, de_namelen);
            de_name[de_namelen] = '\0';
            if ((de_namelen == 1 && de_name[0] == '.') ||
                (de_namelen == 2 && de_name[0] == '.' && de_name[1] == '.')) {
                off += de_reclen;
                continue;
            }

            reach[de_ino] = 1u;
            if (!seen[de_ino] && *qt < qcap) {
                queue[(*qt)++] = de_ino;
                seen[de_ino] = 1u;
            }
            off += de_reclen;
        }
        if (off != limit) {
            (*untraversed)++;
            return -1;
        }

        if (remaining <= S64_BLOCK_DATA_SIZE) break;
        remaining -= S64_BLOCK_DATA_SIZE;
    }

    (void)dir_ino;
    return 0;
}

static int build_reachability(s64_fs *fs, uint8_t *reach, uint64_t *untraversed) {
    uint64_t inode_count = fs->sb.inode_count;
    uint8_t *seen = (uint8_t *)calloc((size_t)inode_count + 1u, 1u);
    uint64_t *queue = (uint64_t *)calloc((size_t)inode_count + 1u, sizeof(uint64_t));
    if (!seen || !queue) {
        free(seen);
        free(queue);
        return -1;
    }

    size_t qh = 0;
    size_t qt = 0;
    queue[qt++] = fs->sb.root_ino;
    reach[fs->sb.root_ino] = 1u;
    seen[fs->sb.root_ino] = 1u;

    size_t walked = 0;
    while (qh < qt && walked < (size_t)inode_count) {
        uint64_t ino = queue[qh++];
        walked++;
        s64_disk_inode din;
        if (s64_fs_read_inode(fs, ino, &din) != 0) {
            (*untraversed)++;
            continue;
        }
        if (!S_ISDIR(din.mode)) continue;
        (void)read_dirent_reachable(fs, ino, &din, seen, reach, inode_count,
                                    queue, &qt, (size_t)inode_count + 1u, untraversed);
    }

    free(seen);
    free(queue);
    return 0;
}

static int write_meta(const opts_t *o, const export_result *r, run_state *st) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/ino_%" PRIu64 ".meta", o->output_dir, r->ino);
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (fd < 0) {
        fprintf(stderr, "warning: meta write failed for inode=%" PRIu64 ": %s\n", r->ino, strerror(errno));
        st->has_warning = 1;
        st->skipped++;
        return -1;
    }

    char buf[512];
    int n = 0;
    if (r->first_bad_block == UINT64_MAX) {
        n = snprintf(buf, sizeof(buf),
                     "inode=%" PRIu64 "\n"
                     "source_size=%" PRIu64 "\n"
                     "exported_size=%" PRIu64 "\n"
                     "status=%s\n"
                     "reachable=%s\n"
                     "first_bad_block=none\n",
                     r->ino, r->source_size, r->exported_size,
                     status_name(r->status), reach_name(r->reachable));
    } else {
        n = snprintf(buf, sizeof(buf),
                     "inode=%" PRIu64 "\n"
                     "source_size=%" PRIu64 "\n"
                     "exported_size=%" PRIu64 "\n"
                     "status=%s\n"
                     "reachable=%s\n"
                     "first_bad_block=%" PRIu64 "\n",
                     r->ino, r->source_size, r->exported_size,
                     status_name(r->status), reach_name(r->reachable), r->first_bad_block);
    }
    if (n <= 0 || (size_t)n >= sizeof(buf)) {
        close(fd);
        st->has_warning = 1;
        return -1;
    }
    if (write_all(fd, buf, (size_t)n) != 0) {
        fprintf(stderr, "warning: meta write failed for inode=%" PRIu64 "\n", r->ino);
        st->has_warning = 1;
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

static int export_inode(s64_fs *fs, const opts_t *o, uint64_t ino, reach_state reach,
                        run_state *st, int selectable_orphan) {
    export_result r;
    memset(&r, 0, sizeof(r));
    r.ino = ino;
    r.first_bad_block = UINT64_MAX;
    r.reachable = reach;

    s64_disk_inode din;
    if (s64_fs_read_inode(fs, ino, &din) != 0) {
        r.status = ST_DECODE_ERROR;
        r.reachable = (o->mode == MODE_INODE) ? REACH_UNKNOWN : reach;
        st->has_corrupt = 1;
        st->errors++;
        fprintf(stdout, "decode_error:     ino_%" PRIu64 " inode read failed\n", ino);
        if (!o->dry_run) (void)write_meta(o, &r, st);
        return 0;
    }

    r.source_size = din.size;
    r.mode = din.mode;

    if (!S_ISREG(din.mode)) {
        r.status = ST_SKIPPED_NONREGULAR;
        st->has_warning = 1;
        st->skipped++;
        fprintf(stdout, "skipped:          ino_%" PRIu64 " type=%s\n", ino,
                S_ISDIR(din.mode) ? "directory" : (S_ISLNK(din.mode) ? "symlink" : "other"));
        if (!o->dry_run) (void)write_meta(o, &r, st);
        return 0;
    }

    s64_extent_rec rec[S64_EXT_TOTAL_MAX];
    uint16_t rec_count = 0;
    uint64_t overflow_block = 0;
    if (s64_extent_map_decode(fs, &din, rec, &rec_count, &overflow_block) != 0) {
        r.status = ST_DECODE_ERROR;
        st->has_corrupt = 1;
        st->errors++;
        fprintf(stdout, "decode_error:     ino_%" PRIu64 " extent map decode failed\n", ino);
        if (!o->dry_run) (void)write_meta(o, &r, st);
        return 0;
    }

    r.extent_count = rec_count;

    if (o->dry_run) {
        fprintf(stdout, "would extract: ino_%" PRIu64 " size=%" PRIu64 " extents=%u reachable=%s\n",
                ino, din.size, rec_count, reach_name((o->mode == MODE_INODE) ? REACH_UNKNOWN : reach));
        return 0;
    }

    char bin_path[1024];
    snprintf(bin_path, sizeof(bin_path), "%s/ino_%" PRIu64 ".bin", o->output_dir, ino);
    int outfd = open(bin_path, O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (outfd < 0) {
        fprintf(stderr, "warning: refusing overwrite or create for inode=%" PRIu64 ": %s\n", ino, strerror(errno));
        r.status = ST_OVERWRITE_REFUSED;
        st->has_warning = 1;
        st->skipped++;
        (void)write_meta(o, &r, st);
        return 0;
    }

    uint64_t remaining = din.size;
    uint8_t buf[S64_BLOCK_DATA_SIZE];
    int partial = 0;
    for (uint16_t i = 0; i < rec_count && remaining > 0; ++i) {
        for (uint64_t j = 0; j < rec[i].len && remaining > 0; ++j) {
            uint64_t blkno = rec[i].start + j;
            if (s64_fs_read_data_block(fs, blkno, buf, sizeof(buf)) != 0) {
                partial = 1;
                r.first_bad_block = blkno;
                goto done_blocks;
            }
            size_t w = remaining > S64_BLOCK_DATA_SIZE ? S64_BLOCK_DATA_SIZE : (size_t)remaining;
            if (write_all(outfd, buf, w) != 0) {
                close(outfd);
                unlink(bin_path);
                fprintf(stderr, "slim64fs_salvage: write failed for inode=%" PRIu64 "\n", ino);
                st->has_corrupt = 1;
                st->errors++;
                r.status = ST_DECODE_ERROR;
                (void)write_meta(o, &r, st);
                return 0;
            }
            remaining -= w;
            r.exported_size += w;
        }
    }

done_blocks:
    close(outfd);

    if (partial) {
        r.status = ST_PARTIAL_CRC_STOP;
        st->has_warning = 1;
        st->partial++;
        fprintf(stdout, "partial_crc_stop: ino_%" PRIu64 " bytes=%" PRIu64 " stop_block=%" PRIu64 " original=%" PRIu64 "\n",
                ino, r.exported_size, r.first_bad_block, r.source_size);
    } else {
        r.status = ST_OK;
        st->ok++;
        fprintf(stdout, "ok:               ino_%" PRIu64 " bytes=%" PRIu64 " extents=%u\n",
                ino, r.exported_size, rec_count);
    }

    (void)write_meta(o, &r, st);

    if (selectable_orphan) st->has_orphan_or_uncertain = 1;
    return 0;
}

static int run_salvage(const opts_t *o) {
    s64_fs fs;
    if (s64_fs_open_readonly(&fs, o->image) != 0) {
        perror("slim64fs_salvage: open_readonly");
        return 4;
    }

    if (!o->dry_run && mkdir_output(o->output_dir) != 0) {
        perror("slim64fs_salvage: output-dir");
        s64_fs_close(&fs);
        return 4;
    }

    run_state st;
    memset(&st, 0, sizeof(st));

    uint64_t inode_count = fs.sb.inode_count;
    uint8_t *reach = NULL;
    if (o->mode != MODE_INODE) {
        reach = (uint8_t *)calloc((size_t)inode_count + 1u, 1u);
        if (!reach) {
            s64_fs_close(&fs);
            return 4;
        }
        if (build_reachability(&fs, reach, &st.untraversed_subtree_count) != 0) {
            free(reach);
            s64_fs_close(&fs);
            return 4;
        }
        if (st.untraversed_subtree_count > 0) {
            st.has_orphan_or_uncertain = 1;
            st.has_warning = 1;
        }
    }

    /* --inode N: deliberately no reachability scan, no directory traversal.
     * This is the recovery path of last resort when namespace is damaged.
     * reachable=unknown in .meta is correct and expected for this mode. */
    if (o->mode == MODE_INODE) {
        (void)export_inode(&fs, o, o->inode_no, REACH_UNKNOWN, &st, 0);
    } else {
        for (uint64_t ino = 1; ino <= inode_count; ++ino) {
            s64_disk_inode din;
            if (s64_fs_read_inode(&fs, ino, &din) != 0) continue;
            if (din.mode == 0) continue;

            int is_reachable = reach[ino] != 0;
            if (o->mode == MODE_ORPHANS) {
                if (is_reachable) continue;
                (void)export_inode(&fs, o, ino,
                                   st.untraversed_subtree_count > 0 ? REACH_UNKNOWN : REACH_NO,
                                   &st, 1);
            } else {
                if (!is_reachable) continue;
                (void)export_inode(&fs, o, ino,
                                   st.untraversed_subtree_count > 0 ? REACH_UNKNOWN : REACH_YES,
                                   &st, 0);
            }
        }
    }

    if (o->dry_run) {
        if (o->mode != MODE_INODE && st.untraversed_subtree_count > 0) {
            fprintf(stdout, "untraversed:   %" PRIu64 " directory subtree(s)\n", st.untraversed_subtree_count);
        }
        fprintf(stdout, "dry-run: no files written\n");
        free(reach);
        s64_fs_close(&fs);
        return 0;
    }

    fprintf(stdout, "salvage complete: %zu ok, %zu partial, %zu skipped, %zu errors\n",
            st.ok, st.partial, st.skipped, st.errors);
    if (o->mode != MODE_INODE && st.untraversed_subtree_count > 0) {
        fprintf(stdout, "untraversed subtrees: %" PRIu64 " (orphan classifications may be uncertain)\n",
                st.untraversed_subtree_count);
    }

    free(reach);
    s64_fs_close(&fs);

    /* Exit 3 fires when BOTH conditions present in same run:
     *   - at least one decode_error or unrecoverable read (corruption class)
     *   - at least one orphan or uncertain reachability condition
     * Partial_crc_stop alone does not trigger exit 3 — it is exit 1.
     * Accumulate both flags independently, derive exit code at end of run. */
    if (st.has_corrupt && st.has_orphan_or_uncertain) return 3;
    if (st.has_corrupt) return 2;
    if (st.has_warning) return 1;
    return 0;
}

int main(int argc, char **argv) {
    opts_t o;
    int prc = parse_args(argc, argv, &o);
    if (prc == 1) {
        usage(argv[0], stdout);
        return 0;
    }
    if (prc != 0) {
        usage(argv[0], stderr);
        return 4;
    }

    return run_salvage(&o);
}
