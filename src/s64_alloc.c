// SPDX-License-Identifier: MIT

#include <stdlib.h>
#include <string.h>

#include "s64_alloc.h"

static int s64_extent_vec_reserve(s64_extent_vec *v, uint32_t new_cap) {
    if (new_cap <= v->cap) {
        return 0;
    }
    s64_extent *nv = (s64_extent *)realloc(v->v, (size_t)new_cap * sizeof(s64_extent));
    if (!nv) {
        return -1;
    }
    v->v   = nv;
    v->cap = new_cap;
    return 0;
}

void s64_alloc_init(s64_alloc *a) {
    if (!a) return;
    a->seqno = 0;
    a->exts.v   = NULL;
    a->exts.len = 0;
    a->exts.cap = 0;
}

void s64_alloc_free(s64_alloc *a) {
    if (!a) return;
    free(a->exts.v);
    a->exts.v   = NULL;
    a->exts.len = 0;
    a->exts.cap = 0;
}

int s64_alloc_append(s64_alloc *a, uint64_t L, uint64_t P, uint64_t n) {
    if (!a || n == 0) return -1;

    /* Naive append, no coalescing for this demo. */
    if (a->exts.len == a->exts.cap) {
        uint32_t new_cap = a->exts.cap ? a->exts.cap * 2U : 4U;
        if (s64_extent_vec_reserve(&a->exts, new_cap) != 0) {
            return -1;
        }
    }

    s64_extent *e = &a->exts.v[a->exts.len++];
    e->L = L;
    e->P = P;
    e->n = n;
    a->seqno++;
    return 0;
}

void s64_alloc_truncate_all(s64_alloc *a) {
    if (!a) return;
    a->exts.len = 0;
    a->seqno++;
}

int s64_alloc_l2p(const s64_alloc *a, uint64_t L, uint64_t *P_out) {
    if (!a || !P_out) return -1;
    for (uint32_t i = 0; i < a->exts.len; ++i) {
        const s64_extent *e = &a->exts.v[i];
        if (L >= e->L && L < e->L + e->n) {
            *P_out = e->P + (L - e->L);
            return 0;
        }
    }
    return -1;
}

s64_alloc_stats s64_alloc_get_stats(const s64_alloc *a) {
    s64_alloc_stats st;
    st.extent_count = a ? a->exts.len : 0;
    st.reserved     = 0;
    return st;
}
