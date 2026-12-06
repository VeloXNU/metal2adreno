#include "m2a_internal.h"

#include <stdlib.h>
#include <string.h>

struct desc_chunk {
    struct m2a_bo bo;
    uint32_t      slot_start;
    uint32_t      slot_count;
    uint64_t      mapped_iova;
    uint64_t      mapped_bytes;
    bool          dirty_sync;
};

struct delayed_slot {
    uint32_t slot_idx;
    uint64_t retire_epoch;
};

struct m2a_desc_heap {
    struct m2a_device      *dev;
    pthread_mutex_t         lock;
    enum m2a_desc_heap_kind kind;
    uint32_t                slot_stride;
    uint32_t                max_slots;
    uint32_t                chunk_slots;
    uint32_t                mapped_slots;
    uint32_t                next_fresh_slot;
    uint64_t                base_iova;
    bool                    uses_vma_window;

    struct desc_chunk      *chunks;
    uint32_t                chunk_count;
    uint32_t                chunk_cap;

    uint32_t               *slot_gens;
    bool                   *slot_active;

    uint32_t               *free_stack;
    uint32_t                free_top;
    uint32_t                free_cap;

    struct delayed_slot    *delayed;
    uint32_t                delayed_count;
    uint32_t                delayed_cap;

    atomic_bool             inval_dirty;
};

static uint32_t slot_stride_for_kind(enum m2a_desc_heap_kind kind) {
    return (kind == M2A_DESC_HEAP_SAMPLER)
               ? M2A_BINDLESS_SAMP_DESC_SIZE
               : M2A_BINDLESS_TEX_DESC_SIZE;
}

static m2a_status_t heap_map_next_chunk_locked(struct m2a_desc_heap *heap) {
    struct m2a_device *dev = heap->dev;
    if (heap->mapped_slots >= heap->max_slots) {
        return M2A_ERR_OUT_OF_VA;
    }

    uint32_t remain = heap->max_slots - heap->mapped_slots;
    uint32_t add_slots = (remain < heap->chunk_slots) ? remain : heap->chunk_slots;

    uint64_t raw_bytes = 0u;
    if (!m2a_checked_mul_u64(add_slots, heap->slot_stride, &raw_bytes)) {
        return M2A_ERR_OVERFLOW;
    }
    uint64_t chunk_bytes = 0u;
    if (!m2a_align_up_u64(raw_bytes, dev->caps.host_page_size, &chunk_bytes)) {
        return M2A_ERR_OVERFLOW;
    }
    /* Ensure mapped chunk slots fit within page-aligned chunk_bytes */
    uint32_t aligned_slots = (uint32_t)(chunk_bytes / heap->slot_stride);
    if (heap->mapped_slots + aligned_slots > heap->max_slots) {
        aligned_slots = heap->max_slots - heap->mapped_slots;
    }

    if (heap->chunk_count == heap->chunk_cap) {
        uint32_t nc = heap->chunk_cap ? heap->chunk_cap * 2u : 8u;
        struct desc_chunk *arr = (struct desc_chunk *)realloc(heap->chunks, nc * sizeof(*arr));
        if (!arr) {
            return M2A_ERR_NO_MEM;
        }
        heap->chunks = arr;
        heap->chunk_cap = nc;
    }

    struct desc_chunk *ch = &heap->chunks[heap->chunk_count];
    memset(ch, 0, sizeof(*ch));

    uint32_t bo_flags = M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED;
    m2a_status_t st = dev->tr_ops->bo_alloc(dev->tr_ctx, chunk_bytes, bo_flags, &ch->bo);
    if (st != M2A_OK) {
        return st;
    }
    ch->bo.logical_size = chunk_bytes;
    if (ch->bo.alloc_size < chunk_bytes) {
        ch->bo.alloc_size = chunk_bytes;
    }
    ch->bo.flags = bo_flags;
    ch->bo.owner_dev = dev;

    if (heap->uses_vma_window) {
        uint64_t off_bytes = (uint64_t)heap->mapped_slots * (uint64_t)heap->slot_stride;
        uint64_t map_iova = heap->base_iova + off_bytes;
        st = dev->tr_ops->bo_vma_map(dev->tr_ctx, &ch->bo, 0u, map_iova,
                                     chunk_bytes, M2A_PROT_READ);
        if (st != M2A_OK) {
            dev->tr_ops->bo_free(dev->tr_ctx, &ch->bo);
            return st;
        }
        ch->bo.iova = map_iova;
        ch->bo.vma_mapped = true;
        ch->mapped_iova = map_iova;
        ch->mapped_bytes = chunk_bytes;
    } else {
        heap->base_iova = ch->bo.iova;
        ch->mapped_iova = ch->bo.iova;
        ch->mapped_bytes = chunk_bytes;
    }

    void *cpu = dev->tr_ops->bo_cpu_map ? dev->tr_ops->bo_cpu_map(dev->tr_ctx, &ch->bo) : NULL;
    if (!cpu) {
        if (heap->uses_vma_window) {
            dev->tr_ops->bo_vma_unmap(dev->tr_ctx, &ch->bo, ch->mapped_iova, ch->mapped_bytes);
        }
        dev->tr_ops->bo_free(dev->tr_ctx, &ch->bo);
        return M2A_ERR_NO_MEM;
    }
    ch->bo.cpu_ptr = cpu;
    ch->bo.cpu_mapped = true;
    memset(cpu, 0, chunk_bytes);

    ch->slot_start = heap->mapped_slots;
    ch->slot_count = aligned_slots;
    ch->dirty_sync = true;

    heap->mapped_slots += aligned_slots;
    heap->chunk_count++;
    return M2A_OK;
}

