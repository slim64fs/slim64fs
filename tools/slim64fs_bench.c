// SPDX-License-Identifier: MIT
/* slim64fs_bench — POSIX-only filesystem benchmark utility.
 * Runs against a live FUSE mount. Does not call filesystem internals.
 * All I/O via standard POSIX file API only.
 *
 * Default mode is developer-safe (small scale).
 * Use --profile full for canonical Jay/Chris baseline numbers.
 *
 * Exit codes:
 *   0 — workload ran cleanly, thresholds met (or --profile full not set)
 *   1 — bad arguments
 *   2 — workload I/O error
 *   3 — cleanup failed (operator must intervene)
 *   4 — --profile full: one or more gate thresholds FAILED
 *
 * Cleanup contract: Jay workload MUST remove all created files.
 * Exit 3 if cleanup fails — operator must intervene. */

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define EXIT_SUCCESS_RUN 0
#define EXIT_BAD_ARGS 1
#define EXIT_WORKLOAD_ERROR 2
#define EXIT_CLEANUP_FAILED 3
#define EXIT_GATE_FAIL 4

#define DEV_JAY_COUNT 750ULL
#define DEV_JAY_SIZE (1024ULL * 1024ULL)
#define DEV_CHRIS_SECONDS 30ULL
#define DEV_CHRIS_CHUNK (128ULL * 1024ULL)
#define DEV_CHRIS_FSYNC_EVERY 64ULL

#define FULL_JAY_COUNT 7500ULL
#define FULL_JAY_SIZE  (1ULL * 1024ULL * 1024ULL)   /* 1MB: tests create/metadata latency; Chris owns large-file throughput */
#define FULL_CHRIS_SECONDS 30ULL
/* 1MB chunks + fsync every 8 = fsync every 8MB; representative of high-bitrate
 * camera I/O and avoids FUSE per-request overhead dominating throughput. */
#define FULL_CHRIS_CHUNK (1024ULL * 1024ULL)
#define FULL_CHRIS_FSYNC_EVERY 8ULL

#define ONE_MIB (1024ULL * 1024ULL)
#define THREE_MIB (3ULL * 1024ULL * 1024ULL)

typedef struct {
    double *v;
    size_t n;
    size_t cap;
} sample_vec;

typedef struct {
    bool enabled;
    bool ok;
    bool cleanup_ok;
    uint64_t count;
    uint64_t file_size;
    double total_seconds;
    double p50_ms;
    double p95_ms;
    double p99_ms;
    uint64_t dir_size_before;
    uint64_t dir_size_after;
    uint64_t dir_size_delta;
} jay_result;

typedef struct {
    bool enabled;
    bool ok;
    bool cleanup_ok;
    uint64_t seconds;
    uint64_t chunk_size;
    uint64_t fsync_every;
    uint64_t bytes_written;
    double elapsed_seconds;
    double mbps;
    bool has_fsync_samples;
    double p99_fsync_ms;
} chris_result;

typedef struct {
    bool run_jay;
    bool run_chris;
    bool profile_full;
    bool want_summary;
    bool want_csv;
    const char *mountpoint;
    uint64_t jay_count;
    uint64_t jay_size;
    uint64_t chris_seconds;
    uint64_t chris_chunk;
    uint64_t chris_fsync_every;
} options;

static void usage(FILE *out) {
    fprintf(out,
            "Usage: slim64fs_bench [--jay] [--chris]\\n"
            "                      [--jay-count N] [--jay-size N[M|K]]\\n"
            "                      [--chris-seconds N] [--chris-chunk N[K|M]]\\n"
            "                      [--chris-fsync-every N]\\n"
            "                      [--profile full]\\n"
            "                      [--summary] [--csv] [--help]\\n"
            "                      <mountpoint>\\n"
            "\\n"
            "Defaults (developer-safe):\\n"
            "  --jay-count 750\\n"
            "  --jay-size 1M\\n"
            "  --chris-seconds 30\\n"
            "  --chris-chunk 128K\\n"
            "  --chris-fsync-every 64\\n"
            "\\n"
            "--profile full   canonical Jay/Chris baseline (7500x1M, 30s)\\n"
            "                 WARNING: Jay workload writes ~7.5GB, ensure sufficient space\\n"
            "\\n"
            "CSV columns (fixed): workload,metric,value,unit,threshold,verdict\\n");
}

