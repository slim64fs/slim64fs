#ifndef S64_DEBUG_H
#define S64_DEBUG_H

#include <stdio.h>
#include <stdlib.h>

/*
 * Diagnostic stderr, silent unless S64_DEBUG is set in the environment.
 *
 * Slim64FS communicates outcomes via return codes / errno; stderr is purely
 * for a human debugging a mount. Keeping it off by default makes a mounted
 * filesystem quiet under normal workloads (race-to-idle: no per-op noise).
 * The env check is cached on first use, so this is near-free on hot paths.
 *
 * Test fault-injection and the few self-gated helpers (S64_DEBUG_OPS,
 * S64_OPEN_DEBUG, S64_CRASH_*) keep their own switches and are not routed
 * through this macro.
 */
static inline int s64_debug_enabled(void) {
    static _Atomic int cached = -1;
    if (cached < 0) cached = (getenv("S64_DEBUG") != NULL) ? 1 : 0;
    return cached;
}

#define S64_DBG(...)                                  \
    do {                                              \
        if (s64_debug_enabled()) {                    \
            fprintf(stderr, __VA_ARGS__);             \
        }                                             \
    } while (0)

#endif /* S64_DEBUG_H */
