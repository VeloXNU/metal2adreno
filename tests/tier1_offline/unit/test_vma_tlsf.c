#include "m2a/m2a.h"
#include "m2a_test_harness.h"
#include "test_suites.h"

#include <stdint.h>
#include <string.h>

static uint32_t xorshift32(uint32_t *state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static void test_vma_page_decoupling_and_windows(void) {
    /* Simulate Darwin arm64e 16K host pages with 4K GPU pages */
    uint64_t va_start = 0x0010000000ULL;
    uint64_t va_size  = 0x0100000000ULL; /* 4 GiB */
    struct m2a_vma *vma = m2a_vma_create(va_start, va_size, 16384u);
    M2A_ASSERT(vma != NULL);

    uint64_t win_base = 0u;
    M2A_ASSERT(m2a_vma_reserve_window(vma, 64ULL * 1024ULL * 1024ULL, 16384u, &win_base) == M2A_OK);
    M2A_ASSERT((win_base & 16383ULL) == 0u);

    uint64_t a1 = 0u, g1 = 0u;
    M2A_ASSERT(m2a_vma_alloc(vma, 4096u, 4096u, true, &a1, &g1) == M2A_OK);
    /* Guard page & alignment must be MAX(4096, 16384) = 16384 */
    M2A_ASSERT_EQ_U64(g1, 16384u);
    M2A_ASSERT((a1 & 16383ULL) == 0u);
    /* Must not overlap reserved window */
    M2A_ASSERT(a1 + 32768ULL <= win_base || a1 >= win_base + 64ULL * 1024ULL * 1024ULL);

    m2a_vma_free(vma, a1);
    m2a_vma_release_window(vma, win_base);

    struct m2a_vma_stats st;
    m2a_vma_get_stats(vma, &st);
    M2A_ASSERT_EQ_U64(st.allocated_bytes, 0u);
    M2A_ASSERT_EQ_U64(st.reserved_window_bytes, 0u);
    M2A_ASSERT_EQ_U64(st.free_bytes, va_size);
    M2A_ASSERT_EQ_U64(st.free_blocks, 1u);

    m2a_vma_destroy(vma);
}

static void test_vma_tlsf_randomized_coalesce_stress(void) {
    uint64_t va_start = 0x0010000000ULL;
    uint64_t va_size  = 0x0e00000000ULL;
    struct m2a_vma *vma = m2a_vma_create(va_start, va_size, 4096u);
    M2A_ASSERT(vma != NULL);

    enum { NSLOTS = 256 };
    uint64_t addrs[NSLOTS];
    uint64_t sizes[NSLOTS];
    memset(addrs, 0, sizeof(addrs));
    memset(sizes, 0, sizeof(sizes));

    uint32_t rng = 0x12345678u;
    for (int step = 0; step < 2000; step++) {
        uint32_t idx = xorshift32(&rng) % NSLOTS;
        if (addrs[idx] != 0u) {
            m2a_vma_free(vma, addrs[idx]);
            addrs[idx] = 0u;
            sizes[idx] = 0u;
        } else {
            uint64_t sz = (uint64_t)((xorshift32(&rng) % 64u) + 1u) * 4096ULL;
            uint64_t align = 4096ULL << (xorshift32(&rng) % 5u);
            bool guard = (xorshift32(&rng) & 1u) != 0u;
            uint64_t out = 0u, g = 0u;
            m2a_status_t st = m2a_vma_alloc(vma, sz, align, guard, &out, &g);
            M2A_ASSERT(st == M2A_OK);
            M2A_ASSERT((out & (align - 1u)) == 0u);
            addrs[idx] = out;
            sizes[idx] = sz + g;

            /* Verify zero overlap with all other live allocations */
            for (int j = 0; j < NSLOTS; j++) {
                if (j != (int)idx && addrs[j] != 0u) {
                    bool disjoint = (out + sizes[idx] <= addrs[j]) ||
                                    (addrs[j] + sizes[j] <= out);
                    M2A_ASSERT(disjoint);
                }
            }
        }
    }

    for (int i = 0; i < NSLOTS; i++) {
        if (addrs[i] != 0u) {
            m2a_vma_free(vma, addrs[i]);
        }
    }

    struct m2a_vma_stats st;
    m2a_vma_get_stats(vma, &st);
    M2A_ASSERT_EQ_U64(st.allocated_bytes, 0u);
    M2A_ASSERT_EQ_U64(st.active_allocs, 0u);
    M2A_ASSERT_EQ_U64(st.free_blocks, 1u);
    M2A_ASSERT_EQ_U64(st.free_bytes, va_size);

    m2a_vma_destroy(vma);
}

void run_vma_tlsf_tests(void) {
    M2A_RUN_TEST(test_vma_page_decoupling_and_windows);
    M2A_RUN_TEST(test_vma_tlsf_randomized_coalesce_stress);
}
