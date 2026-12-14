// SPDX-License-Identifier: MIT
/* Exercise the real callbacks without a mount. Run under Helgrind. */
#define FUSE_USE_VERSION 35
#include <fuse.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>

static struct fuse_context caller;
static int run_workers(const struct fuse_operations *ops, void *data);

#undef fuse_main
#define fuse_main(argc, argv, ops, data) run_workers(ops, data)
#define fuse_get_context() (&caller)
#define main driver_main
#include "../src/slim64_fuse.c"
#undef main

/* One operation per thread. Taking the VFS lock again could order the
 * first thread's post-unlock logging before another thread's first call. */
static void *worker(void *arg) {
    int *result = arg;
    switch (*result) {
    case 0: *result = s64_ops.unlink("/missing"); break;
    case 1: *result = s64_ops.rmdir("/missing"); break;
    default: *result = s64_ops.rename("/missing", "/other", 0); break;
    }
    return NULL;
}

static int run_workers(const struct fuse_operations *ops, void *data) {
    pthread_t threads[4];
    int results[] = {0, 1, 2, 0};
    caller.private_data = data;
    caller.pid = getpid();
    int failed = 0;
    size_t n = 0;
    for (; n < 4; n++) {
        if (pthread_create(&threads[n], NULL, worker, &results[n]) != 0) {
            failed = 1;
            break;
        }
    }
    while (n) {
        n--;
        if (pthread_join(threads[n], NULL) != 0) abort();
        if (results[n] != -ENOENT) failed = 1;
    }
    ops->destroy(data);
    return failed;
}

int main(int argc, char **argv) {
    if (argc != 2) return 1;
    char *args[] = {"slim64fs-fuse", argv[1], ".", NULL};
    return driver_main(3, args);
}
