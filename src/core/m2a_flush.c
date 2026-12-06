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

void m2a_flush_record_write(struct m2a_flush_state *st, const struct m2a_bo *bo, uint32_t write_bits) {
    if (!st || !bo || write_bits == 0u) {
        return;
    }
    struct m2a_hazard_entry *e = find_hazard(st, bo->handle);
    if (e) {
        e->pending_write_bits |= write_bits;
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
}

uint32_t m2a_flush_consume_read(struct m2a_flush_state *st, const struct m2a_bo *bo, uint32_t inval_bits) {
    if (!st || !bo) {
        return 0u;
    }
    struct m2a_hazard_entry *e = find_hazard(st, bo->handle);
    if (!e || e->pending_write_bits == 0u) {
        return 0u;
    }
    uint32_t flush_needed = e->pending_write_bits | inval_bits;
    e->pending_write_bits = 0u;
    st->pending_flush_bits |= flush_needed;
    return flush_needed;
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
    return st->pending_flush_bits;
}