m2a_status_t m2a_desc_heap_create(struct m2a_device *dev, const struct m2a_desc_heap_config *cfg,
                                  struct m2a_desc_heap **out_heap) {
    if (!dev || !cfg || cfg->max_slots == 0u || !out_heap) {
        return M2A_ERR_INVALID_ARG;
    }
    if (cfg->kind != M2A_DESC_HEAP_TEXTURE && cfg->kind != M2A_DESC_HEAP_SAMPLER) {
        return M2A_ERR_INVALID_ARG;
    }

    struct m2a_desc_heap *heap = (struct m2a_desc_heap *)calloc(1u, sizeof(*heap));
    if (!heap) {
        return M2A_ERR_NO_MEM;
    }
    if (pthread_mutex_init(&heap->lock, NULL) != 0) {
        M2A_FREE_NULL(heap);
        return M2A_ERR_NO_MEM;
    }

    heap->dev = dev;
    heap->kind = cfg->kind;
    heap->slot_stride = slot_stride_for_kind(cfg->kind);
    heap->max_slots = cfg->max_slots;
    heap->uses_vma_window = (dev->caps.cap_flags & M2A_CAP_CLIENT_IOVA) != 0u;
    heap->chunk_slots = cfg->chunk_slots ? cfg->chunk_slots : cfg->max_slots;
    if (!heap->uses_vma_window || heap->chunk_slots > heap->max_slots) {
        heap->chunk_slots = heap->max_slots;
    }

    heap->slot_gens = (uint32_t *)calloc(heap->max_slots, sizeof(uint32_t));
    heap->slot_active = (bool *)calloc(heap->max_slots, sizeof(bool));
    if (!heap->slot_gens || !heap->slot_active) {
        m2a_desc_heap_destroy(heap);
        return M2A_ERR_NO_MEM;
    }
    for (uint32_t i = 0u; i < heap->max_slots; i++) {
        heap->slot_gens[i] = 1u;
    }
    atomic_init(&heap->inval_dirty, false);

    uint64_t total_raw = 0u;
    if (!m2a_checked_mul_u64(heap->max_slots, heap->slot_stride, &total_raw)) {
        m2a_desc_heap_destroy(heap);
        return M2A_ERR_OVERFLOW;
    }
    uint64_t total_bytes = 0u;
    if (!m2a_align_up_u64(total_raw, dev->caps.host_page_size, &total_bytes)) {
        m2a_desc_heap_destroy(heap);
        return M2A_ERR_OVERFLOW;
    }

    if (heap->uses_vma_window) {
        uint64_t win_align = m2a_max_u64(M2A_GPU_PAGE_SIZE, dev->caps.host_page_size);
        m2a_status_t st = m2a_vma_reserve_window(dev->vma, total_bytes, win_align, &heap->base_iova);
        if (st != M2A_OK) {
            m2a_desc_heap_destroy(heap);
            return st;
        }
    }

    /* Map initial backing chunk so base_iova is immediately backed and valid. */
    m2a_status_t st = heap_map_next_chunk_locked(heap);
    if (st != M2A_OK) {
        m2a_desc_heap_destroy(heap);
        return st;
    }

    *out_heap = heap;
    return M2A_OK;
}

