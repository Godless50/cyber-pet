/* Tiny self-contained test helpers (no framework, no downloads). */
#ifndef CP_TEST_UTIL_H
#define CP_TEST_UTIL_H

#include <stdint.h>
#include <stdio.h>

static int g_checks;
static int g_failures;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        g_checks++;                                                                    \
        if (!(cond)) {                                                                 \
            g_failures++;                                                              \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);   \
        }                                                                              \
    } while (0)

#define CHECK_EQ(a, b)                                                                 \
    do {                                                                               \
        long long va_ = (long long)(a);                                                \
        long long vb_ = (long long)(b);                                                \
        g_checks++;                                                                    \
        if (va_ != vb_) {                                                              \
            g_failures++;                                                              \
            fprintf(stderr, "%s:%d: CHECK_EQ failed: %s (%lld) != %s (%lld)\n", __FILE__, \
                    __LINE__, #a, va_, #b, vb_);                                       \
        }                                                                              \
    } while (0)

/* Aborts the current test function on failure (used where continuing would be meaningless). */
#define REQUIRE(cond)                                                                  \
    do {                                                                               \
        g_checks++;                                                                    \
        if (!(cond)) {                                                                 \
            g_failures++;                                                              \
            fprintf(stderr, "%s:%d: REQUIRE failed: %s\n", __FILE__, __LINE__, #cond); \
            return;                                                                    \
        }                                                                              \
    } while (0)

#define RUN(fn)                                                                        \
    do {                                                                               \
        int before_ = g_failures;                                                      \
        fn();                                                                          \
        printf("%-58s %s\n", #fn, g_failures == before_ ? "ok" : "FAILED");            \
    } while (0)

static inline int test_summary(const char *name)
{
    printf("%s: %d checks, %d failures\n", name, g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}

static inline float fabsf_local(float v)
{
    return v < 0.0f ? -v : v;
}

/* Deterministic PRNG for property tests. */
static inline uint32_t test_rand(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static inline int32_t test_rand_range(uint32_t *state, int32_t lo, int32_t hi)
{
    uint32_t span = (uint32_t)(hi - lo) + 1u;
    return lo + (int32_t)(test_rand(state) % span);
}

#endif
