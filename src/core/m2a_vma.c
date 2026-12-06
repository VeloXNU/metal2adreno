#include "m2a/m2a.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* Out-of-Band TLSF O(1) GPU Virtual Memory Allocator:
 * - All node metadata lives in a CPU slab pool (never inside GPU VA holes).
 * - First-level: 64 logarithmic buckets (2^fl).
 * - Second-level: 32 linear sub-buckets (SL_INDEX_COUNT = 32 = 2^5).
 * - Minimum quantum: MAX(M2A_GPU_PAGE_SIZE, host_page_size).
 * - Guard page support & fixed contiguous window reservation.
 */

#define TLSF_SL_SHIFT 5u
#define TLSF_SL_COUNT (1u << TLSF_SL_SHIFT)
#define TLSF_FL_MAX   64u
#define TLSF_SL_MIN   5u
#define TLSF_SLAB_INIT_CAP 1024u

enum vma_node_kind {
    VMA_NODE_UNUSED = 0,
    VMA_NODE_FREE,
    VMA_NODE_ALLOC,
    VMA_NODE_WINDOW,
};

struct vma_node {
    uint64_t         addr;
    uint64_t         size;
    uint64_t         guard_bytes;
    enum vma_node_kind kind;
    int32_t          prev_phys;
    int32_t          next_phys;
    int32_t          prev_free;
    int32_t          next_free;
};

struct vma_hash_slot {
    uint64_t key_addr; /* 0 = empty, UINT64_MAX = tombstone */
    int32_t  node_idx;
};

struct m2a_vma {
    pthread_mutex_t       lock;
    uint64_t              va_start;
    uint64_t              va_size;
    uint64_t              quantum;
    uint64_t              allocated_bytes;
    uint64_t              reserved_window_bytes;
    uint64_t              guard_page_bytes;
    uint32_t              active_allocs;
    uint32_t              free_blocks;

    uint64_t              fl_bitmap;
    uint32_t              sl_bitmap[TLSF_FL_MAX];
    int32_t               heads[TLSF_FL_MAX][TLSF_SL_COUNT];

    struct vma_node      *slab;
    uint32_t              slab_cap;
    uint32_t              slab_used;
    int32_t               slab_free_head;

    struct vma_hash_slot *ht;
    uint32_t              ht_cap;
    uint32_t              ht_used;
    uint32_t              ht_tombstones;
};

static inline uint32_t fls64(uint64_t v) {
    return v ? (uint32_t)(63 - __builtin_clzll(v)) : 0u;
}

static inline uint32_t ffs64(uint64_t v) {
    return (uint32_t)__builtin_ctzll(v);
}

static inline uint32_t ffs32(uint32_t v) {
    return (uint32_t)__builtin_ctz(v);
}

static void mapping_insert(uint64_t size, uint32_t *out_fl, uint32_t *out_sl) {
    uint32_t fl = fls64(size);
    uint32_t sl = 0u;
    if (fl >= TLSF_SL_SHIFT) {
        sl = (uint32_t)((size >> (fl - TLSF_SL_SHIFT)) ^ (uint64_t)TLSF_SL_COUNT);
    } else {
        sl = (uint32_t)size;
    }
    *out_fl = fl;
    *out_sl = sl & (TLSF_SL_COUNT - 1u);
}

static void mapping_search(uint64_t size, uint32_t *out_fl, uint32_t *out_sl) {
    uint32_t fl = fls64(size);
    if (fl >= TLSF_SL_SHIFT) {
        uint64_t round = (1ULL << (fl - TLSF_SL_SHIFT)) - 1ULL;
        if (size <= UINT64_MAX - round) {
            size += round;
        }
    }
    mapping_insert(size, out_fl, out_sl);
}

static uint64_t hash_u64(uint64_t k) {
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33;
    return k;
}

