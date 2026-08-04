#include <dlfcn.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if (defined(__x86_64__) || defined(__i386__)) && defined(__GNUC__)
#include <cpuid.h>
#include <x86intrin.h>
#endif

#include "s64_crc32c.h"

typedef uint32_t (*crc32c_fn_t)(uint32_t, const void *, size_t);

static int cpu_supports_sse42(void) {
#if (defined(__x86_64__) || defined(__i386__)) && defined(__GNUC__)
    unsigned int eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
    if (__get_cpuid(1u, &eax, &ebx, &ecx, &edx) == 0) return 0;
    return (ecx & bit_SSE4_2) ? 1 : 0;
#else
    return 0;
#endif
}

static int probe_android_crc32c(crc32c_fn_t *out_fn, void **out_handle) {
    static const char *libs[] = {
        "libandroid_crypt.so",
        "libandroid-crypt.so",
        "libcrypto.so",
        "libcrypto.so.3"
    };
    static const char *syms[] = {
        "android_crc32c",
        "crc32c",
        "CRYPTO_crc32c"
    };

    for (size_t i = 0; i < sizeof(libs) / sizeof(libs[0]); ++i) {
        void *h = dlopen(libs[i], RTLD_NOW | RTLD_LOCAL);
        if (!h) continue;
        for (size_t j = 0; j < sizeof(syms) / sizeof(syms[0]); ++j) {
            void *sym = dlsym(h, syms[j]);
            if (sym) {
                crc32c_fn_t fn = NULL;
                memcpy(&fn, &sym, sizeof(fn));
                *out_fn = fn;
                *out_handle = h;
                return 1;
            }
        }
        dlclose(h);
    }
    return 0;
}

static int lane_report(const char *lane, uint32_t got, uint32_t expected) {
    int pass = (got == expected);
    printf("%s: expected value: 0x%08" PRIX32 " obtained value: 0x%08" PRIX32 " %s\n",
           lane, expected, got, pass ? "PASS" : "FAIL");
    return pass;
}

#if (defined(__x86_64__) || defined(__i386__)) && defined(__GNUC__)
static uint64_t rdtsc_ordered_begin(void) {
    unsigned int aux = 0u;
    (void)aux;
    return __rdtscp(&aux);
}

static uint64_t rdtsc_ordered_end(void) {
    unsigned int aux = 0u;
    uint64_t t = __rdtscp(&aux);
    _mm_lfence();
    return t;
}
#endif

static void run_bench(const char *lane, crc32c_fn_t fn, const uint8_t *buf, size_t len, int rounds) {
    volatile uint32_t sink = 0u;
#if (defined(__x86_64__) || defined(__i386__)) && defined(__GNUC__)
    uint64_t c0 = rdtsc_ordered_begin();
    for (int i = 0; i < rounds; ++i) sink ^= fn(0u, buf, len);
    uint64_t c1 = rdtsc_ordered_end();
    uint64_t cycles = c1 - c0;
    double cpb = (double)cycles / (double)(len * (size_t)rounds);
    printf("%s BENCH: bytes=%zu rounds=%d cycles=%" PRIu64 " cycles/byte=%.4f checksum=0x%08" PRIX32 "\n",
           lane, len, rounds, cycles, cpb, (uint32_t)sink);
#else
    struct timespec ts0, ts1;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts0);
    for (int i = 0; i < rounds; ++i) sink ^= fn(0u, buf, len);
    (void)clock_gettime(CLOCK_MONOTONIC, &ts1);
    uint64_t n0 = (uint64_t)ts0.tv_sec * 1000000000ull + (uint64_t)ts0.tv_nsec;
    uint64_t n1 = (uint64_t)ts1.tv_sec * 1000000000ull + (uint64_t)ts1.tv_nsec;
    uint64_t ns = n1 - n0;
    double ns_per_byte = (double)ns / (double)(len * (size_t)rounds);
    printf("%s BENCH: bytes=%zu rounds=%d time_ns=%" PRIu64 " ns/byte=%.4f checksum=0x%08" PRIX32 " (cycle counter unavailable)\n",
           lane, len, rounds, ns, ns_per_byte, (uint32_t)sink);
#endif
}

int main(void) {
    const char *s = "123456789";
    const uint32_t expected = 0xE3069283u;
    const size_t len = strlen(s);
    const size_t bench_len = 1u << 20; /* 1 MiB */
    const int bench_rounds = 256;
    int ok = 1;
    uint8_t *bench_buf = (uint8_t *)malloc(bench_len);

    if (!bench_buf) {
        fprintf(stderr, "ERROR: failed to allocate benchmark buffer\n");
        return 2;
    }
    for (size_t i = 0; i < bench_len; ++i) bench_buf[i] = (uint8_t)((i * 131u + 17u) & 0xffu);

    printf("known and expected value: 0x%08" PRIX32 "\n", expected);
    printf("input string: \"%s\" (len=%zu)\n", s, len);

    {
        uint32_t sw = s64_crc32c_sw(0u, s, len);
        if (!lane_report("SOFTWARE", sw, expected)) ok = 0;
        run_bench("SOFTWARE", s64_crc32c_sw, bench_buf, bench_len, bench_rounds);
    }

    if (cpu_supports_sse42()) {
        uint32_t hw = s64_crc32c_hw(0u, s, len);
        if (!lane_report("SSE", hw, expected)) ok = 0;
        run_bench("SSE", s64_crc32c_hw, bench_buf, bench_len, bench_rounds);
    } else {
        printf("SSE - UNDETECTED\n");
    }

    {
        crc32c_fn_t android_fn = NULL;
        void *handle = NULL;
        if (probe_android_crc32c(&android_fn, &handle)) {
            uint32_t a = android_fn(0u, s, len);
            if (!lane_report("ANDROID", a, expected)) ok = 0;
            run_bench("ANDROID", android_fn, bench_buf, bench_len, bench_rounds);
            dlclose(handle);
        } else {
            printf("ANDROID - UNDETECTED\n");
        }
    }

    free(bench_buf);
    return ok ? 0 : 1;
}
