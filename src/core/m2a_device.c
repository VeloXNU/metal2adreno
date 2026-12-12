#include "m2a_internal.h"

#include <stdlib.h>
#include <string.h>

static void populate_chip_info(const struct m2a_gpu_caps *caps, struct m2a_chip_info *chip) {
    memset(chip, 0, sizeof(*chip));
    chip->chip_id = caps->chip_id;
    chip->gpu_id = caps->gpu_id;
    chip->gen = (caps->gpu_id >= 800u) ? M2A_GEN_8XX : M2A_GEN_7XX;
    chip->gmem_bytes = caps->gmem_bytes;
    chip->gmem_base = caps->gmem_base;
    chip->uche_trap_base = caps->uche_trap_base;
    chip->va_start = caps->va_start;
    chip->va_size = caps->va_size;
    chip->highest_bank_bit = caps->highest_bank_bit;
    chip->ubwc_swizzle = caps->ubwc_swizzle;
    chip->macrotile_mode = caps->macrotile_mode;
    chip->ubwc_version = caps->ubwc_version;
    chip->has_bv_br = (chip->gen >= M2A_GEN_7XX);
    chip->has_hw_binning = true;
    chip->load_consts_preamble = true;
    chip->needs_rtu_wa = false;
    chip->kernel_protected_regs = (caps->cap_flags & M2A_CAP_KERNEL_PROTECTED) != 0u;
}

m2a_status_t m2a_device_create(const struct m2a_transport_ops *tr_ops, void *tr_ctx,
                               const struct m2a_device_config *cfg,
                               struct m2a_device **out_dev) {
    if (!tr_ops || !out_dev ||
        !tr_ops->query_caps || !tr_ops->bo_alloc || !tr_ops->bo_free ||
        !tr_ops->queue_create || !tr_ops->queue_destroy ||
        !tr_ops->submit || !tr_ops->wait_fence) {
        return M2A_ERR_INVALID_ARG;
    }

    struct m2a_device *dev = (struct m2a_device *)calloc(1u, sizeof(*dev));
    if (!dev) {
        return M2A_ERR_NO_MEM;
    }

    dev->tr_ops = tr_ops;
    dev->tr_ctx = tr_ctx;

    m2a_status_t st = tr_ops->query_caps(tr_ctx, &dev->caps);
    if (st != M2A_OK) {
        goto cleanup;
    }

    if (dev->caps.host_page_size < M2A_GPU_PAGE_SIZE ||
        !m2a_is_pow2_u64(dev->caps.host_page_size)) {
        st = M2A_ERR_INVALID_ARG;
        goto cleanup;
    }

    if (dev->caps.cap_flags & M2A_CAP_CLIENT_IOVA) {
        if (!tr_ops->bo_vma_map || !tr_ops->bo_vma_unmap) {
            st = M2A_ERR_INVALID_ARG;
            goto cleanup;
        }
        dev->vma = m2a_vma_create(dev->caps.va_start, dev->caps.va_size,
                                  dev->caps.host_page_size);
        if (!dev->vma) {
            st = M2A_ERR_NO_MEM;
            goto cleanup;
        }
    }

    populate_chip_info(&dev->caps, &dev->chip_info);

    /* Initialize global monotonic 64-bit epoch vector ONCE at device creation. */
    atomic_init(&dev->next_epoch, 0u);
    for (uint32_t i = 0u; i < M2A_MAX_QUEUES; i++) {
        atomic_init(&dev->retired_epoch[i], 0u);
    }
    atomic_init(&dev->commit_seq_gen, 0u);
    atomic_init(&dev->total_in_flight, 0u);
    atomic_init(&dev->last_submit_ns, 0u);
    atomic_init(&dev->border_color_bo, NULL);
    atomic_init(&dev->clear3d, NULL);

    dev->arena_fl = m2a_arena_freelist_create(16u * 1024u, 32u);
    if (!dev->arena_fl) {
        st = M2A_ERR_NO_MEM;
        goto cleanup;
    }

    uint64_t default_pool = (dev->caps.cap_flags & M2A_CAP_CLIENT_IOVA)
                                ? (512ULL * 1024ULL * 1024ULL)
                                : (64ULL * 1024ULL * 1024ULL);
    uint64_t pool_max = (cfg && cfg->bo_pool_max_bytes > 0u)
                            ? cfg->bo_pool_max_bytes
                            : default_pool;
    m2a_bo_pool_init(&dev->bo_pool, pool_max);

    if (pthread_mutex_init(&dev->cpu_map_lock, NULL) != 0) {
        st = M2A_ERR_NO_MEM;
        goto cleanup_pool;
    }
    if (pthread_mutex_init(&dev->queue_lock, NULL) != 0) {
        pthread_mutex_destroy(&dev->cpu_map_lock);
        st = M2A_ERR_NO_MEM;
        goto cleanup_pool;
    }

    st = m2a_retire_worker_start(dev);
    if (st != M2A_OK) {
        pthread_mutex_destroy(&dev->queue_lock);
        pthread_mutex_destroy(&dev->cpu_map_lock);
        goto cleanup_pool;
    }

    *out_dev = dev;
    return M2A_OK;

cleanup_pool:
    m2a_bo_pool_destroy(dev);
cleanup:
    if (dev->arena_fl) {
        m2a_arena_freelist_destroy(dev->arena_fl);
    }
    if (dev->vma) {
        m2a_vma_destroy(dev->vma);
    }
    M2A_FREE_NULL(dev);
    return st;
}