static bool ht_rehash(struct m2a_vma *vma, uint32_t new_cap) {
    struct vma_hash_slot *nh = (struct vma_hash_slot *)calloc(new_cap, sizeof(*nh));
    if (!nh) {
        return false;
    }
    uint32_t mask = new_cap - 1u;
    uint32_t used = 0u;
    for (uint32_t i = 0u; i < vma->ht_cap; i++) {
        uint64_t k = vma->ht[i].key_addr;
        if (k != 0u && k != UINT64_MAX) {
            uint32_t idx = (uint32_t)hash_u64(k) & mask;
            while (nh[idx].key_addr != 0u) {
                idx = (idx + 1u) & mask;
            }
            nh[idx] = vma->ht[i];
            used++;
        }
    }
    M2A_FREE_NULL(vma->ht);
    vma->ht = nh;
    vma->ht_cap = new_cap;
    vma->ht_used = used;
    vma->ht_tombstones = 0u;
    return true;
}

static bool ht_insert(struct m2a_vma *vma, uint64_t addr, int32_t node_idx) {
    if ((vma->ht_used + vma->ht_tombstones + 1u) * 10u >= vma->ht_cap * 7u) {
        uint32_t new_cap = (vma->ht_used * 2u >= vma->ht_cap) ? (vma->ht_cap * 2u) : vma->ht_cap;
        if (!ht_rehash(vma, new_cap)) {
            return false;
        }
    }
    uint32_t mask = vma->ht_cap - 1u;
    uint32_t idx = (uint32_t)hash_u64(addr) & mask;
    uint32_t first_tomb = UINT32_MAX;
    for (;;) {
        uint64_t k = vma->ht[idx].key_addr;
        if (k == 0u) {
            uint32_t dst = (first_tomb != UINT32_MAX) ? first_tomb : idx;
            if (first_tomb != UINT32_MAX) {
                vma->ht_tombstones--;
            }
            vma->ht[dst].key_addr = addr;
            vma->ht[dst].node_idx = node_idx;
            vma->ht_used++;
            return true;
        }
        if (k == UINT64_MAX && first_tomb == UINT32_MAX) {
            first_tomb = idx;
        } else if (k == addr) {
            vma->ht[idx].node_idx = node_idx;
            return true;
        }
        idx = (idx + 1u) & mask;
    }
}

static int32_t ht_remove(struct m2a_vma *vma, uint64_t addr) {
    uint32_t mask = vma->ht_cap - 1u;
    uint32_t idx = (uint32_t)hash_u64(addr) & mask;
    for (uint32_t probe = 0u; probe < vma->ht_cap; probe++) {
        uint64_t k = vma->ht[idx].key_addr;
        if (k == 0u) {
            return -1;
        }
        if (k == addr) {
            int32_t ni = vma->ht[idx].node_idx;
            vma->ht[idx].key_addr = UINT64_MAX;
            vma->ht[idx].node_idx = -1;
            vma->ht_used--;
            vma->ht_tombstones++;
            return ni;
        }
        idx = (idx + 1u) & mask;
    }
    return -1;
}

static int32_t slab_alloc_node(struct m2a_vma *vma) {
    if (vma->slab_free_head >= 0) {
        int32_t idx = vma->slab_free_head;
        vma->slab_free_head = vma->slab[idx].next_phys;
        memset(&vma->slab[idx], 0, sizeof(vma->slab[idx]));
        vma->slab[idx].prev_phys = -1;
        vma->slab[idx].next_phys = -1;
        vma->slab[idx].prev_free = -1;
        vma->slab[idx].next_free = -1;
        vma->slab_used++;
        return idx;
    }
    if (vma->slab_cap > UINT32_MAX / 2u) {
        return -1;
    }
    uint32_t new_cap = vma->slab_cap * 2u;
    struct vma_node *ns = (struct vma_node *)realloc(vma->slab, new_cap * sizeof(*ns));
    if (!ns) {
        return -1;
    }
    vma->slab = ns;
    for (uint32_t i = vma->slab_cap; i < new_cap; i++) {
        memset(&vma->slab[i], 0, sizeof(vma->slab[i]));
        vma->slab[i].kind = VMA_NODE_UNUSED;
        vma->slab[i].next_phys = (i + 1u < new_cap) ? (int32_t)(i + 1u) : -1;
    }
    vma->slab_free_head = (int32_t)vma->slab_cap;
    vma->slab_cap = new_cap;
    return slab_alloc_node(vma);
}