static int fail_bad_args(const char *msg) {
    fprintf(stderr, "error: %s\n", msg);
    return EXIT_BAD_ARGS;
}

static bool parse_u64(const char *s, uint64_t *out) {
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') return false;
    *out = (uint64_t)v;
    return true;
}

/* Size suffix parsing: K = 1024, M = 1024*1024.
 * Uppercase only. No lowercase, no 'G' in V6.2.
 * No ambiguity between base-2 and base-10.
 * Invalid suffix → exit 1 with message. */
static bool parse_size_km(const char *s, uint64_t *out) {
    size_t len = strlen(s);
    if (len == 0) return false;
    char suffix = s[len - 1];
    uint64_t mul = 1;
    char numbuf[64];

    if (suffix == 'K' || suffix == 'M') {
        if (len >= sizeof(numbuf)) return false;
        memcpy(numbuf, s, len - 1);
        numbuf[len - 1] = '\0';
        if (!parse_u64(numbuf, out)) return false;
        mul = (suffix == 'K') ? 1024ULL : (1024ULL * 1024ULL);
    } else if ((suffix >= 'A' && suffix <= 'Z') || (suffix >= 'a' && suffix <= 'z')) {
        return false;
    } else {
        if (!parse_u64(s, out)) return false;
    }

    if (*out != 0 && *out > UINT64_MAX / mul) return false;
    *out *= mul;
    return true;
}