void m2a_device_destroy(struct m2a_device *dev) {
    if (!dev) {
        return;
    }

    (void)m2a_device_wait_idle(dev);
    m2a_retire_worker_stop(dev);
    m2a_bo_pool_destroy(dev);

    pthread_mutex_destroy(&dev->queue_lock);
    pthread_mutex_destroy(&dev->cpu_map_lock);
    if (dev->arena_fl) {
        m2a_arena_freelist_destroy(dev->arena_fl);
        dev->arena_fl = NULL;
    }
    if (dev->vma) {
        m2a_vma_destroy(dev->vma);
        dev->vma = NULL;
    }
    M2A_FREE_NULL(dev);
}

const struct m2a_gpu_caps *m2a_device_caps(const struct m2a_device *dev) {
    return dev ? &dev->caps : NULL;
}

const struct m2a_chip_info *m2a_device_chip_info(const struct m2a_device *dev) {
    return dev ? &dev->chip_info : NULL;
}

struct m2a_vma *m2a_device_vma(struct m2a_device *dev) {
    return dev ? dev->vma : NULL;
}

uint64_t m2a_device_next_epoch(const struct m2a_device *dev) {
    if (!dev) {
        return 0u;
    }
    return atomic_load_explicit(&dev->next_epoch, memory_order_acquire);
}

uint64_t m2a_device_retired_epoch(const struct m2a_device *dev, uint32_t qslot) {
    if (!dev || qslot >= M2A_MAX_QUEUES) {
        return 0u;
    }
    return atomic_load_explicit(&dev->retired_epoch[qslot], memory_order_acquire);
}

m2a_status_t m2a_device_wait_idle(struct m2a_device *dev) {
    if (!dev) {
        return M2A_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&dev->retire_lock);
    while (dev->retire_head != NULL) {
        pthread_cond_wait(&dev->retire_idle_cond, &dev->retire_lock);
    }
    pthread_mutex_unlock(&dev->retire_lock);
    return M2A_OK;
}

static uint32_t m2a_core_rd32be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint32_t m2a_core_rd32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t m2a_core_rd64le(const uint8_t *p) {
    uint64_t v = 0ULL;
    for (int i = 7; i >= 0; i--) {
        v = (v << 8) | (uint64_t)p[i];
    }
    return v;
}

static bool m2a_find_macho_metallib_slice(const uint8_t *buf,
                                          size_t size,
                                          const void **out_slice,
                                          size_t *out_size) {
    if (size < 32u || m2a_core_rd32le(buf) != 0xfeedfacfu) {
        return false;
    }
    uint32_t ncmds = m2a_core_rd32le(buf + 16u);
    uint32_t sizeofcmds = m2a_core_rd32le(buf + 20u);
    if (32ULL + (uint64_t)sizeofcmds > (uint64_t)size) {
        return false;
    }
    size_t limit = 32u + (size_t)sizeofcmds;
    size_t off = 32u;
    for (uint32_t c = 0u; c < ncmds && off + 8u <= limit; c++) {
        uint32_t cmd = m2a_core_rd32le(buf + off);
        uint32_t cmdsize = m2a_core_rd32le(buf + off + 4u);
        if (cmdsize < 8u || off + (size_t)cmdsize > limit) {
            break;
        }
        if (cmd == 0x19u && cmdsize >= 72u) {
            uint32_t nsects = m2a_core_rd32le(buf + off + 64u);
            size_t soff = off + 72u;
            for (uint32_t s = 0u; s < nsects && soff + 80u <= off + (size_t)cmdsize; s++) {
                if (strncmp((const char *)(buf + soff), "__metallib", 16u) == 0 &&
                    strncmp((const char *)(buf + soff + 16u), "__TEXT", 16u) == 0) {
                    uint64_t ssz = m2a_core_rd64le(buf + soff + 40u);
                    uint32_t soff32 = m2a_core_rd32le(buf + soff + 48u);
                    if ((uint64_t)soff32 + ssz <= (uint64_t)size &&
                        ssz >= 0x58ULL &&
                        memcmp(buf + soff32, "MTLB", 4u) == 0) {
                        *out_slice = buf + soff32;
                        *out_size = (size_t)ssz;
                        return true;
                    }
                }
                soff += 80u;
            }
        }
        off += (size_t)cmdsize;
    }
    return false;
}

