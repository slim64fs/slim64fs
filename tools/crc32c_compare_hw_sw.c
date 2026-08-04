// SPDX-License-Identifier: MIT
// tools/crc32c_compare_hw_sw.c
//
// Compile (repo root):
// gcc -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700
//   -std=c11 -Wall -Wextra -O2 -msse4.2 -I./src
//   src/s64_crc32c.c tools/crc32c_compare_hw_sw.c
//   -o /tmp/crc32c_compare && /tmp/crc32c_compare

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

#ifdef __x86_64__
#include <cpuid.h>
#endif

// Production function signatures — do NOT reimplement
uint32_t s64_crc32c_sw(uint32_t crc, const void *data, size_t len);
uint32_t s64_crc32c_hw(uint32_t crc, const void *data, size_t len);
uint32_t s64_crc32c(uint32_t crc, const void *data, size_t len);

#ifdef __x86_64__
static int cpu_supports_sse42(void) {
    unsigned int eax, ebx, ecx, edx;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) return 0;
    return (ecx & bit_SSE4_2) != 0;
}
#else
static int cpu_supports_sse42(void) { return 0; }
#endif

static int hw_available = 0;

static void test_case(const char *label, const uint8_t *data, size_t len,
                      uint32_t expected) {
    uint32_t sw  = s64_crc32c_sw(0, data, len);
    uint32_t dis = s64_crc32c(0, data, len);

    printf("=== %s ===\n", label);
    printf("len         : %zu\n", len);
    printf("expected    : 0x%08X\n", expected);
    printf("SW CRC32C   : 0x%08X  %s\n", sw,
           sw == expected ? "PASS" : "FAIL ❌");
    printf("dispatcher  : 0x%08X  %s\n", dis,
           dis == expected ? "PASS" : "FAIL ❌");

    if (sw != expected) {
        printf("SW MISMATCH ❌\n\n");
        exit(1);
    }
    if (dis != expected) {
        printf("DISPATCHER MISMATCH ❌\n\n");
        exit(1);
    }

    if (hw_available) {
        uint32_t hw = s64_crc32c_hw(0, data, len);
        printf("HW CRC32C   : 0x%08X  %s\n", hw,
               hw == expected ? "PASS" : "FAIL ❌");
        if (hw != expected) {
            printf("HW MISMATCH ❌\n\n");
            exit(1);
        }
        if (sw != hw) {
            printf("SW != HW ❌\n\n");
            exit(1);
        }
    } else {
        printf("HW CRC32C   : skipped (no SSE4.2)\n");
    }

    printf("PASS ✅\n\n");
}

static void incremental_test(void) {
    printf("=== Incremental vs single-pass ===\n");

    const uint8_t data[] = "the quick brown fox jumps over the lazy dog";
    size_t len = sizeof(data) - 1;

    uint32_t single = s64_crc32c_sw(0, data, len);

    // Split at arbitrary boundary
    size_t split = 17;
    uint32_t part1 = s64_crc32c_sw(0, data, split);
    uint32_t part2 = s64_crc32c_sw(part1, data + split, len - split);

    printf("single-pass : 0x%08X\n", single);
    printf("incremental : 0x%08X\n", part2);

    if (single != part2) {
        printf("INCREMENTAL MISMATCH ❌\n\n");
        exit(1);
    }
    printf("PASS ✅\n\n");
}

static void random_fuzz(int count) {
    printf("=== Random fuzz SW vs HW (%d cases) ===\n", count);

    if (!hw_available) {
        printf("skipped (no SSE4.2)\n\n");
        return;
    }

    for (int i = 0; i < count; i++) {
        size_t len = (size_t)rand() % 1024;
        uint8_t *buf = NULL;

        if (len > 0) {
            buf = malloc(len);
            if (!buf) {
                printf("malloc failed\n");
                exit(1);
            }
            for (size_t j = 0; j < len; j++) {
                buf[j] = (uint8_t)(rand() & 0xFF);
            }
        }

        uint32_t sw = s64_crc32c_sw(0, buf ? buf : (uint8_t *)"", len);
        uint32_t hw = s64_crc32c_hw(0, buf ? buf : (uint8_t *)"", len);

        if (sw != hw) {
            printf("Fuzz mismatch at case %d len=%zu\n", i, (size_t)len);
            printf("SW: 0x%08X  HW: 0x%08X\n", sw, hw);
            free(buf);
            exit(1);
        }

        free(buf);
    }

    printf("Fuzz OK ✅\n\n");
}

int main(void) {
    srand(12345);

    hw_available = cpu_supports_sse42();

    printf("CRC32C HW vs SW comparison\n");
    printf("==========================\n");
    printf("SSE4.2 available: %s\n\n", hw_available ? "YES" : "NO");

    // Known-answer tests — expected values are universal CRC32C constants
    test_case("canonical 123456789",
              (const uint8_t *)"123456789", 9,
              0xE3069283u);

    test_case("hello world",
              (const uint8_t *)"hello world", 11,
              0xC99465AAu);

    test_case("abc",
              (const uint8_t *)"abc", 3,
              0x364B3FB7u);

    test_case("single byte a",
              (const uint8_t *)"a", 1,
              0xC1D04330u);

    test_case("empty string",
              (const uint8_t *)"", 0,
              0x00000000u);

    // Unaligned buffer
    const char *str = "unaligned-test-buffer";
    test_case("unaligned offset +1",
              (const uint8_t *)(str + 1), strlen(str) - 1,
              s64_crc32c_sw(0, (const uint8_t *)(str + 1), strlen(str) - 1));

    // Incremental chaining
    incremental_test();

    // Random fuzz SW vs HW
    random_fuzz(10000);

    printf("ALL TESTS PASSED ✅\n");
    return 0;
}