static void slab_free_node(struct m2a_vma *vma, int32_t idx) {
    memset(&vma->slab[idx], 0, sizeof(vma->slab[idx]));
    vma->slab[idx].kind = VMA_NODE_UNUSED;
    vma->slab[idx].next_phys = vma->slab_free_head;
    vma->slab_free_head = idx;
    vma->slab_used--;
}

static void insert_free_block(struct m2a_vma *vma, int32_t idx) {
    struct vma_node *blk = &vma->slab[idx];
    uint32_t fl = 0u, sl = 0u;
    mapping_insert(blk->size, &fl, &sl);

    int32_t cur_head = vma->heads[fl][sl];
    blk->kind = VMA_NODE_FREE;
    blk->prev_free = -1;
    blk->next_free = cur_head;
    if (cur_head >= 0) {
        vma->slab[cur_head].prev_free = idx;
    }
    vma->heads[fl][sl] = idx;
    vma->fl_bitmap |= (1ULL << fl);
    vma->sl_bitmap[fl] |= (1u << sl);
    vma->free_blocks++;
}

static void remove_free_block(struct m2a_vma *vma, int32_t idx) {
    struct vma_node *blk = &vma->slab[idx];
    uint32_t fl = 0u, sl = 0u;
    mapping_insert(blk->size, &fl, &sl);

    int32_t prev = blk->prev_free;
    int32_t next = blk->next_free;
    if (next >= 0) {
        vma->slab[next].prev_free = prev;
    }
    if (prev >= 0) {
        vma->slab[prev].next_free = next;
    } else {
        vma->heads[fl][sl] = next;
        if (next < 0) {
            vma->sl_bitmap[fl] &= ~(1u << sl);
            if (vma->sl_bitmap[fl] == 0u) {
                vma->fl_bitmap &= ~(1ULL << fl);
            }
        }
    }
    blk->prev_free = -1;
    blk->next_free = -1;
    vma->free_blocks--;
}

static int32_t search_suitable_block(struct m2a_vma *vma, uint32_t fl, uint32_t sl) {
    uint32_t sl_map = vma->sl_bitmap[fl] & (~0u << sl);
    if (sl_map == 0u) {
        uint64_t fl_map = (fl + 1u < TLSF_FL_MAX) ? (vma->fl_bitmap & (~0ULL << (fl + 1u))) : 0ULL;
        if (fl_map == 0ULL) {
            return -1;
        }
        fl = ffs64(fl_map);
        sl_map = vma->sl_bitmap[fl];
    }
    sl = ffs32(sl_map);
    return vma->heads[fl][sl];
}

static bool find_aligned_block(struct m2a_vma *vma, uint64_t req_size, uint64_t align,
                               int32_t *out_idx, uint64_t *out_aligned_addr) {
    /* When align <= quantum, any block >= req_size is naturally aligned. */
    uint64_t search_sz = req_size;
    if (align > vma->quantum) {
        if (!m2a_checked_add_u64(req_size, align - vma->quantum, &search_sz)) {
            return false;
        }
    }

    uint32_t fl = 0u, sl = 0u;
    mapping_search(search_sz, &fl, &sl);
    int32_t idx = search_suitable_block(vma, fl, sl);
    if (idx < 0 && align > vma->quantum) {
        /* Fallback scan of all buckets that could hold req_size if search_sz missed tight fit */
        mapping_search(req_size, &fl, &sl);
        uint64_t fl_map = vma->fl_bitmap & (~0ULL << fl);
        while (fl_map) {
            uint32_t cfl = ffs64(fl_map);
            uint32_t sl_map = (cfl == fl) ? (vma->sl_bitmap[cfl] & (~0u << sl)) : vma->sl_bitmap[cfl];
            while (sl_map) {
                uint32_t csl = ffs32(sl_map);
                for (int32_t cur = vma->heads[cfl][csl]; cur >= 0; cur = vma->slab[cur].next_free) {
                    uint64_t aligned = 0u;
                    if (m2a_align_up_u64(vma->slab[cur].addr, align, &aligned)) {
                        uint64_t gap = aligned - vma->slab[cur].addr;
                        if (gap <= vma->slab[cur].size && req_size <= vma->slab[cur].size - gap) {
                            *out_idx = cur;
                            *out_aligned_addr = aligned;
                            return true;
                        }
                    }
                }
                sl_map &= sl_map - 1u;
            }
            fl_map &= fl_map - 1ULL;
        }
        return false;
    }

    if (idx < 0) {
        return false;
    }

    uint64_t aligned = 0u;
    if (!m2a_align_up_u64(vma->slab[idx].addr, align, &aligned)) {
        return false;
    }
    uint64_t gap = aligned - vma->slab[idx].addr;
    if (gap > vma->slab[idx].size || req_size > vma->slab[idx].size - gap) {
        return false;
    }
    *out_idx = idx;
    *out_aligned_addr = aligned;
    return true;
}

