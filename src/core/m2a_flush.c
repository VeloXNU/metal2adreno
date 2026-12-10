#include "m2a/m2a.h"

#include <string.h>

void m2a_flush_state_init(struct m2a_flush_state *st, struct m2a_arena *arena) {
    if (!st) {
        return;
    }
    memset(st, 0, sizeof(*st));
    st->arena = arena;
}

static struct m2a_hazard_entry *find_hazard(struct m2a_flush_state *st, uint64_t bo_handle) {
    for (struct m2a_hazard_entry *e = st->hazards; e; e = e->next) {
        if (e->bo_handle == bo_handle) {
            return e;
        }
    }
    return NULL;
}

static void recompute_hazard_union(struct m2a_flush_state *st) {
    uint32_t u = 0u;
    for (const struct m2a_hazard_entry *e = st->hazards; e; e = e->next) {
        u |= e->pending_write_bits;
    }
    st->hazard_write_union = u;
}

void m2a_flush_record_write(struct m2a_flush_state *st, const struct m2a_bo *bo, uint32_t write_bits) {
    if (!st || !bo || write_bits == 0u) {
        return;
    }
    struct m2a_hazard_entry *e = find_hazard(st, bo->handle);
    if (e) {
        e->pending_write_bits |= write_bits;
        st->hazard_write_union |= write_bits;
        return;
    }
    if (!st->arena) {
        st->pending_flush_bits |= write_bits;
        return;
    }
    e = (struct m2a_hazard_entry *)m2a_arena_alloc_zero(st->arena, sizeof(*e), sizeof(void *));
    if (!e) {
        st->pending_flush_bits |= write_bits;
        return;
    }
    e->bo_handle = bo->handle;
    e->pending_write_bits = write_bits;
    e->next = st->hazards;
    st->hazards = e;
    st->hazard_write_union |= write_bits;
}

uint32_t m2a_flush_consume_read(struct m2a_flush_state *st, const struct m2a_bo *bo, uint32_t inval_bits) {
    if (!st || !bo || st->hazard_write_union == 0u) {
        return 0u;
    }
    struct m2a_hazard_entry **pp = &st->hazards;
    while (*pp) {
        struct m2a_hazard_entry *e = *pp;
        if (e->bo_handle == bo->handle) {
            uint32_t pending = e->pending_write_bits;
            *pp = e->next;
            e->pending_write_bits = 0u;
            recompute_hazard_union(st);
            if (pending == 0u) {
                return 0u;
            }
            uint32_t flush_needed = pending | inval_bits;
            st->pending_flush_bits |= flush_needed;
            return flush_needed;
        }
        pp = &e->next;
    }
    return 0u;
}

uint32_t m2a_flush_consume_ccu_color_target(struct m2a_flush_state *st, const struct m2a_bo *bo) {
    if (!st || !bo || st->hazard_write_union == 0u) {
        return 0u;
    }
    struct m2a_hazard_entry **pp = &st->hazards;
    while (*pp) {
        struct m2a_hazard_entry *e = *pp;
        if (e->bo_handle == bo->handle) {
            uint32_t pending = e->pending_write_bits;
            /*
             * Pure SYSMEM CCU-color writes remain coherent in the CCU color cache when reused
             * as a non-mutable SYSMEM color attachment (Turnip tu_flush_for_access parity).
             * Keep the hazard entry intact so any later UCHE/texture/blit read still flushes CCU.
             */
            if ((pending & (uint32_t)M2A_FLUSH_CCU_COLOR) != 0u &&
                (pending & ~((uint32_t)(M2A_FLUSH_CCU_COLOR | M2A_INVAL_UCHE))) == 0u) {
                return 0u;
            }
            *pp = e->next;
            e->pending_write_bits = 0u;
            recompute_hazard_union(st);
            uint32_t flush_needed = pending | (uint32_t)M2A_INVAL_CCU_COLOR;
            st->pending_flush_bits |= flush_needed;
            return flush_needed;
        }
        pp = &e->next;
    }
    return 0u;
}

uint32_t m2a_flush_collect_cb_end(struct m2a_flush_state *st) {
    if (!st) {
        return 0u;
    }
    for (struct m2a_hazard_entry *e = st->hazards; e; e = e->next) {
        if (e->pending_write_bits != 0u) {
            st->pending_flush_bits |= e->pending_write_bits;
            e->pending_write_bits = 0u;
        }
    }
    st->hazards = NULL;
    st->hazard_write_union = 0u;
    return st->pending_flush_bits;
}

void m2a_flush_mark_emitted(struct m2a_flush_state *st, uint32_t mask) {
    if (!st || mask == 0u) {
        return;
    }
    st->pending_flush_bits &= ~mask;
    if (st->hazard_write_union != 0u) {
        uint32_t new_union = 0u;
        struct m2a_hazard_entry **pp = &st->hazards;
        while (*pp) {
            struct m2a_hazard_entry *e = *pp;
            e->pending_write_bits &= ~mask;
            if (e->pending_write_bits == 0u) {
                *pp = e->next;
            } else {
                new_union |= e->pending_write_bits;
                pp = &e->next;
            }
        }
        st->hazard_write_union = new_union;
    }
}
