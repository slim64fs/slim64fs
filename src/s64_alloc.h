// SPDX-License-Identifier: MIT
#ifndef S64_ALLOC_H
#define S64_ALLOC_H

#include <stdint.h>

typedef struct s64_extent {
    uint64_t L;
    uint64_t P;
    uint64_t n;
} s64_extent;

typedef struct s64_extent_vec {
    s64_extent *v;
    uint32_t len;
    uint32_t cap;
} s64_extent_vec;

typedef struct s64_alloc {
    uint64_t seqno;
    s64_extent_vec exts;
} s64_alloc;

typedef struct s64_alloc_stats {
    uint32_t extent_count;
    uint32_t reserved;
} s64_alloc_stats;

void s64_alloc_init(s64_alloc *a);
void s64_alloc_free(s64_alloc *a);
int s64_alloc_append(s64_alloc *a, uint64_t L, uint64_t P, uint64_t n);
void s64_alloc_truncate_all(s64_alloc *a);
int s64_alloc_l2p(const s64_alloc *a, uint64_t L, uint64_t *P_out);
s64_alloc_stats s64_alloc_get_stats(const s64_alloc *a);

#endif
