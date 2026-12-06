/* Tiny self-contained test helpers (no framework, no downloads). Same style as cp_control/host. */
#ifndef CPH_TEST_UTIL_H
#define CPH_TEST_UTIL_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>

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

#define CHECK_STR(a, b)                                                                \
    do {                                                                               \
        const char *sa_ = (a);                                                         \
        const char *sb_ = (b);                                                         \
        g_checks++;                                                                    \
        if (sa_ == NULL || sb_ == NULL || strcmp(sa_, sb_) != 0) {                     \
            g_failures++;                                                              \
            fprintf(stderr, "%s:%d: CHECK_STR failed: %s (\"%s\") != %s (\"%s\")\n",   \
                    __FILE__, __LINE__, #a, sa_ ? sa_ : "(null)", #b, sb_ ? sb_ : "(null)"); \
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

/* Deterministic PRNG for property / fuzz tests. */
static inline uint32_t test_rand(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

#endif
