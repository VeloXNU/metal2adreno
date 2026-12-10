#include "hw/a7xx/a7xx_bindless.h"

#include <string.h>

enum {
    M2A_A7XX_FMT_8_UINT           = 0x05u,
    M2A_A7XX_FMT_16_UINT          = 0x18u,
    M2A_A7XX_FMT_32_UINT          = 0x4bu,
    M2A_A7XX_FMT_32_32_UINT       = 0x68u,
    M2A_A7XX_FMT_32_32_32_32_UINT = 0x83u,
    M2A_A7XX_TEX_SWIZ_X           = 0u,
    M2A_A7XX_TEX_SWIZ_Y           = 1u,
    M2A_A7XX_TEX_SWIZ_Z           = 2u,
    M2A_A7XX_TEX_SWIZ_W           = 3u,
    M2A_A7XX_TEX_TYPE_BUFFER      = 4u,
};

enum m2a_a7xx_bindless_desc_size a7xx_bindless_set_desc_size(uint32_t set_idx) {
    /*
     * Bindless ABI layout:
     *   Set 0: VS/CS Stage UBO/SSBO/IBO (64 B)
     *   Set 1: Direct Stage Textures (64 B)
     *   Set 2: Direct Stage Samplers (16 B)
     *   Set 3: Global Texture Heap (64 B)
     *   Set 4: Global Sampler Heap (16 B)
     *   Set 5: Per-pass / extended descriptors (64 B)
     *   Set 6: FS Stage UBO/SSBO/IBO (64 B)
     */
    switch (set_idx) {
        case 2u:
        case 4u:
            return M2A_BINDLESS_DESCRIPTOR_16B;
        default:
            return M2A_BINDLESS_DESCRIPTOR_64B;
    }
}

uint32_t a7xx_bindless_set_stride_bytes(uint32_t set_idx) {
    return (a7xx_bindless_set_desc_size(set_idx) == M2A_BINDLESS_DESCRIPTOR_16B) ? 16u : 64u;
}

void a7xx_pack_ubo_desc64(uint32_t out_dwords[16], uint64_t iova, uint64_t size_bytes) {
    if (!out_dwords) {
        return;
    }
    memset(out_dwords, 0, 16u * sizeof(uint32_t));
    uint64_t vec4s = (size_bytes + 15ULL) / 16ULL;
    if (vec4s > 0x7fffULL) {
        vec4s = 0x7fffULL;
    }
    out_dwords[0] = (uint32_t)(iova & 0xffffffffULL);
    out_dwords[1] = (uint32_t)((iova >> 32) & 0x1ffffULL) |
                    ((uint32_t)(vec4s & 0x7fffULL) << 17);
}

void a7xx_pack_ibo_buf_desc64(uint32_t out_dwords[16], uint64_t iova,
                              uint64_t size_bytes, uint32_t elem_bytes) {
    if (!out_dwords) {
        return;
    }
    memset(out_dwords, 0, 16u * sizeof(uint32_t));

    uint32_t stride = elem_bytes;
    uint32_t fmt = M2A_A7XX_FMT_32_UINT;
    if (stride == 16u) {
        fmt = M2A_A7XX_FMT_32_32_32_32_UINT;
    } else if (stride == 8u) {
        fmt = M2A_A7XX_FMT_32_32_UINT;
    } else if (stride == 2u) {
        fmt = M2A_A7XX_FMT_16_UINT;
    } else if (stride == 1u) {
        fmt = M2A_A7XX_FMT_8_UINT;
    } else {
        stride = 4u;
        fmt = M2A_A7XX_FMT_32_UINT;
    }

    uint64_t base = iova & ~0x3fULL;
    uint32_t texel_offset = (uint32_t)((iova & 0x3fULL) / stride);
    uint64_t elements = (size_bytes + (uint64_t)stride - 1ULL) / (uint64_t)stride;
    if (elements > 0x3fffffffULL) {
        elements = 0x3fffffffULL;
    }
    uint32_t width = (uint32_t)(elements & 0x7fffULL);
    uint32_t height = (uint32_t)((elements >> 15) & 0x7fffULL);

    /* FMT6_*_UINT buffer views are 1-channel; Turnip leaves all swizzles at 0 (X) for isam.v. */
    out_dwords[0] = (fmt << 22);
    out_dwords[1] = width | (height << 15);
    out_dwords[2] = (1u << 4) | ((texel_offset & 0x3fu) << 16) |
                    ((uint32_t)M2A_A7XX_TEX_TYPE_BUFFER << 29);
    out_dwords[4] = (uint32_t)(base & 0xffffffffULL);
    out_dwords[5] = (uint32_t)((base >> 32) & 0x1ffffULL);
}