void m2a_desc_heap_destroy(struct m2a_desc_heap *heap) {
    if (!heap) {
        return;
    }
    struct m2a_device *dev = heap->dev;
    for (uint32_t i = 0u; i < heap->chunk_count; i++) {
        struct desc_chunk *ch = &heap->chunks[i];
        if (ch->bo.cpu_mapped && dev->tr_ops->bo_cpu_unmap) {
            dev->tr_ops->bo_cpu_unmap(dev->tr_ctx, &ch->bo);
            ch->bo.cpu_mapped = false;
        }
        if (ch->bo.vma_mapped && dev->tr_ops->bo_vma_unmap) {
            dev->tr_ops->bo_vma_unmap(dev->tr_ctx, &ch->bo, ch->mapped_iova, ch->mapped_bytes);
            ch->bo.vma_mapped = false;
        }
        dev->tr_ops->bo_free(dev->tr_ctx, &ch->bo);
    }
    if (heap->uses_vma_window && heap->base_iova != 0u && dev->vma) {
        m2a_vma_release_window(dev->vma, heap->base_iova);
    }
    M2A_FREE_NULL(heap->chunks);
    M2A_FREE_NULL(heap->slot_gens);
    M2A_FREE_NULL(heap->slot_active);
    M2A_FREE_NULL(heap->free_stack);
    M2A_FREE_NULL(heap->delayed);
    pthread_mutex_destroy(&heap->lock);
    M2A_FREE_NULL(heap);
}

uint64_t m2a_desc_heap_base_iova(const struct m2a_desc_heap *heap) {
    return heap ? heap->base_iova : 0u;
}

uint32_t m2a_desc_heap_slot_stride(const struct m2a_desc_heap *heap) {
    return heap ? heap->slot_stride : 0u;
}

uint32_t m2a_desc_heap_capacity_slots(const struct m2a_desc_heap *heap) {
    return heap ? heap->max_slots : 0u;
}

uint32_t m2a_desc_heap_mapped_slots(const struct m2a_desc_heap *heap) {
    if (!heap) {
        return 0u;
    }
    pthread_mutex_lock((pthread_mutex_t *)&heap->lock);
    uint32_t m = heap->mapped_slots;
    pthread_mutex_unlock((pthread_mutex_t *)&heap->lock);
    return m;
}

static bool can_reclaim_epoch_locked(struct m2a_device *dev, uint64_t retire_epoch) {
    if (retire_epoch == 0u) {
        return true;
    }
    uint64_t max_retired = 0u;
    for (uint32_t q = 0u; q < M2A_MAX_QUEUES; q++) {
        uint64_t r = atomic_load_explicit(&dev->retired_epoch[q], memory_order_acquire);
        if (r > max_retired) {
            max_retired = r;
        }
    }
    if (max_retired < retire_epoch) {
        return false;
    }

    pthread_mutex_lock(&dev->queue_lock);
    for (uint32_t q = 0u; q < M2A_MAX_QUEUES; q++) {
        struct m2a_queue *qu = dev->queues[q];
        if (!qu) {
            continue;
        }
        uint32_t inflight = (uint32_t)atomic_load_explicit(&qu->in_flight_count, memory_order_acquire);
        if (inflight > 0u) {
            uint64_t r = atomic_load_explicit(&dev->retired_epoch[q], memory_order_acquire);
            uint64_t sub = atomic_load_explicit(&qu->last_submitted_epoch, memory_order_acquire);
            if (r < retire_epoch && r < sub) {
                pthread_mutex_unlock(&dev->queue_lock);
                return false;
            }
        }
    }
    pthread_mutex_unlock(&dev->queue_lock);
    return true;
}

