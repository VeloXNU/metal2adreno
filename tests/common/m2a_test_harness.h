#ifndef M2A_TEST_HARNESS_H
#define M2A_TEST_HARNESS_H

#include <stdio.h>
#include <stdlib.h>

extern int g_m2a_test_failures;

#define M2A_ASSERT(cond)                                                          \
    do {                                                                          \
        if (!(cond)) {                                                            \
            fprintf(stderr, "FAIL %s:%d: assertion failed: %s\n",                 \
                    __FILE__, __LINE__, #cond);                                   \
            g_m2a_test_failures++;                                                \
            return;                                                               \
        }                                                                         \
    } while (0)

#define M2A_ASSERT_EQ_U64(a, b)                                                   \
    do {                                                                          \
        uint64_t _va = (uint64_t)(a);                                             \
        uint64_t _vb = (uint64_t)(b);                                             \
        if (_va != _vb) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s (%llu) != %s (%llu)\n",               \
                    __FILE__, __LINE__, #a, (unsigned long long)_va,              \
                    #b, (unsigned long long)_vb);                                 \
            g_m2a_test_failures++;                                                \
            return;                                                               \
        }                                                                         \
    } while (0)

#define M2A_RUN_TEST(fn)                                                          \
    do {                                                                          \
        int _before = g_m2a_test_failures;                                        \
        fn();                                                                     \
        if (g_m2a_test_failures == _before) {                                     \
            printf("  [PASS] %s\n", #fn);                                         \
        } else {                                                                  \
            printf("  [FAIL] %s\n", #fn);                                         \
        }                                                                         \
    } while (0)

#endif /* M2A_TEST_HARNESS_H */