static m2a_status_t split_and_claim(struct m2a_vma *vma, int32_t idx, uint64_t aligned_addr,
                                    uint64_t total_size, uint64_t guard_bytes,
                                    enum vma_node_kind kind, int32_t *out_claimed_idx) {
    remove_free_block(vma, idx);

    uint64_t orig_addr = vma->slab[idx].addr;
    uint64_t orig_size = vma->slab[idx].size;
    uint64_t prefix = aligned_addr - orig_addr;
    uint64_t suffix = orig_size - prefix - total_size;

    int32_t target_idx = idx;

    if (prefix > 0u) {
        int32_t alloc_ni = slab_alloc_node(vma);
        if (alloc_ni < 0) {
            insert_free_block(vma, idx);
            return M2A_ERR_NO_MEM;
        }
        /* Keep idx as prefix free block */
        int32_t next_p = vma->slab[idx].next_phys;
        vma->slab[idx].size = prefix;
        vma->slab[idx].next_phys = alloc_ni;

        vma->slab[alloc_ni].addr = aligned_addr;
        vma->slab[alloc_ni].size = orig_size - prefix;
        vma->slab[alloc_ni].prev_phys = idx;
        vma->slab[alloc_ni].next_phys = next_p;
        if (next_p >= 0) {
            vma->slab[next_p].prev_phys = alloc_ni;
        }
        insert_free_block(vma, idx);
        target_idx = alloc_ni;
    }

    if (suffix > 0u) {
        int32_t tail_ni = slab_alloc_node(vma);
        if (tail_ni < 0) {
            /* Roll back prefix if created? Just re-insert target_idx as free and coalesce */
            insert_free_block(vma, target_idx);
            return M2A_ERR_NO_MEM;
        }
        int32_t next_p = vma->slab[target_idx].next_phys;
        vma->slab[target_idx].size = total_size;
        vma->slab[target_idx].next_phys = tail_ni;

        vma->slab[tail_ni].addr = aligned_addr + total_size;
        vma->slab[tail_ni].size = suffix;
        vma->slab[tail_ni].prev_phys = target_idx;
        vma->slab[tail_ni].next_phys = next_p;
        if (next_p >= 0) {
            vma->slab[next_p].prev_phys = tail_ni;
        }
        insert_free_block(vma, tail_ni);
    }

    vma->slab[target_idx].kind = kind;
    vma->slab[target_idx].guard_bytes = guard_bytes;

    if (!ht_insert(vma, aligned_addr, target_idx)) {
        insert_free_block(vma, target_idx);
        return M2A_ERR_NO_MEM;
    }

    *out_claimed_idx = target_idx;
    return M2A_OK;
}

static void free_and_coalesce(struct m2a_vma *vma, int32_t idx) {
    struct vma_node *blk = &vma->slab[idx];
    blk->guard_bytes = 0u;

    /* Coalesce with previous physical neighbor if free */
    int32_t prev_p = blk->prev_phys;
    if (prev_p >= 0 && vma->slab[prev_p].kind == VMA_NODE_FREE) {
        remove_free_block(vma, prev_p);
        vma->slab[prev_p].size += blk->size;
        vma->slab[prev_p].next_phys = blk->next_phys;
        if (blk->next_phys >= 0) {
            vma->slab[blk->next_phys].prev_phys = prev_p;
        }
        slab_free_node(vma, idx);
        idx = prev_p;
        blk = &vma->slab[idx];
    }

    /* Coalesce with next physical neighbor if free */
    int32_t next_p = blk->next_phys;
    if (next_p >= 0 && vma->slab[next_p].kind == VMA_NODE_FREE) {
        remove_free_block(vma, next_p);
        blk->size += vma->slab[next_p].size;
        blk->next_phys = vma->slab[next_p].next_phys;
        if (vma->slab[next_p].next_phys >= 0) {
            vma->slab[vma->slab[next_p].next_phys].prev_phys = idx;
        }
        slab_free_node(vma, next_p);
    }

    insert_free_block(vma, idx);
}