bool m2a_unwrap_fat_metallib_slice(const void *data,
                                   size_t size,
                                   const void **out_slice,
                                   size_t *out_size) {
    if (out_slice) {
        *out_slice = NULL;
    }
    if (out_size) {
        *out_size = 0u;
    }
    if (!data || size < 8u || !out_slice || !out_size) {
        return false;
    }
    const uint8_t *b = (const uint8_t *)data;
    if (size >= 0x58u && memcmp(b, "MTLB", 4u) == 0) {
        *out_slice = data;
        *out_size = size;
        return true;
    }
    if (size >= 32u && m2a_core_rd32le(b) == 0xfeedfacfu) {
        return m2a_find_macho_metallib_slice(b, size, out_slice, out_size);
    }
    if (m2a_core_rd32be(b) != 0xcafebabeu) {
        return false;
    }
    uint32_t nfat = m2a_core_rd32be(b + 4u);
    if (nfat > 64u) {
        nfat = 64u;
    }
    for (uint32_t i = 0u; i < nfat; i++) {
        size_t ent_off = 8u + (size_t)i * 20u;
        if (ent_off + 20u > size) {
            break;
        }
        uint32_t slice_off = m2a_core_rd32be(b + ent_off + 8u);
        uint32_t slice_sz = m2a_core_rd32be(b + ent_off + 12u);
        if ((uint64_t)slice_off + (uint64_t)slice_sz > (uint64_t)size) {
            continue;
        }
        if (slice_sz >= 0x58u && memcmp(b + slice_off, "MTLB", 4u) == 0) {
            *out_slice = b + slice_off;
            *out_size = (size_t)slice_sz;
            return true;
        }
        if (slice_sz >= 32u && m2a_core_rd32le(b + slice_off) == 0xfeedfacfu &&
            m2a_find_macho_metallib_slice(b + slice_off, (size_t)slice_sz, out_slice, out_size)) {
            return true;
        }
    }
    return false;
}

void m2a_device_send_log_note(struct m2a_device *dev, const char *line) {
    if (!dev || !line || !line[0] || !dev->tr_ops || !dev->tr_ops->send_note) {
        return;
    }
    uint32_t words[30];
    memset(words, 0, sizeof(words));
    size_t len = strlen(line);
    if (len >= sizeof(words)) {
        len = sizeof(words) - 1u;
    }
    memcpy(words, line, len);
    uint32_t word_cnt = (uint32_t)((len + 1u + 3u) / 4u);
    dev->tr_ops->send_note(dev->tr_ctx, M2A_NOTE_TRACE_LOG_LINE, words, word_cnt);
}

void m2a_device_send_bb_seq_note(struct m2a_device *dev, uint32_t gen,
                                 uint32_t comm, uint32_t done) {
    if (!dev || !dev->tr_ops || !dev->tr_ops->send_note) {
        return;
    }
    uint32_t words[4] = { 0x4e544342u, gen, comm, done };
    dev->tr_ops->send_note(dev->tr_ctx, M2A_NOTE_POST_SUBMIT_ENCODE_DONE, words, 4u);
}

m2a_status_t m2a_device_register_ubwc_shadow(struct m2a_device *dev,
                                             uint64_t linear_va,
                                             uint64_t shadow_handle,
                                             uint32_t data_offset, uint32_t data_pitch,
                                             uint32_t meta_offset, uint32_t meta_pitch,
                                             uint32_t width, uint32_t height,
                                             uint32_t flags) {
    if (!dev || !dev->tr_ops || !dev->tr_ops->register_ubwc_shadow) {
        return M2A_ERR_UNSUPPORTED;
    }
    return dev->tr_ops->register_ubwc_shadow(dev->tr_ctx, linear_va, shadow_handle,
                                             data_offset, data_pitch,
                                             meta_offset, meta_pitch,
                                             width, height, flags);
}