static uint32_t reclaim_retired_locked(struct m2a_desc_heap *heap) {
    uint32_t reclaimed = 0u;
    uint32_t write_idx = 0u;

    for (uint32_t i = 0u; i < heap->delayed_count; i++) {
        struct delayed_slot ds = heap->delayed[i];
        if (can_reclaim_epoch_locked(heap->dev, ds.retire_epoch)) {
            uint32_t next_gen = heap->slot_gens[ds.slot_idx] + 1u;
            if (next_gen == 0u) {
                next_gen = 1u;
            }
            heap->slot_gens[ds.slot_idx] = next_gen;
            heap->slot_active[ds.slot_idx] = false;

            if (heap->free_top == heap->free_cap) {
                uint32_t nc = heap->free_cap ? heap->free_cap * 2u : 64u;
                uint32_t *nf = (uint32_t *)realloc(heap->free_stack, nc * sizeof(*nf));
                if (nf) {
                    heap->free_stack = nf;
                    heap->free_cap = nc;
                }
            }
            if (heap->free_top < heap->free_cap) {
                heap->free_stack[heap->free_top++] = ds.slot_idx;
                reclaimed++;
            } else {
                heap->delayed[write_idx++] = ds;
            }
        } else {
            heap->delayed[write_idx++] = ds;
        }
    }
    heap->delayed_count = write_idx;
    return reclaimed;
}

m2a_status_t m2a_desc_heap_alloc_slot(struct m2a_desc_heap *heap, uint64_t *out_resource_id) {
    if (!heap || !out_resource_id) {
        return M2A_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&heap->lock);
    (void)reclaim_retired_locked(heap);

    uint32_t slot_idx = 0u;
    if (heap->free_top > 0u) {
        slot_idx = heap->free_stack[--heap->free_top];
    } else {
        if (heap->next_fresh_slot >= heap->max_slots) {
            pthread_mutex_unlock(&heap->lock);
            return M2A_ERR_OUT_OF_VA;
        }
        if (heap->next_fresh_slot >= heap->mapped_slots) {
            m2a_status_t st = heap_map_next_chunk_locked(heap);
            if (st != M2A_OK) {
                pthread_mutex_unlock(&heap->lock);
                return st;
            }
        }
        slot_idx = heap->next_fresh_slot++;
    }

    heap->slot_active[slot_idx] = true;
    uint32_t gen = heap->slot_gens[slot_idx];
    pthread_mutex_unlock(&heap->lock);

    *out_resource_id = ((uint64_t)gen << 32) | (uint64_t)slot_idx;
    return M2A_OK;
}

static struct desc_chunk *find_chunk_for_slot_locked(struct m2a_desc_heap *heap, uint32_t slot_idx) {
    for (uint32_t i = 0u; i < heap->chunk_count; i++) {
        struct desc_chunk *ch = &heap->chunks[i];
        if (slot_idx >= ch->slot_start && slot_idx < ch->slot_start + ch->slot_count) {
            return ch;
        }
    }
    return NULL;
}

m2a_status_t m2a_desc_heap_write_slot(struct m2a_desc_heap *heap, uint64_t resource_id,
                                      const void *desc_bytes, size_t size) {
    if (!heap || !desc_bytes || size == 0u || size > heap->slot_stride) {
        return M2A_ERR_INVALID_ARG;
    }
    uint32_t slot_idx = (uint32_t)(resource_id & 0xffffffffu);
    uint32_t gen_tag = (uint32_t)(resource_id >> 32);

    pthread_mutex_lock(&heap->lock);
    if (slot_idx >= heap->mapped_slots || !heap->slot_active[slot_idx] ||
        heap->slot_gens[slot_idx] != gen_tag) {
        pthread_mutex_unlock(&heap->lock);
        return M2A_ERR_BAD_HANDLE;
    }
    struct desc_chunk *ch = find_chunk_for_slot_locked(heap, slot_idx);
    if (!ch || !ch->bo.cpu_ptr) {
        pthread_mutex_unlock(&heap->lock);
        return M2A_ERR_IO;
    }

    size_t rel_off = (size_t)(slot_idx - ch->slot_start) * (size_t)heap->slot_stride;
    uint8_t *dst = (uint8_t *)ch->bo.cpu_ptr + rel_off;
    memcpy(dst, desc_bytes, size);
    if (size < heap->slot_stride) {
        memset(dst + size, 0, heap->slot_stride - size);
    }
    ch->dirty_sync = true;

    /* Gen7 Errata #7: Writing a new descriptor slot into a previously zeroed cache line
     * requires invalidating UCHE/TPL1 descriptor caches before GPU consumption. */
    atomic_store_explicit(&heap->inval_dirty, true, memory_order_release);

    pthread_mutex_unlock(&heap->lock);
    return M2A_OK;
}

