#include "m2a/m2a.h"
#include "m2a_test_harness.h"
#include "test_suites.h"

#include <pthread.h>
#include <stdint.h>
#include <string.h>

static void test_checked_arithmetic(void) {
    uint64_t out = 0u;
    M2A_ASSERT(m2a_checked_add_u64(100u, 200u, &out) && out == 300u);
    M2A_ASSERT(!m2a_checked_add_u64(UINT64_MAX, 1u, &out));
    M2A_ASSERT(m2a_checked_mul_u64(1024u, 4096u, &out) && out == 4194304u);
    M2A_ASSERT(!m2a_checked_mul_u64(UINT64_MAX / 2u + 1u, 3u, &out));

    M2A_ASSERT(m2a_range_in_bounds(0x1000u, 4096u, 1024u, 3072u));
    M2A_ASSERT(!m2a_range_in_bounds(0x1000u, 4096u, 1024u, 3073u));
    M2A_ASSERT(!m2a_range_in_bounds(0x1000u, 4096u, UINT64_MAX - 10u, 20u));
    M2A_ASSERT(!m2a_range_in_bounds(UINT64_MAX - 10u, 20u, 0u, 4u));

    M2A_ASSERT(m2a_addr_range_in_bounds(0x100000u, 0x10000u, 0x102000u, 0x1000u));
    M2A_ASSERT(!m2a_addr_range_in_bounds(0x100000u, 0x10000u, 0x0ffff0u, 0x20u));
    M2A_ASSERT(!m2a_addr_range_in_bounds(0x100000u, 0x10000u, 0x10f000u, 0x1001u));

    M2A_ASSERT(m2a_align_up_u64(1u, M2A_GPU_PAGE_SIZE, &out) && out == M2A_GPU_PAGE_SIZE);
    M2A_ASSERT(m2a_align_up_u64(4096u, M2A_GPU_PAGE_SIZE, &out) && out == 4096u);
    M2A_ASSERT(!m2a_align_up_u64(UINT64_MAX, M2A_GPU_PAGE_SIZE, &out));

    uint8_t *p = (uint8_t *)malloc(16u);
    M2A_ASSERT(p != NULL);
    M2A_FREE_NULL(p);
    M2A_ASSERT(p == NULL);
}

static void test_handle_table_basic_and_multi_l2(void) {
    struct m2a_handle_table tbl;
    M2A_ASSERT(m2a_handle_table_init(&tbl) == M2A_OK);

    int vals[1200];
    struct m2a_handle handles[1200];
    for (uint32_t i = 0u; i < 1200u; i++) {
        vals[i] = (int)(i + 100u);
        handles[i] = m2a_handle_alloc(&tbl, &vals[i]);
        M2A_ASSERT(!m2a_handle_is_null(handles[i]));
        M2A_ASSERT(m2a_handle_lookup(&tbl, handles[i]) == &vals[i]);
    }

    /* Round-trip 64-bit representation */
    uint64_t raw = m2a_handle_to_u64(handles[500]);
    struct m2a_handle dec = m2a_handle_from_u64(raw);
    M2A_ASSERT(m2a_handle_eq(handles[500], dec));

    /* Free and verify stale generation fails while reused slot gets bumped gen */
    struct m2a_handle old_h = handles[42];
    M2A_ASSERT(m2a_handle_free(&tbl, old_h));
    M2A_ASSERT(!m2a_handle_free(&tbl, old_h));
    M2A_ASSERT(m2a_handle_lookup(&tbl, old_h) == NULL);

    int replacement = 9999;
    struct m2a_handle new_h = m2a_handle_alloc(&tbl, &replacement);
    M2A_ASSERT(new_h.idx == old_h.idx);
    M2A_ASSERT(new_h.gen == old_h.gen + 1u);
    M2A_ASSERT(m2a_handle_lookup(&tbl, old_h) == NULL);
    M2A_ASSERT(m2a_handle_lookup(&tbl, new_h) == &replacement);

    m2a_handle_table_destroy(&tbl);
}

struct handle_mt_ctx {
    struct m2a_handle_table *tbl;
    atomic_bool              stop;
    int                      objs[64];
};

static void *handle_reader_thread(void *arg) {
    struct handle_mt_ctx *ctx = (struct handle_mt_ctx *)arg;
    struct m2a_handle probe = { 1u, 1u };
    while (!atomic_load_explicit(&ctx->stop, memory_order_acquire)) {
        for (uint32_t idx = 1u; idx <= 32u; idx++) {
            probe.idx = idx;
            for (uint32_t g = 1u; g <= 4u; g++) {
                probe.gen = g;
                void *p = m2a_handle_lookup(ctx->tbl, probe);
                if (p) {
                    uintptr_t lo = (uintptr_t)&ctx->objs[0];
                    uintptr_t hi = (uintptr_t)&ctx->objs[63];
                    if ((uintptr_t)p < lo || (uintptr_t)p > hi) {
                        abort();
                    }
                }
            }
        }
    }
    return NULL;
}

static void test_handle_table_concurrent_readers(void) {
    struct m2a_handle_table tbl;
    M2A_ASSERT(m2a_handle_table_init(&tbl) == M2A_OK);

    struct handle_mt_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.tbl = &tbl;
    atomic_init(&ctx.stop, false);

    pthread_t readers[2];
    for (int i = 0; i < 2; i++) {
        M2A_ASSERT(pthread_create(&readers[i], NULL, handle_reader_thread, &ctx) == 0);
    }

    for (int round = 0; round < 100; round++) {
        struct m2a_handle hs[32];
        for (int j = 0; j < 32; j++) {
            hs[j] = m2a_handle_alloc(&tbl, &ctx.objs[j]);
            M2A_ASSERT(!m2a_handle_is_null(hs[j]));
        }
        for (int j = 0; j < 32; j++) {
            M2A_ASSERT(m2a_handle_free(&tbl, hs[j]));
        }
    }

    atomic_store_explicit(&ctx.stop, true, memory_order_release);
    for (int i = 0; i < 2; i++) {
        pthread_join(readers[i], NULL);
    }
    m2a_handle_table_destroy(&tbl);
}

void run_types_and_handles_tests(void) {
    M2A_RUN_TEST(test_checked_arithmetic);
    M2A_RUN_TEST(test_handle_table_basic_and_multi_l2);
    M2A_RUN_TEST(test_handle_table_concurrent_readers);
}