struct m2a_vma *m2a_vma_create(uint64_t va_start, uint64_t va_size, uint32_t host_page_size) {
    uint64_t quantum = m2a_max_u64(M2A_GPU_PAGE_SIZE,
                                   host_page_size ? (uint64_t)host_page_size : M2A_GPU_PAGE_SIZE);
    if (va_start == 0u || va_size < quantum || !m2a_is_pow2_u64(quantum)) {
        return NULL;
    }
    uint64_t end = 0u;
    if (!m2a_checked_add_u64(va_start, va_size, &end)) {
        return NULL;
    }

    struct m2a_vma *vma = (struct m2a_vma *)calloc(1u, sizeof(*vma));
    if (!vma) {
        return NULL;
    }
    if (pthread_mutex_init(&vma->lock, NULL) != 0) {
        M2A_FREE_NULL(vma);
        return NULL;
    }

    vma->va_start = va_start;
    vma->va_size = va_size;
    vma->quantum = quantum;
    vma->slab_free_head = -1;

    for (uint32_t f = 0u; f < TLSF_FL_MAX; f++) {
        for (uint32_t s = 0u; s < TLSF_SL_COUNT; s++) {
            vma->heads[f][s] = -1;
        }
    }

    vma->slab_cap = TLSF_SLAB_INIT_CAP;
    vma->slab = (struct vma_node *)calloc(vma->slab_cap, sizeof(*vma->slab));
    vma->ht_cap = 1024u;
    vma->ht = (struct vma_hash_slot *)calloc(vma->ht_cap, sizeof(*vma->ht));
    if (!vma->slab || !vma->ht) {
        M2A_FREE_NULL(vma->slab);
        M2A_FREE_NULL(vma->ht);
        pthread_mutex_destroy(&vma->lock);
        M2A_FREE_NULL(vma);
        return NULL;
    }

    for (uint32_t i = 0u; i < vma->slab_cap; i++) {
        vma->slab[i].kind = VMA_NODE_UNUSED;
        vma->slab[i].next_phys = (i + 1u < vma->slab_cap) ? (int32_t)(i + 1u) : -1;
    }
    vma->slab_free_head = 0;

    int32_t root_idx = slab_alloc_node(vma);
    if (root_idx < 0) {
        m2a_vma_destroy(vma);
        return NULL;
    }
    vma->slab[root_idx].addr = va_start;
    vma->slab[root_idx].size = va_size;
    insert_free_block(vma, root_idx);
    return vma;
}

void m2a_vma_destroy(struct m2a_vma *vma) {
    if (!vma) {
        return;
    }
    pthread_mutex_destroy(&vma->lock);
    M2A_FREE_NULL(vma->slab);
    M2A_FREE_NULL(vma->ht);
    M2A_FREE_NULL(vma);
}

m2a_status_t m2a_vma_alloc(struct m2a_vma *vma, uint64_t bytes, uint64_t align,
                           bool with_guard_page, uint64_t *out_iova, uint64_t *out_guard_bytes) {
    if (!vma || bytes == 0u || !out_iova) {
        return M2A_ERR_INVALID_ARG;
    }
    uint64_t effective_align = m2a_max_u64(vma->quantum, align ? align : vma->quantum);
    if (!m2a_is_pow2_u64(effective_align)) {
        return M2A_ERR_INVALID_ARG;
    }

    uint64_t aligned_bytes = 0u;
    if (!m2a_align_up_u64(bytes, vma->quantum, &aligned_bytes)) {
        return M2A_ERR_OVERFLOW;
    }

    uint64_t guard_bytes = with_guard_page ? vma->quantum : 0u;
    uint64_t total_bytes = 0u;
    if (!m2a_checked_add_u64(aligned_bytes, guard_bytes, &total_bytes)) {
        return M2A_ERR_OVERFLOW;
    }

    pthread_mutex_lock(&vma->lock);
    int32_t idx = -1;
    uint64_t aligned_addr = 0u;
    if (!find_aligned_block(vma, total_bytes, effective_align, &idx, &aligned_addr)) {
        pthread_mutex_unlock(&vma->lock);
        return M2A_ERR_OUT_OF_VA;
    }

    int32_t claimed = -1;
    m2a_status_t st = split_and_claim(vma, idx, aligned_addr, total_bytes, guard_bytes,
                                      VMA_NODE_ALLOC, &claimed);
    if (st == M2A_OK) {
        vma->allocated_bytes += total_bytes;
        vma->guard_page_bytes += guard_bytes;
        vma->active_allocs++;
        *out_iova = aligned_addr;
        if (out_guard_bytes) {
            *out_guard_bytes = guard_bytes;
        }
    }
    pthread_mutex_unlock(&vma->lock);
    return st;
}