static m2a_status_t m2a_device_xproc_ubwc_call(struct m2a_device *dev,
                                               uint32_t op,
                                               uint64_t linear_va,
                                               uint64_t shadow_handle,
                                               uint32_t base_fmt,
                                               uint32_t data_offset, uint32_t data_pitch,
                                               uint32_t meta_offset, uint32_t meta_pitch,
                                               uint32_t width, uint32_t height,
                                               uint32_t ios_seed,
                                               struct m2a_xproc_ubwc_info *out_info) {
    if (!dev || !dev->tr_ops || !dev->tr_ops->xproc_ubwc || !out_info) {
        return M2A_ERR_UNSUPPORTED;
    }
    return dev->tr_ops->xproc_ubwc(dev->tr_ctx, op, linear_va, shadow_handle,
                                   base_fmt, data_offset, data_pitch,
                                   meta_offset, meta_pitch, width, height,
                                   ios_seed, out_info);
}

m2a_status_t m2a_device_xproc_ubwc_register(struct m2a_device *dev,
                                            uint64_t linear_va,
                                            uint64_t shadow_handle,
                                            uint32_t base_fmt,
                                            uint32_t data_offset, uint32_t data_pitch,
                                            uint32_t meta_offset, uint32_t meta_pitch,
                                            uint32_t width, uint32_t height,
                                            uint32_t ios_seed,
                                            uint32_t *out_gen) {
    struct m2a_xproc_ubwc_info info;
    m2a_status_t st = m2a_device_xproc_ubwc_call(dev, 1u, linear_va, shadow_handle,
                                                 base_fmt, data_offset, data_pitch,
                                                 meta_offset, meta_pitch, width, height,
                                                 ios_seed, &info);
    if (st == M2A_OK && out_gen) {
        *out_gen = info.gen;
    }
    return st;
}

m2a_status_t m2a_device_xproc_ubwc_update_seed(struct m2a_device *dev,
                                               uint64_t linear_va,
                                               uint32_t ios_seed,
                                               uint32_t *out_gen) {
    struct m2a_xproc_ubwc_info info;
    m2a_status_t st = m2a_device_xproc_ubwc_call(dev, 2u, linear_va, 0ULL,
                                                 0u, 0u, 0u, 0u, 0u, 0u, 0u,
                                                 ios_seed, &info);
    if (st == M2A_OK && out_gen) {
        *out_gen = info.gen;
    }
    return st;
}

m2a_status_t m2a_device_xproc_ubwc_unregister(struct m2a_device *dev,
                                              uint64_t linear_va) {
    struct m2a_xproc_ubwc_info info;
    return m2a_device_xproc_ubwc_call(dev, 3u, linear_va, 0ULL,
                                      0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, &info);
}

m2a_status_t m2a_device_xproc_ubwc_lookup_import(struct m2a_device *dev,
                                                 uint64_t linear_va,
                                                 uint32_t expected_gen,
                                                 struct m2a_xproc_ubwc_info *out_info) {
    return m2a_device_xproc_ubwc_call(dev, 4u, linear_va, (uint64_t)expected_gen,
                                      0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, out_info);
}

void m2a_device_set_border_color_bo(struct m2a_device *dev, struct m2a_bo *bo) {
    if (!dev) {
        return;
    }
    atomic_store_explicit(&dev->border_color_bo, bo, memory_order_release);
}

struct m2a_bo *m2a_device_border_color_bo(const struct m2a_device *dev) {
    if (!dev) {
        return NULL;
    }
    return atomic_load_explicit(&dev->border_color_bo, memory_order_acquire);
}

void m2a_device_set_clear3d(struct m2a_device *dev, const struct a7xx_sysmem_clear3d *c3) {
    if (!dev) {
        return;
    }
    atomic_store_explicit(&dev->clear3d, c3, memory_order_release);
}

const struct a7xx_sysmem_clear3d *m2a_device_clear3d(const struct m2a_device *dev) {
    if (!dev) {
        return NULL;
    }
    return atomic_load_explicit(&dev->clear3d, memory_order_acquire);
}

bool m2a_device_bo_is_retired(const struct m2a_device *dev, const struct m2a_bo *bo) {
    if (!dev || !bo) {
        return true;
    }
    return m2a_bo_is_retired(dev, bo);
}