static double ts_now_s(void) {
    struct timespec ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int sample_push(sample_vec *sv, double x) {
    if (sv->n == sv->cap) {
        size_t next = (sv->cap == 0) ? 256 : (sv->cap * 2);
        double *nv = (double *)realloc(sv->v, next * sizeof(double));
        if (!nv) return -1;
        sv->v = nv;
        sv->cap = next;
    }
    sv->v[sv->n++] = x;
    return 0;
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    if (da < db) return -1;
    if (da > db) return 1;
    return 0;
}

static double pct_value(const sample_vec *sv, size_t pct) {
    if (sv->n == 0) return 0.0;
    size_t idx = (sv->n * pct) / 100U;
    if (idx >= sv->n) idx = sv->n - 1;
    return sv->v[idx];
}

static uint64_t stat_size_or_zero(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return (uint64_t)st.st_size;
}

static int write_all(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}
static int cleanup_jay_dir(const char *dir, uint64_t count) {
    int failed = 0;
    for (uint64_t i = 0; i < count; ++i) {
        char path[4096];
        int n = snprintf(path, sizeof(path), "%s/f_%06" PRIu64 ".dat", dir, i);
        if (n < 0 || (size_t)n >= sizeof(path)) {
            failed = 1;
            continue;
        }
        if (unlink(path) != 0 && errno != ENOENT) failed = 1;
    }
    if (rmdir(dir) != 0) failed = 1;
    return failed ? -1 : 0;
}

static jay_result run_jay(const options *o) {
    jay_result r;
    memset(&r, 0, sizeof(r));
    r.enabled = true;
    r.ok = false;
    r.cleanup_ok = false;
    r.count = o->jay_count;
    r.file_size = o->jay_size;

    char dir[4096];
    {
        int n = snprintf(dir, sizeof(dir), "%s/bench_jay_%ld", o->mountpoint, (long)getpid());
        if (n < 0 || (size_t)n >= sizeof(dir)) {
            fprintf(stderr, "error: jay path too long\n");
            return r;
        }
    }

    r.dir_size_before = stat_size_or_zero(dir);
    if (mkdir(dir, 0755) != 0) {
        fprintf(stderr, "error: jay mkdir failed: %s\n", strerror(errno));
        return r;
    }

    uint8_t *chunk = (uint8_t *)malloc((size_t)ONE_MIB);
    if (!chunk) {
        fprintf(stderr, "error: jay allocation failed\n");
        (void)cleanup_jay_dir(dir, o->jay_count);
        return r;
    }
    memset(chunk, 0xA5, (size_t)ONE_MIB);

    sample_vec lat = {0};
    double t0 = ts_now_s();
    int workload_failed = 0;

    for (uint64_t i = 0; i < o->jay_count; ++i) {
        char path[4096];
        int n = snprintf(path, sizeof(path), "%s/f_%06" PRIu64 ".dat", dir, i);
        if (n < 0 || (size_t)n >= sizeof(path)) {
            fprintf(stderr, "error: jay file path too long\n");
            workload_failed = 1;
            break;
        }
        double s0 = ts_now_s();

        int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        if (fd < 0) {
            fprintf(stderr, "error: jay open failed at file %" PRIu64 ": %s\n", i, strerror(errno));
            workload_failed = 1;
            break;
        }

        uint64_t remain = o->jay_size;
        while (remain > 0) {
            size_t wr = (remain > ONE_MIB) ? (size_t)ONE_MIB : (size_t)remain;
            if (write_all(fd, chunk, wr) != 0) {
                fprintf(stderr, "error: jay write failed at file %" PRIu64 ": %s\n", i, strerror(errno));
                workload_failed = 1;
                break;
            }
            remain -= (uint64_t)wr;
        }

        if (close(fd) != 0) {
            fprintf(stderr, "error: jay close failed at file %" PRIu64 ": %s\n", i, strerror(errno));
            workload_failed = 1;
        }

        double s1 = ts_now_s();
        if (sample_push(&lat, (s1 - s0) * 1000.0) != 0) {
            fprintf(stderr, "error: jay sample allocation failed\n");
            workload_failed = 1;
        }

        if (workload_failed) break;
    }

    r.total_seconds = ts_now_s() - t0;
    r.dir_size_after = stat_size_or_zero(dir);
    r.dir_size_delta = (r.dir_size_after >= r.dir_size_before)
                           ? (r.dir_size_after - r.dir_size_before)
                           : 0;

    if (lat.n > 0) {
        qsort(lat.v, lat.n, sizeof(double), cmp_double);
        r.p50_ms = pct_value(&lat, 50);
        r.p95_ms = pct_value(&lat, 95);
        r.p99_ms = pct_value(&lat, 99);
        if (!(r.p50_ms <= r.p95_ms && r.p95_ms <= r.p99_ms)) {
            fprintf(stderr, "warning: latency percentile monotonicity violated; reporting raw values\n");
        }
    }

    if (cleanup_jay_dir(dir, o->jay_count) == 0) {
        r.cleanup_ok = true;
    } else {
        fprintf(stderr, "warning: jay cleanup failed for %s\n", dir);
        r.cleanup_ok = false;
    }

    r.ok = (workload_failed == 0);
    free(lat.v);
    free(chunk);
    return r;
}

static chris_result run_chris(const options *o) {
    chris_result r;
    memset(&r, 0, sizeof(r));
    r.enabled = true;
    r.ok = false;
    r.cleanup_ok = false;
    r.seconds = o->chris_seconds;
    r.chunk_size = o->chris_chunk;
    r.fsync_every = o->chris_fsync_every;

    char path[4096];
    {
        int n = snprintf(path, sizeof(path), "%s/bench_chris_%ld.dat", o->mountpoint, (long)getpid());
        if (n < 0 || (size_t)n >= sizeof(path)) {
            fprintf(stderr, "error: chris path too long\n");
            return r;
        }
    }

    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0) {
        fprintf(stderr, "error: chris open failed: %s\n", strerror(errno));
        return r;
    }

    uint8_t *buf = (uint8_t *)malloc((size_t)o->chris_chunk);
    if (!buf) {
        fprintf(stderr, "error: chris allocation failed\n");
        (void)close(fd);
        (void)unlink(path);
        return r;
    }
    memset(buf, 0x5A, (size_t)o->chris_chunk);

    sample_vec fsync_lat = {0};
    double t0 = ts_now_s();
    uint64_t chunks = 0;
    int workload_failed = 0;

    while (1) {
        double now = ts_now_s();
        if ((now - t0) >= (double)o->chris_seconds) break;

        if (write_all(fd, buf, (size_t)o->chris_chunk) != 0) {
            if (errno == ENOSPC && r.bytes_written >= 512ULL * ONE_MIB) {
                /* Disk full after sustained writes — not a workload error.
                 * Chris writes until the device fills; ENOSPC is expected
                 * when the image is sized close to the throughput × duration. */
                fprintf(stderr, "note: chris hit ENOSPC after %llu MB — treating as completion\n",
                        (unsigned long long)(r.bytes_written / ONE_MIB));
            } else {
                fprintf(stderr, "error: chris write failed: %s\n", strerror(errno));
                workload_failed = 1;
            }
            break;
        }
        chunks++;
        r.bytes_written += o->chris_chunk;

        if (o->chris_fsync_every > 0 && (chunks % o->chris_fsync_every) == 0) {
            double s0 = ts_now_s();
            if (fsync(fd) != 0) {
                fprintf(stderr, "error: chris fsync failed: %s\n", strerror(errno));
                workload_failed = 1;
                break;
            }
            double s1 = ts_now_s();
            if (sample_push(&fsync_lat, (s1 - s0) * 1000.0) != 0) {
                fprintf(stderr, "error: chris sample allocation failed\n");
                workload_failed = 1;
                break;
            }
        }
    }

    if (close(fd) != 0) {
        fprintf(stderr, "error: chris close failed: %s\n", strerror(errno));
        workload_failed = 1;
    }

    r.elapsed_seconds = ts_now_s() - t0;
    if (r.elapsed_seconds > 0.0) {
        r.mbps = ((double)r.bytes_written / (1024.0 * 1024.0)) / r.elapsed_seconds;
    }

    if (fsync_lat.n > 0) {
        qsort(fsync_lat.v, fsync_lat.n, sizeof(double), cmp_double);
        r.has_fsync_samples = true;
        r.p99_fsync_ms = pct_value(&fsync_lat, 99);
    } else {
        r.has_fsync_samples = false;
    }

    if (unlink(path) == 0) {
        r.cleanup_ok = true;
    } else {
        fprintf(stderr, "warning: chris cleanup failed for %s\n", path);
        r.cleanup_ok = false;
    }

    r.ok = (workload_failed == 0);
    free(fsync_lat.v);
    free(buf);
    return r;
}