void m2a_vma_free(struct m2a_vma *vma, uint64_t iova) {
    if (!vma || iova == 0u) {
        return;
    }
    pthread_mutex_lock(&vma->lock);
    int32_t idx = ht_remove(vma, iova);
    if (idx >= 0 && vma->slab[idx].kind == VMA_NODE_ALLOC) {
        vma->allocated_bytes -= vma->slab[idx].size;
        vma->guard_page_bytes -= vma->slab[idx].guard_bytes;
        vma->active_allocs--;
        free_and_coalesce(vma, idx);
    }
    pthread_mutex_unlock(&vma->lock);
}

m2a_status_t m2a_vma_reserve_window(struct m2a_vma *vma, uint64_t bytes, uint64_t align,
                                    uint64_t *out_base) {
    if (!vma || bytes == 0u || !out_base) {
        return M2A_ERR_INVALID_ARG;
    }
    uint64_t effective_align = m2a_max_u64(vma->quantum, align ? align : vma->quantum);
    if (!m2a_is_pow2_u64(effective_align)) {
        return M2A_ERR_INVALID_ARG;
    }

    uint64_t total_bytes = 0u;
    if (!m2a_align_up_u64(bytes, vma->quantum, &total_bytes)) {
        return M2A_ERR_OVERFLOW;
    }

    pthread_mutex_lock(&vma->lock);
    int32_t idx = -1;
    uint64_t aligned_addr = 0u;
    if (!find_aligned_block(vma, total_bytes, effective_align, &idx, &aligned_addr)) {
        pthread_mutex_unlock(&vma->lock);
        return M2A_ERR_OUT_OF_VA;
    }

    int32_t claimed = -1;
    m2a_status_t st = split_and_claim(vma, idx, aligned_addr, total_bytes, 0u,
                                      VMA_NODE_WINDOW, &claimed);
    if (st == M2A_OK) {
        vma->reserved_window_bytes += total_bytes;
        *out_base = aligned_addr;
    }
    pthread_mutex_unlock(&vma->lock);
    return st;
}

void m2a_vma_release_window(struct m2a_vma *vma, uint64_t base) {
    if (!vma || base == 0u) {
        return;
    }
    pthread_mutex_lock(&vma->lock);
    int32_t idx = ht_remove(vma, base);
    if (idx >= 0 && vma->slab[idx].kind == VMA_NODE_WINDOW) {
        vma->reserved_window_bytes -= vma->slab[idx].size;
        free_and_coalesce(vma, idx);
    }
    pthread_mutex_unlock(&vma->lock);
}

void m2a_vma_get_stats(struct m2a_vma *vma, struct m2a_vma_stats *out) {
    if (!vma || !out) {
        return;
    }
    pthread_mutex_lock(&vma->lock);
    out->total_bytes = vma->va_size;
    out->allocated_bytes = vma->allocated_bytes;
    out->reserved_window_bytes = vma->reserved_window_bytes;
    out->free_bytes = vma->va_size - vma->allocated_bytes - vma->reserved_window_bytes;
    out->active_allocs = vma->active_allocs;
    out->free_blocks = vma->free_blocks;
    out->slab_capacity = vma->slab_cap;
    out->slab_used = vma->slab_used;
    out->guard_page_bytes = vma->guard_page_bytes;
    pthread_mutex_unlock(&vma->lock);
}