bool m2a_desc_heap_validate_id(const struct m2a_desc_heap *heap, uint64_t resource_id) {
    if (!heap) {
        return false;
    }
    uint32_t slot_idx = (uint32_t)(resource_id & 0xffffffffu);
    uint32_t gen_tag = (uint32_t)(resource_id >> 32);

    pthread_mutex_lock((pthread_mutex_t *)&heap->lock);
    bool ok = (slot_idx < heap->max_slots) &&
              heap->slot_active[slot_idx] &&
              (heap->slot_gens[slot_idx] == gen_tag);
    pthread_mutex_unlock((pthread_mutex_t *)&heap->lock);
    return ok;
}

m2a_status_t m2a_desc_heap_free_slot_at_epoch(struct m2a_desc_heap *heap, uint64_t resource_id,
                                              uint64_t retire_epoch) {
    if (!heap) {
        return M2A_ERR_INVALID_ARG;
    }
    uint32_t slot_idx = (uint32_t)(resource_id & 0xffffffffu);
    uint32_t gen_tag = (uint32_t)(resource_id >> 32);

    pthread_mutex_lock(&heap->lock);
    if (slot_idx >= heap->max_slots || !heap->slot_active[slot_idx] ||
        heap->slot_gens[slot_idx] != gen_tag) {
        pthread_mutex_unlock(&heap->lock);
        return M2A_ERR_BAD_HANDLE;
    }

    /* Immediately invalidate CPU gen_tag visibility while holding GPU slot until retire_epoch. */
    heap->slot_active[slot_idx] = false;

    if (heap->delayed_count == heap->delayed_cap) {
        uint32_t nc = heap->delayed_cap ? heap->delayed_cap * 2u : 64u;
        struct delayed_slot *nd = (struct delayed_slot *)realloc(heap->delayed, nc * sizeof(*nd));
        if (!nd) {
            pthread_mutex_unlock(&heap->lock);
            return M2A_ERR_NO_MEM;
        }
        heap->delayed = nd;
        heap->delayed_cap = nc;
    }
    heap->delayed[heap->delayed_count].slot_idx = slot_idx;
    heap->delayed[heap->delayed_count].retire_epoch = retire_epoch;
    heap->delayed_count++;

    pthread_mutex_unlock(&heap->lock);
    return M2A_OK;
}

uint32_t m2a_desc_heap_reclaim_retired(struct m2a_desc_heap *heap) {
    if (!heap) {
        return 0u;
    }
    pthread_mutex_lock(&heap->lock);
    uint32_t n = reclaim_retired_locked(heap);
    pthread_mutex_unlock(&heap->lock);
    return n;
}

bool m2a_desc_heap_consume_inval_dirty(struct m2a_desc_heap *heap) {
    if (!heap) {
        return false;
    }
    return atomic_exchange_explicit(&heap->inval_dirty, false, memory_order_acq_rel);
}

void m2a_desc_heap_sync_for_gpu(struct m2a_desc_heap *heap) {
    if (!heap || !heap->dev) {
        return;
    }
    struct m2a_device *dev = heap->dev;
    pthread_mutex_lock(&heap->lock);
    for (uint32_t i = 0u; i < heap->chunk_count; i++) {
        struct desc_chunk *ch = &heap->chunks[i];
        if (ch->dirty_sync) {
            if (!(dev->caps.cap_flags & M2A_CAP_IO_COHERENT) && dev->tr_ops->bo_sync_cache) {
                dev->tr_ops->bo_sync_cache(dev->tr_ctx, &ch->bo, 0u,
                                           ch->mapped_bytes, M2A_CACHE_CLEAN);
            }
            ch->dirty_sync = false;
        }
    }
    pthread_mutex_unlock(&heap->lock);
}