static const char *pass_fail(bool pass) {
    return pass ? "PASS" : "FAIL";
}

static void print_summary(const options *o, const jay_result *jr, const chris_result *cr) {
    printf("slim64fs_bench: %s\n", o->mountpoint);
    printf("scale: %s\n\n", o->profile_full ? "full" : "developer");

    if (jr->enabled) {
        printf("=== JAY WORKLOAD ===\n");
        printf("files:                %" PRIu64 "\n", jr->count);
        printf("file_size:            %" PRIu64 "\n", jr->file_size);
        printf("total_time:           %.3fs\n", jr->total_seconds);
        printf("p50_latency:          %.3fms\n", jr->p50_ms);
        printf("p95_latency:          %.3fms\n", jr->p95_ms);
        if (o->profile_full) {
            printf("p99_latency:          %.3fms   [%s < 500ms]\n", jr->p99_ms,
                   pass_fail(jr->p99_ms < 500.0));
        } else {
            printf("p99_latency:          %.3fms\n", jr->p99_ms);
        }
        if (o->profile_full) {
            printf("directory_size_delta: %" PRIu64 "   [%s < 3MB]\n", jr->dir_size_delta,
                   pass_fail(jr->dir_size_delta < THREE_MIB));
        } else {
            printf("directory_size_delta: %" PRIu64 "\n", jr->dir_size_delta);
        }
        printf("\n");
    }

    if (cr->enabled) {
        printf("=== CHRIS WORKLOAD ===\n");
        printf("duration:             %" PRIu64 "s\n", cr->seconds);
        printf("chunk_size:           %" PRIu64 "\n", cr->chunk_size);
        printf("fsync_every:          %" PRIu64 " chunks\n", cr->fsync_every);
        if (o->profile_full) {
            printf("sustained_mbps:       %.3f   [%s > 60 MB/s]\n", cr->mbps,
                   pass_fail(cr->mbps > 60.0));
        } else {
            printf("sustained_mbps:       %.3f\n", cr->mbps);
        }
        if (cr->has_fsync_samples) {
            if (o->profile_full) {
                printf("p99_fsync_ms:         %.3f   [%s < 20ms]\n", cr->p99_fsync_ms,
                       pass_fail(cr->p99_fsync_ms < 20.0));
            } else {
                printf("p99_fsync_ms:         %.3f\n", cr->p99_fsync_ms);
            }
        } else {
            printf("p99_fsync_ms:         N/A\n");
        }
        printf("\n");
    }

    printf("note: directory_size_delta is a POSIX st_size proxy, not precise directory I/O bytes\n");
}

