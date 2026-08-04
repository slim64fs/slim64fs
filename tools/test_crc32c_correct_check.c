// SPDX-License-Identifier: MIT
/*
 * tools/test_crc32c_correct_check.c
 *
 * Compile (from repo root):
 * gcc -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 \
 *   -std=c11 -Wall -Wextra -g -O1 \
 *   -fsanitize=address,undefined \
 *   -I./src \
 *   src/s64_crc32c.c tools/test_crc32c_correct_check.c \
 *   -o /tmp/test_crc32c_asan
 *
 * Run:
 * /tmp/test_crc32c_asan
 *
 * Expected:
 * CRC32C("123456789") = 0xE3069283
 */

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <inttypes.h>

#include "s64_crc32c.h"

// If you have an incremental API, uncomment and adapt:
// uint32_t s64_crc32c_update(uint32_t crc, const void *data, size_t len);

static void print_hex(const uint8_t *buf, size_t len) {
    printf("    data (hex): ");
    for (size_t i = 0; i < len; i++) {
        printf("%02x", buf[i]);
        if (i + 1 < len) printf(" ");
    }
    printf("\n");
}

static int run_single_test(const char *label,
                           const uint8_t *data,
                           size_t len,
                           uint32_t expected) {
    uint32_t seed = 0u;
    uint32_t crc = s64_crc32c(seed, data, len);

    printf("=== Test: %s ===\n", label);
    printf("    seed        : 0x%08" PRIX32 "\n", seed);
    printf("    length      : %zu\n", len);
    print_hex(data, len);
    printf("    computed CRC: 0x%08" PRIX32 "\n", crc);
    printf("    expected CRC: 0x%08" PRIX32 "\n", expected);

    if (crc != expected) {
        printf("    RESULT      : FAIL ❌\n\n");
        return 1;
    } else {
        printf("    RESULT      : PASS ✅\n\n");
        return 0;
    }
}

int main(void) {
    int failures = 0;

    printf("CRC32C correctness check (software implementation)\n");
    printf("=================================================\n\n");

    // Canonical test vector
    const char *tv = "123456789";
    const uint32_t expected_tv = 0xE3069283;

    failures += run_single_test("canonical \"123456789\"",
                               (const uint8_t *)tv,
                               strlen(tv),
                               expected_tv);

    // Additional sanity checks
    const char *hello = "hello world";
    failures += run_single_test("\"hello world\"",
                               (const uint8_t *)hello,
                               strlen(hello),
                               0xC99465AA);

    const char *abc = "abc";
    failures += run_single_test("\"abc\"",
                               (const uint8_t *)abc,
                               strlen(abc),
                               0x364B3FB7);

    const char *a = "a";
    failures += run_single_test("\"a\"",
                               (const uint8_t *)a,
                               strlen(a),
                               0xC1D04330);

    // Empty buffer
    const uint8_t empty[] = {};
    failures += run_single_test("empty",
                               empty,
                               0,
                               0x00000000);

    // Chunking test (only if incremental API exists)
#ifdef HAS_S64_CRC32C_UPDATE
    {
        printf("=== Chunking test ===\n");
        const uint8_t *buf = (const uint8_t *)"123456789";
        size_t len = 9;

        uint32_t full = s64_crc32c(buf, len);

        uint32_t part = 0;
        part = s64_crc32c_update(part, buf, 4);
        part = s64_crc32c_update(part, buf + 4, len - 4);

        printf("    full CRC     : 0x%08" PRIX32 "\n", full);
        printf("    chunked CRC  : 0x%08" PRIX32 "\n", part);

        if (full != part) {
            printf("    RESULT       : FAIL ❌ (chunk mismatch)\n\n");
            failures++;
        } else {
            printf("    RESULT       : PASS ✅\n\n");
        }
    }
#endif

    printf("=================================================\n");
    if (failures == 0) {
        printf("ALL TESTS PASSED ✅\n");
        return 0;
    } else {
        printf("FAILURES: %d ❌\n", failures);
        return 1;
    }
}
