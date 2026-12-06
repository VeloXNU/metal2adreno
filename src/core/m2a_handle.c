#include "m2a/m2a.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define M2A_HANDLE_MAX_SLOTS (M2A_HANDLE_L1_SIZE * M2A_HANDLE_L2_SIZE)

m2a_status_t m2a_handle_table_init(struct m2a_handle_table *tbl) {
    if (!tbl) {
        return M2A_ERR_INVALID_ARG;
    }
    memset(tbl, 0, sizeof(*tbl));
    pthread_mutex_t *mtx = (pthread_mutex_t *)calloc(1u, sizeof(*mtx));
    if (!mtx) {
        return M2A_ERR_NO_MEM;
    }
    if (pthread_mutex_init(mtx, NULL) != 0) {
        M2A_FREE_NULL(mtx);
        return M2A_ERR_NO_MEM;
    }
    tbl->lock = mtx;
    /* Reserve index 0 so {0, 0} is always M2A_HANDLE_NULL. */
    tbl->next_idx = 1u;
    return M2A_OK;
}

void m2a_handle_table_destroy(struct m2a_handle_table *tbl) {
    if (!tbl) {
        return;
    }
    pthread_mutex_t *mtx = (pthread_mutex_t *)tbl->lock;
    if (mtx) {
        pthread_mutex_lock(mtx);
    }
    for (uint32_t i = 0u; i < M2A_HANDLE_L1_SIZE; i++) {
        struct m2a_handle_slot *l2 = atomic_load_explicit(&tbl->l1[i], memory_order_relaxed);
        if (l2) {
            free(l2);
            atomic_store_explicit(&tbl->l1[i], NULL, memory_order_relaxed);
        }
    }
    M2A_FREE_NULL(tbl->free_stack);
    tbl->free_top = 0u;
    tbl->free_cap = 0u;
    tbl->next_idx = 0u;
    if (mtx) {
        pthread_mutex_unlock(mtx);
        pthread_mutex_destroy(mtx);
        M2A_FREE_NULL(mtx);
        tbl->lock = NULL;
    }
}

static struct m2a_handle_slot *ensure_l2_locked(struct m2a_handle_table *tbl, uint32_t idx) {
    uint32_t l1_idx = idx >> M2A_HANDLE_L2_SHIFT;
    if (l1_idx >= M2A_HANDLE_L1_SIZE) {
        return NULL;
    }
    struct m2a_handle_slot *l2 = atomic_load_explicit(&tbl->l1[l1_idx], memory_order_relaxed);
    if (!l2) {
        l2 = (struct m2a_handle_slot *)calloc(M2A_HANDLE_L2_SIZE, sizeof(*l2));
        if (!l2) {
            return NULL;
        }
        for (uint32_t i = 0u; i < M2A_HANDLE_L2_SIZE; i++) {
            atomic_init(&l2[i].gen, 1u);
            atomic_init(&l2[i].ptr, NULL);
        }
        atomic_store_explicit(&tbl->l1[l1_idx], l2, memory_order_release);
    }
    return &l2[idx & (M2A_HANDLE_L2_SIZE - 1u)];
}

struct m2a_handle m2a_handle_alloc(struct m2a_handle_table *tbl, void *obj) {
    if (!tbl || !obj || !tbl->lock) {
        return M2A_HANDLE_NULL;
    }
    pthread_mutex_t *mtx = (pthread_mutex_t *)tbl->lock;
    pthread_mutex_lock(mtx);

    uint32_t idx = 0u;
    if (tbl->free_top > 0u) {
        idx = tbl->free_stack[--tbl->free_top];
    } else if (tbl->next_idx < M2A_HANDLE_MAX_SLOTS) {
        idx = tbl->next_idx++;
    } else {
        pthread_mutex_unlock(mtx);
        return M2A_HANDLE_NULL;
    }

    struct m2a_handle_slot *slot = ensure_l2_locked(tbl, idx);
    if (!slot) {
        pthread_mutex_unlock(mtx);
        return M2A_HANDLE_NULL;
    }

    uint32_t gen = (uint32_t)atomic_load_explicit(&slot->gen, memory_order_relaxed);
    if (gen == 0u) {
        gen = 1u;
        atomic_store_explicit(&slot->gen, gen, memory_order_relaxed);
    }
    atomic_store_explicit(&slot->ptr, obj, memory_order_release);

    pthread_mutex_unlock(mtx);

    struct m2a_handle h = { idx, gen };
    return h;
}

void *m2a_handle_lookup(const struct m2a_handle_table *tbl, struct m2a_handle h) {
    if (!tbl || h.idx == 0u || h.gen == 0u) {
        return NULL;
    }
    uint32_t l1_idx = h.idx >> M2A_HANDLE_L2_SHIFT;
    if (l1_idx >= M2A_HANDLE_L1_SIZE) {
        return NULL;
    }
    const struct m2a_handle_slot *l2 = atomic_load_explicit(&tbl->l1[l1_idx], memory_order_acquire);
    if (!l2) {
        return NULL;
    }
    const struct m2a_handle_slot *slot = &l2[h.idx & (M2A_HANDLE_L2_SIZE - 1u)];
    void *ptr = atomic_load_explicit(&slot->ptr, memory_order_acquire);
    uint32_t gen = (uint32_t)atomic_load_explicit(&slot->gen, memory_order_acquire);
    if (!ptr || gen != h.gen) {
        return NULL;
    }
    return ptr;
}

bool m2a_handle_free(struct m2a_handle_table *tbl, struct m2a_handle h) {
    if (!tbl || !tbl->lock || h.idx == 0u || h.gen == 0u) {
        return false;
    }
    uint32_t l1_idx = h.idx >> M2A_HANDLE_L2_SHIFT;
    if (l1_idx >= M2A_HANDLE_L1_SIZE) {
        return false;
    }

    pthread_mutex_t *mtx = (pthread_mutex_t *)tbl->lock;
    pthread_mutex_lock(mtx);

    struct m2a_handle_slot *l2 = atomic_load_explicit(&tbl->l1[l1_idx], memory_order_relaxed);
    if (!l2) {
        pthread_mutex_unlock(mtx);
        return false;
    }
    struct m2a_handle_slot *slot = &l2[h.idx & (M2A_HANDLE_L2_SIZE - 1u)];
    uint32_t gen = (uint32_t)atomic_load_explicit(&slot->gen, memory_order_relaxed);
    void *ptr = atomic_load_explicit(&slot->ptr, memory_order_relaxed);
    if (!ptr || gen != h.gen) {
        pthread_mutex_unlock(mtx);
        return false;
    }

    uint32_t next_gen = gen + 1u;
    if (next_gen == 0u) {
        next_gen = 1u;
    }
    atomic_store_explicit(&slot->ptr, NULL, memory_order_release);
    atomic_store_explicit(&slot->gen, next_gen, memory_order_release);

    if (tbl->free_top == tbl->free_cap) {
        uint32_t new_cap = tbl->free_cap ? tbl->free_cap * 2u : 64u;
        uint32_t *nf = (uint32_t *)realloc(tbl->free_stack, new_cap * sizeof(*nf));
        if (nf) {
            tbl->free_stack = nf;
            tbl->free_cap = new_cap;
        }
    }
    if (tbl->free_top < tbl->free_cap) {
        tbl->free_stack[tbl->free_top++] = h.idx;
    }

    pthread_mutex_unlock(mtx);
    return true;
}