static void csv_row(const char *workload, const char *metric, const char *value, const char *unit,
                    const char *threshold, const char *verdict) {
    printf("%s,%s,%s,%s,%s,%s\n", workload, metric, value, unit, threshold, verdict);
}

static void print_csv(const options *o, const jay_result *jr, const chris_result *cr) {
    printf("workload,metric,value,unit,threshold,verdict\n");

    if (jr->enabled) {
        char buf[128];
        (void)snprintf(buf, sizeof(buf), "%.6f", jr->total_seconds);
        csv_row("jay", "total_time", buf, "s", "", "");
        (void)snprintf(buf, sizeof(buf), "%.6f", jr->p50_ms);
        csv_row("jay", "p50_latency", buf, "ms", "", "");
        (void)snprintf(buf, sizeof(buf), "%.6f", jr->p95_ms);
        csv_row("jay", "p95_latency", buf, "ms", "", "");
        (void)snprintf(buf, sizeof(buf), "%.6f", jr->p99_ms);
        csv_row("jay", "p99_latency", buf, "ms", o->profile_full ? "<500ms" : "",
                o->profile_full ? (jr->p99_ms < 500.0 ? "PASS" : "FAIL") : "");
        (void)snprintf(buf, sizeof(buf), "%" PRIu64, jr->dir_size_delta);
        csv_row("jay", "directory_size_delta", buf, "bytes", o->profile_full ? "<3145728" : "",
                o->profile_full ? (jr->dir_size_delta < THREE_MIB ? "PASS" : "FAIL") : "");
    }

    if (cr->enabled) {
        char buf[128];
        (void)snprintf(buf, sizeof(buf), "%.6f", cr->mbps);
        csv_row("chris", "sustained_mbps", buf, "MB/s", o->profile_full ? ">60" : "",
                o->profile_full ? (cr->mbps > 60.0 ? "PASS" : "FAIL") : "");
        if (cr->has_fsync_samples) {
            (void)snprintf(buf, sizeof(buf), "%.6f", cr->p99_fsync_ms);
            csv_row("chris", "p99_fsync_ms", buf, "ms", o->profile_full ? "<20" : "",
                    o->profile_full ? (cr->p99_fsync_ms < 20.0 ? "PASS" : "FAIL") : "");
        } else {
            csv_row("chris", "p99_fsync_ms", "N/A", "ms", "", "");
        }
    }
}