m2a_status_t a7xx_bindless_prepare_compute(struct m2a_cmdbuf *cb,
                                           struct m2a_device *dev,
                                           const struct m2a_compute_dispatch *disp,
                                           uint64_t out_set_iova[M2A_A7XX_MAX_BINDLESS_SETS],
                                           uint32_t *out_active_mask) {
    if (!disp || !out_set_iova || !out_active_mask) {
        return M2A_ERR_INVALID_ARG;
    }

    uint32_t max_slot[M2A_A7XX_MAX_BINDLESS_SETS];
    bool     has_bindings[M2A_A7XX_MAX_BINDLESS_SETS];
    memset(max_slot, 0, sizeof(max_slot));
    memset(has_bindings, 0, sizeof(has_bindings));
    memset(out_set_iova, 0, sizeof(uint64_t) * M2A_A7XX_MAX_BINDLESS_SETS);

    uint32_t active_mask = 0u;
    for (uint32_t s = 0u; s < M2A_A7XX_MAX_BINDLESS_SETS; s++) {
        if (disp->set_iova_override[s] != 0ULL) {
            out_set_iova[s] = disp->set_iova_override[s];
            active_mask |= (1u << s);
        }
    }

    if (disp->texture_heap) {
        if (cb) {
            m2a_desc_heap_sync_for_gpu(disp->texture_heap);
            m2a_status_t st = m2a_cmdbuf_use_desc_heap(cb, disp->texture_heap);
            if (st != M2A_OK) {
                return st;
            }
        }
        if (out_set_iova[3] == 0ULL) {
            out_set_iova[3] = m2a_desc_heap_base_iova(disp->texture_heap);
            active_mask |= (1u << 3);
        }
    }

    if (disp->sampler_heap) {
        if (cb) {
            m2a_desc_heap_sync_for_gpu(disp->sampler_heap);
            m2a_status_t st = m2a_cmdbuf_use_desc_heap(cb, disp->sampler_heap);
            if (st != M2A_OK) {
                return st;
            }
        }
        if (out_set_iova[4] == 0ULL) {
            out_set_iova[4] = m2a_desc_heap_base_iova(disp->sampler_heap);
            active_mask |= (1u << 4);
        }
    }

    for (uint32_t i = 0u; i < disp->binding_count; i++) {
        const struct m2a_compute_buf_binding *b = &disp->bindings[i];
        if (!b->bo || b->set >= M2A_A7XX_MAX_BINDLESS_SETS) {
            return M2A_ERR_INVALID_ARG;
        }
        if (b->offset > b->bo->logical_size) {
            return M2A_ERR_BOUNDS;
        }
        if (!has_bindings[b->set] || b->slot > max_slot[b->set]) {
            max_slot[b->set] = b->slot;
            has_bindings[b->set] = true;
        }
        if (cb) {
            m2a_status_t st = m2a_cmdbuf_attach_bo(cb, b->bo);
            if (st != M2A_OK) {
                return st;
            }
            if (b->kind == M2A_BINDLESS_BUF_IBO_RW || b->kind == M2A_BINDLESS_BUF_RAW_64B) {
                m2a_flush_record_write(m2a_cmdbuf_flush_state(cb), b->bo,
                                       M2A_FLUSH_UCHE | M2A_INVAL_UCHE);
            } else {
                (void)m2a_flush_consume_read(m2a_cmdbuf_flush_state(cb), b->bo, M2A_INVAL_UCHE);
            }
        }
    }

    if (disp->min_stage_buf_slots > 0u && out_set_iova[0] == 0ULL) {
        has_bindings[0] = true;
        if (max_slot[0] + 1u < disp->min_stage_buf_slots) {
            max_slot[0] = disp->min_stage_buf_slots - 1u;
        }
    }

    for (uint32_t s = 0u; s < M2A_A7XX_MAX_BINDLESS_SETS; s++) {
        if (!has_bindings[s]) {
            continue;
        }
        if (!dev) {
            return M2A_ERR_INVALID_ARG;
        }
        uint32_t stride = a7xx_bindless_set_stride_bytes(s);
        uint64_t table_bytes = (uint64_t)(max_slot[s] + 1u) * stride;
        if (table_bytes < 64ULL) {
            table_bytes = 64ULL;
        }
        struct m2a_bo *tbl_bo = NULL;
        m2a_status_t st = m2a_bo_alloc(dev, table_bytes,
                                       M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                       true, &tbl_bo);
        if (st != M2A_OK) {
            return st;
        }
        uint8_t *map = (uint8_t *)m2a_bo_cpu_map(tbl_bo);
        if (!map) {
            m2a_bo_release(tbl_bo);
            return M2A_ERR_IO;
        }
        uint64_t zero_bytes = (tbl_bo->alloc_size > table_bytes) ? tbl_bo->alloc_size : table_bytes;
        memset(map, 0, (size_t)zero_bytes);

        for (uint32_t i = 0u; i < disp->binding_count; i++) {
            const struct m2a_compute_buf_binding *b = &disp->bindings[i];
            if (b->set != s) {
                continue;
            }
            uint64_t span = b->size_bytes;
            if (span == 0ULL) {
                span = b->bo->logical_size - b->offset;
            } else if (b->offset + span > b->bo->logical_size) {
                m2a_bo_release(tbl_bo);
                return M2A_ERR_BOUNDS;
            }
            uint64_t buf_iova = b->bo->iova + b->offset;
            uint32_t desc[16];
            if (b->kind == M2A_BINDLESS_BUF_RAW_64B) {
                memcpy(desc, b->raw_desc, sizeof(desc));
            } else if (b->kind == M2A_BINDLESS_BUF_UBO) {
                uint64_t ubo_iova = buf_iova;
                uint64_t ubo_span = span;
                (void)m2a_cmdbuf_stage_aligned_ubo(cb, b->bo, b->offset, span,
                                                   &ubo_iova, &ubo_span);
                a7xx_pack_ubo_desc64(desc, ubo_iova, ubo_span);
            } else {
                a7xx_pack_ibo_buf_desc64(desc, buf_iova, span, b->elem_bytes);
            }
            memcpy(map + ((size_t)b->slot * stride), desc, stride);
        }

        m2a_bo_sync_cache(tbl_bo, 0ULL, zero_bytes, M2A_CACHE_CLEAN);
        if (cb) {
            st = m2a_cmdbuf_attach_bo(cb, tbl_bo);
            m2a_bo_release(tbl_bo);
            if (st != M2A_OK) {
                return st;
            }
        }
        out_set_iova[s] = tbl_bo->iova;
        active_mask |= (1u << s);
    }

    *out_active_mask = active_mask;
    return M2A_OK;
}

void a7xx_emit_cs_bindless_bases(struct m2a_cs *cs,
                                  const uint64_t set_iova[M2A_A7XX_MAX_BINDLESS_SETS],
                                  uint32_t active_mask) {
    if (!cs || !set_iova) {
        return;
    }
    for (uint32_t s = 0u; s < M2A_A7XX_MAX_BINDLESS_SETS; s++) {
        if ((active_mask & (1u << s)) == 0u || set_iova[s] == 0ULL) {
            continue;
        }
        a7xx_emit_bindless_base(cs, true, s, set_iova[s], a7xx_bindless_set_desc_size(s));
    }
}
