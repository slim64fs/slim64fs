// SPDX-License-Identifier: MIT

#include <stdint.h>
#include <stddef.h>
#include <pthread.h>

#include "s64_crc32c.h"

/* Castagnoli polynomial (reversed) for CRC32C. */
#define S64_CRC32C_POLY 0x82F63B78u

/* ------------------------------------------------------------
 * Software CRC32C: slice-by-4 lookup tables (4-way tables).
 * ------------------------------------------------------------
 * This replaces the bit-at-a-time implementation with a table-driven
 * approach that is typically much faster for larger inputs.
 */
static uint32_t s64_crc32c_tbl[4][256];
static pthread_once_t s64_crc32c_tbl_once = PTHREAD_ONCE_INIT;

static void s64_crc32c_init_tbl_once(void) {
    /* Table 0: CRC of single byte. */
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int b = 0; b < 8; ++b) {
            uint32_t mask = (uint32_t)-(int32_t)(c & 1u);
            c = (c >> 1) ^ (S64_CRC32C_POLY & mask);
        }
        s64_crc32c_tbl[0][i] = c;
    }

    /* Tables 1..3: pre-computed shifts for slice-by-4. */
    for (int t = 1; t < 4; ++t) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t prev = s64_crc32c_tbl[t - 1][i];
            s64_crc32c_tbl[t][i] = (prev >> 8) ^ s64_crc32c_tbl[0][prev & 0xffu];
        }
    }
}

static void s64_crc32c_init_tbl_if_needed(void) {
    (void)pthread_once(&s64_crc32c_tbl_once, s64_crc32c_init_tbl_once);
}

uint32_t s64_crc32c_sw(uint32_t crc, const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    uint32_t c = crc ^ 0xFFFFFFFFu;

    s64_crc32c_init_tbl_if_needed();

    /* Process 4 bytes at a time (slice-by-4). */
    while (len >= 4) {
        uint32_t d0 = (uint32_t)p[0];
        uint32_t d1 = (uint32_t)p[1];
        uint32_t d2 = (uint32_t)p[2];
        uint32_t d3 = (uint32_t)p[3];

        c =
            s64_crc32c_tbl[3][(c ^ d0) & 0xffu] ^
            s64_crc32c_tbl[2][((c >> 8)  ^ d1) & 0xffu] ^
            s64_crc32c_tbl[1][((c >> 16) ^ d2) & 0xffu] ^
            s64_crc32c_tbl[0][((c >> 24) ^ d3) & 0xffu];

        p += 4;
        len -= 4;
    }

    /* Tail bytes. */
    while (len > 0) {
        uint32_t b = (uint32_t)*p++;
        c = (c >> 8) ^ s64_crc32c_tbl[0][(c ^ b) & 0xffu];
        --len;
    }

    return c ^ 0xFFFFFFFFu;
}

/*
 * Hardware CRC32C (Castagnoli).
 *
 * The hardware path is compiled with a function-level target attribute rather
 * than a global -msse4.2, so it is always present in the binary and selected
 * at RUNTIME via __builtin_cpu_supports. This is deliberate: gating it behind
 * a compile-time #if defined(__SSE4_2__) (the previous design) meant the
 * default build — which does not pass -msse4.2 — compiled the hardware path
 * out entirely and every CRC ran in software. Runtime dispatch keeps a single
 * portable binary that uses the CRC instruction wherever the CPU has it and
 * falls back to the slice-by-4 table elsewhere (old x86, non-x86).
 */
#if defined(__x86_64__) || defined(__i386__)
#include <nmmintrin.h>

#if defined(__GNUC__) || defined(__clang__)
#define S64_CRC32C_HAVE_HW 1
__attribute__((target("sse4.2")))
static uint32_t s64_crc32c_hw_impl(uint32_t crc, const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    crc ^= 0xFFFFFFFFu;

    /* Process 8 bytes at a time when possible. */
    while (len >= sizeof(uint64_t)) {
        uint64_t v;
        __builtin_memcpy(&v, p, sizeof(v));
        crc = (uint32_t)_mm_crc32_u64((uint64_t)crc, v);
        p   += sizeof(uint64_t);
        len -= sizeof(uint64_t);
    }

    /* Tail bytes. */
    while (len > 0) {
        crc = _mm_crc32_u8((uint32_t)crc, *p++);
        --len;
    }

    crc ^= 0xFFFFFFFFu;
    return crc;
}

static int s64_crc32c_have_hw(void) {
    return __builtin_cpu_supports("sse4.2");
}
#endif
#endif

#ifndef S64_CRC32C_HAVE_HW
#define S64_CRC32C_HAVE_HW 0
static int s64_crc32c_have_hw(void) {
    return 0;
}
static uint32_t s64_crc32c_hw_impl(uint32_t crc, const void *data, size_t len) {
    return s64_crc32c_sw(crc, data, len);
}
#endif

/* Public hw entry point: honours runtime CPU support, falls back to software. */
uint32_t s64_crc32c_hw(uint32_t crc, const void *data, size_t len) {
    if (S64_CRC32C_HAVE_HW && s64_crc32c_have_hw()) {
        return s64_crc32c_hw_impl(crc, data, len);
    }
    return s64_crc32c_sw(crc, data, len);
}

/* Cached dispatch decision (-1 = unknown, 0 = software, 1 = hardware).
 * Concurrent first calls can publish the same decision independently. */
static _Atomic int s64_crc32c_use_hw = -1;

static int s64_crc32c_dispatch_hw(void) {
    int d = s64_crc32c_use_hw;
    if (d < 0) {
        d = (S64_CRC32C_HAVE_HW && s64_crc32c_have_hw()) ? 1 : 0;
        s64_crc32c_use_hw = d;
    }
    return d;
}

const char *s64_crc32c_impl_name(void) {
    return s64_crc32c_dispatch_hw() ? "hw-crc32c (sse4.2)" : "sw-crc32c (slice-by-4)";
}

uint32_t s64_crc32c(uint32_t crc, const void *data, size_t len) {
    if (s64_crc32c_dispatch_hw()) {
        return s64_crc32c_hw_impl(crc, data, len);
    }
    return s64_crc32c_sw(crc, data, len);
}