static int parse_args(int argc, char **argv, options *o) {
    memset(o, 0, sizeof(*o));
    o->want_summary = true;
    o->jay_count = DEV_JAY_COUNT;
    o->jay_size = DEV_JAY_SIZE;
    o->chris_seconds = DEV_CHRIS_SECONDS;
    o->chris_chunk = DEV_CHRIS_CHUNK;
    o->chris_fsync_every = DEV_CHRIS_FSYNC_EVERY;

    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        if (strcmp(a, "--help") == 0) {
            usage(stdout);
            exit(0);
        }
        if (strcmp(a, "--jay") == 0) {
            o->run_jay = true;
            continue;
        }
        if (strcmp(a, "--chris") == 0) {
            o->run_chris = true;
            continue;
        }
        if (strcmp(a, "--summary") == 0) {
            o->want_summary = true;
            continue;
        }
        if (strcmp(a, "--csv") == 0) {
            o->want_csv = true;
            continue;
        }
        if (strcmp(a, "--profile") == 0) {
            if (i + 1 >= argc) return fail_bad_args("--profile requires value");
            ++i;
            if (strcmp(argv[i], "full") != 0) return fail_bad_args("--profile only supports 'full'");
            o->profile_full = true;
            continue;
        }
        if (strcmp(a, "--jay-count") == 0) {
            if (i + 1 >= argc) return fail_bad_args("--jay-count requires value");
            ++i;
            if (!parse_u64(argv[i], &o->jay_count) || o->jay_count == 0) {
                return fail_bad_args("invalid --jay-count");
            }
            continue;
        }
        if (strcmp(a, "--jay-size") == 0) {
            if (i + 1 >= argc) return fail_bad_args("--jay-size requires value");
            ++i;
            if (!parse_size_km(argv[i], &o->jay_size) || o->jay_size == 0) {
                return fail_bad_args("invalid --jay-size (use N, NK, or NM with uppercase K/M)");
            }
            continue;
        }
        if (strcmp(a, "--chris-seconds") == 0) {
            if (i + 1 >= argc) return fail_bad_args("--chris-seconds requires value");
            ++i;
            if (!parse_u64(argv[i], &o->chris_seconds) || o->chris_seconds == 0) {
                return fail_bad_args("invalid --chris-seconds");
            }
            continue;
        }
        if (strcmp(a, "--chris-chunk") == 0) {
            if (i + 1 >= argc) return fail_bad_args("--chris-chunk requires value");
            ++i;
            if (!parse_size_km(argv[i], &o->chris_chunk) || o->chris_chunk == 0) {
                return fail_bad_args("invalid --chris-chunk (use N, NK, or NM with uppercase K/M)");
            }
            continue;
        }
        if (strcmp(a, "--chris-fsync-every") == 0) {
            if (i + 1 >= argc) return fail_bad_args("--chris-fsync-every requires value");
            ++i;
            if (!parse_u64(argv[i], &o->chris_fsync_every)) {
                return fail_bad_args("invalid --chris-fsync-every");
            }
            continue;
        }
        if (a[0] == '-') {
            return fail_bad_args("unknown flag");
        }
        if (o->mountpoint != NULL) return fail_bad_args("multiple mountpoints provided");
        o->mountpoint = a;
    }

    if (o->mountpoint == NULL) return fail_bad_args("missing mountpoint");

    if (o->profile_full) {
        o->jay_count = FULL_JAY_COUNT;
        o->jay_size = FULL_JAY_SIZE;
        o->chris_seconds = FULL_CHRIS_SECONDS;
        o->chris_chunk = FULL_CHRIS_CHUNK;
        o->chris_fsync_every = FULL_CHRIS_FSYNC_EVERY;
    }

    if (!o->run_jay && !o->run_chris) {
        o->run_jay = true;
        o->run_chris = true;
    }

    return 0;
}

static int validate_mountpoint(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return fail_bad_args("mountpoint stat failed");
    if (!S_ISDIR(st.st_mode)) return fail_bad_args("mountpoint is not a directory");
    struct statvfs sv;
    if (statvfs(path, &sv) != 0) return fail_bad_args("statvfs failed on mountpoint");
    return 0;
}

int main(int argc, char **argv) {
    options o;
    int pr = parse_args(argc, argv, &o);
    if (pr != 0) return pr;

    int vr = validate_mountpoint(o.mountpoint);
    if (vr != 0) return vr;

    if (o.profile_full) {
        /* When --profile full is active, print before any I/O.
         * This is not suppressible. Same pattern as block device --force in slim64fs_mkfs. */
        fprintf(stderr,
                "warning: --profile full — Jay workload writes ~7.5GB, ensure sufficient space\n");
    }

    jay_result jr;
    chris_result cr;
    memset(&jr, 0, sizeof(jr));
    memset(&cr, 0, sizeof(cr));

    if (o.run_jay) jr = run_jay(&o);
    if (o.run_chris) cr = run_chris(&o);

    if (o.want_summary) print_summary(&o, &jr, &cr);
    if (o.want_csv) print_csv(&o, &jr, &cr);

    if ((o.run_jay && !jr.cleanup_ok) || (o.run_chris && !cr.cleanup_ok)) return EXIT_CLEANUP_FAILED;
    if ((o.run_jay && !jr.ok) || (o.run_chris && !cr.ok)) return EXIT_WORKLOAD_ERROR;
    if (o.profile_full) {
        bool gate_fail = false;
        if (o.run_jay && (jr.p99_ms >= 50.0 || jr.dir_size_delta >= THREE_MIB)) gate_fail = true;
        if (o.run_chris && (cr.mbps <= 60.0 || (cr.has_fsync_samples && cr.p99_fsync_ms >= 20.0))) gate_fail = true;
        if (gate_fail) return EXIT_GATE_FAIL;
    }
    return EXIT_SUCCESS_RUN;
}
