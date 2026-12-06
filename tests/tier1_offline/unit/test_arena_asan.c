#include "m2a/m2a.h"
#include "m2a_test_harness.h"
#include "test_suites.h"

#include <stdint.h>
#include <string.h>

#ifdef M2A_HAS_ASAN
#include <sanitizer/asan_interface.h>
#endif

static void test_arena_alloc_align_reset_and_asan_poison(void) {
    struct m2a_arena_freelist *fl = m2a_arena_freelist_create(4096u, 4u);
    M2A_ASSERT(fl != NULL);

    struct m2a_arena arena;
    m2a_arena_acquire(&arena, fl);

    uint8_t *p1 = (uint8_t *)m2a_arena_alloc(&arena, 17u, 16u);
    M2A_ASSERT(p1 != NULL);
    M2A_ASSERT(((uintptr_t)p1 & 15u) == 0u);
    memset(p1, 0x5Au, 17u);

    uint8_t *p2 = (uint8_t *)m2a_arena_alloc_zero(&arena, 64u, 32u);
    M2A_ASSERT(p2 != NULL);
    M2A_ASSERT(((uintptr_t)p2 & 31u) == 0u);
    for (size_t i = 0u; i < 64u; i++) {
        M2A_ASSERT(p2[i] == 0u);
    }

#ifdef M2A_HAS_ASAN
    /* Alignment padding between p1+17 and p2 (which is 32-aligned) must remain poisoned */
    M2A_ASSERT(__asan_address_is_poisoned(p1 + 17) != 0);
    M2A_ASSERT(__asan_address_is_poisoned(p1) == 0);
    M2A_ASSERT(__asan_address_is_poisoned(p2) == 0);
#endif

    /* Large allocation triggers block chain growth */
    uint8_t *big = (uint8_t *)m2a_arena_alloc(&arena, 8192u, 16u);
    M2A_ASSERT(big != NULL);
    memset(big, 0xCDu, 8192u);
    M2A_ASSERT(m2a_arena_used(&arena) >= 8192u + 81u);

    m2a_arena_reset(&arena);
    M2A_ASSERT_EQ_U64(m2a_arena_used(&arena), 0u);

#ifdef M2A_HAS_ASAN
    /* After reset, previously allocated pointers must be ASan-poisoned */
    M2A_ASSERT(__asan_address_is_poisoned(p1) != 0);
    M2A_ASSERT(__asan_address_is_poisoned(p2) != 0);
    M2A_ASSERT(__asan_address_is_poisoned(big) != 0);
#endif

    m2a_arena_release(&arena, fl);
    m2a_arena_freelist_destroy(fl);
}

void run_arena_asan_tests(void) {
    M2A_RUN_TEST(test_arena_alloc_align_reset_and_asan_poison);
}
