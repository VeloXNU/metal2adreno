#include "m2a/m2a_ios_abi.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurfaceRef.h>
#include <mach/mach.h>

static void ios_flush_cpu_dcache_range(void *base, uint64_t total_bytes,
                                       uint64_t offset, uint64_t bytes,
                                       bool invalidate) {
    if (!base || total_bytes == 0u || bytes == 0u || offset >= total_bytes) {
        return;
    }
    uint64_t avail = total_bytes - offset;
    uint64_t span = (bytes < avail) ? bytes : avail;
#if defined(__aarch64__)
    /* Note: Apple's libsystem_platform sys_dcache_flush() is a no-op (dsb ish; ret).
     * Use dc cvac for clean-only (safe on PROT_READ noCopy mappings such as Assets.car)
     * and dc civac when invalidating writable IOSurfaces / GPU-written buffers. */
    uintptr_t cur = ((uintptr_t)base + (uintptr_t)offset) & ~(uintptr_t)63ULL;
    uintptr_t end = (uintptr_t)base + (uintptr_t)(offset + span);
    if (end > cur) {
        __asm__ volatile("dsb ish" ::: "memory");
        if (invalidate) {
            for (; cur < end; cur += 64u) {
                __asm__ volatile("dc civac, %0" :: "r"(cur) : "memory");
            }
        } else {
            for (; cur < end; cur += 64u) {
                __asm__ volatile("dc cvac, %0" :: "r"(cur) : "memory");
            }
        }
        __asm__ volatile("dsb ish" ::: "memory");
    }
#else
    (void)span;
    (void)invalidate;
#endif
}
#else
static inline void ios_flush_cpu_dcache_range(void *base, uint64_t total_bytes,
                                              uint64_t offset, uint64_t bytes,
                                              bool invalidate) {
    (void)base;
    (void)total_bytes;
    (void)offset;
    (void)bytes;
    (void)invalidate;
}
#endif

#define IOS_MOCK_MAX_BOS       4096u
#define IOS_MOCK_MAX_VMA_MAPS  8192u
#define IOS_MAX_TRACKED_BOS    8192u
#define IOS_BO_HASH_CAP        16384u
#define IOS_MAX_VMA_MAPS       16384u
#define IOS_MAX_MOCK_SURF      256u
#define IOS_MAX_INLINE_BYTES   4096u
#define IOS_VMA_CACHE_CAP      256u
#define IOS_SERVICE_NAME_LEN   128u
#define IOS_V2_DEFAULT_WAIT_NS 5000000000ULL

enum ios_bo_slot_state {
    IOS_BO_SLOT_EMPTY     = 0,
    IOS_BO_SLOT_USED      = 1,
    IOS_BO_SLOT_TOMBSTONE = 2,
};

struct ios_tracked_bo {
    uint8_t  slot_state;
    bool     in_use;
    bool     cpu_mapped;
    bool     host_imported;
    bool     seed_valid;
    uint32_t cpu_token;
    uint32_t surface_id;
    uint32_t last_cleaned_seed;
    uint32_t nocopy_vm_flags;
    uint32_t flags;
    uint64_t handle;
    uint64_t logical_size;
    uint64_t alloc_size;
    void    *retained_surface;
    void    *surface_cpu_addr;
    uint64_t cpu_map_addr;
};

struct ios_tracked_vma {
    bool     in_use;
    uint64_t bo_handle;
    uint64_t iova;
    uint64_t map_bytes;
};

/* --------------------------------------------------------------------------
 * Built-in Mock IOKit + IOSurface Backend (Host ABI Verification & Offline Tests)
 * -------------------------------------------------------------------------- */

struct ios_mock_bo {
    bool     in_use;
    uint64_t handle;
    uint64_t alloc_size;
    uint32_t flags;
    uint32_t cpu_token;
    uint32_t surface_id;
    uint8_t *owned_backing;
    void    *external_backing;
    bool     cpu_mapped;
};

struct ios_mock_vma_map {
    bool     in_use;
    uint64_t bo_handle;
    uint64_t bo_offset;
    uint64_t iova;
    uint64_t map_bytes;
    uint32_t prot_flags;
};

struct ios_mock_queue {
    bool     in_use;
    uint64_t qid;
    uint32_t qslot;
    uint32_t priority;
    uint64_t next_fence;
};

struct ios_mock_surface {
    bool     in_use;
    uint32_t surface_id;
    void    *backing;
    uint64_t bytes;
    uint32_t refcnt;
    uint32_t seed;
};

struct ios_mock_state {
    pthread_mutex_t               lock;
    bool                          connected;
    uint64_t                      conn_id;
    char                          opened_service[IOS_SERVICE_NAME_LEN];
    uint32_t                      opened_type;
    struct m2a_ios_selector_table selectors;
    bool                          abi_v2;
    uint32_t                      tunnel_magic;
    uint32_t                      tunnel_carrier_sel;

    struct ios_mock_bo            bos[IOS_MOCK_MAX_BOS];
    struct ios_mock_vma_map       maps[IOS_MOCK_MAX_VMA_MAPS];
    struct ios_mock_queue         queues[M2A_MAX_QUEUES];
    struct ios_mock_surface       surfaces[IOS_MAX_MOCK_SURF];

    uint64_t                      next_bo_handle;
    uint32_t                      next_cpu_token;
    uint64_t                      next_qid;
    uint64_t                      max_fence;
    uint32_t                      fg_priority;
    uint32_t                      bg_priority;
    uint64_t                      clean_count;
    uint64_t                      inval_count;
    uint64_t                      note_count;
    uint64_t                      submit_count;
    uint64_t                      tunnel_call_count;
    uint32_t                      last_selector;
    uint32_t                      host_page_size;
    uint32_t                      host_vm_flags;
};

struct m2a_ios_ctx {
    pthread_mutex_t               lock;
    struct m2a_ios_transport_cfg  cfg;
    char                          service_name[IOS_SERVICE_NAME_LEN];
    bool                          service_explicit;
    uint32_t                      open_type;
    enum m2a_ios_abi_mode         abi_mode;
    struct m2a_ios_selector_table selectors;
    const struct m2a_ios_iokit_vtable *vt;
    void                         *vt_ctx;
    bool                          owns_mock;
    struct ios_mock_state        *mock;

    bool                          abi_v2;
    bool                          use_tunnel;
    uint32_t                      tunnel_magic;
    uint32_t                      tunnel_carrier_sel;
    bool                          tunnel_carrier_fixed;
    uint64_t                      max_bo_bytes;

    uint64_t                      conn;
    uint64_t                      snap_conn;
    struct m2a_gpu_caps           caps;
    struct ios_tracked_bo         bos[IOS_BO_HASH_CAP];
    uint32_t                      bo_count;
    struct ios_tracked_vma        vma_maps[IOS_MAX_VMA_MAPS];
    uint32_t                      vma_count;
    struct ios_tracked_vma        vma_cache[IOS_VMA_CACHE_CAP];
    struct m2a_ios_transport_stats stats;
    atomic_uint_fast64_t          atomic_cache_clean_count;
    atomic_uint_fast64_t          atomic_cache_inval_count;
    atomic_uint_fast64_t          atomic_iosurf_clean_skip_count;
    atomic_uint_fast64_t          atomic_iosurf_clean_run_count;
    atomic_uint_fast64_t          atomic_iosurf_clean_kib;
    atomic_uint_fast64_t          atomic_nocopy_clean_run_count;
    atomic_uint_fast64_t          atomic_nocopy_clean_kib;
    atomic_uint_fast64_t          atomic_nocopy_ro_skip_count;
    atomic_uint_fast64_t          atomic_nocopy_ro_skip_kib;
    atomic_uint_fast64_t          atomic_nocopy_sro_clean_count;
    atomic_uint_fast64_t          atomic_nocopy_sro_clean_kib;
};

static uint32_t detect_host_page_size(void) {
    long ps = sysconf(_SC_PAGESIZE);
    if (ps < (long)M2A_GPU_PAGE_SIZE) {
        return M2A_GPU_PAGE_SIZE;
    }
    return (uint32_t)ps;
}

static void init_default_selectors(struct m2a_ios_selector_table *sel) {
    sel->query_caps          = M2A_IOS_SEL_QUERY_CAPS;
    sel->bo_alloc            = M2A_IOS_SEL_BO_ALLOC;
    sel->bo_free             = M2A_IOS_SEL_BO_FREE;
    sel->bo_vma_map          = M2A_IOS_SEL_BO_VMA_MAP;
    sel->bo_vma_unmap        = M2A_IOS_SEL_BO_VMA_UNMAP;
    sel->bo_import_iosurface = M2A_IOS_SEL_BO_IMPORT_IOSURFACE;
    sel->bo_sync_cache       = M2A_IOS_SEL_BO_SYNC_CACHE;
    sel->queue_create        = M2A_IOS_SEL_QUEUE_CREATE;
    sel->queue_destroy       = M2A_IOS_SEL_QUEUE_DESTROY;
    sel->submit              = M2A_IOS_SEL_SUBMIT;
    sel->wait_fence          = M2A_IOS_SEL_WAIT_FENCE;
    sel->read_timestamp      = M2A_IOS_SEL_READ_TIMESTAMP;
    sel->set_priority        = M2A_IOS_SEL_SET_PRIORITY;
    sel->send_note           = M2A_IOS_SEL_SEND_NOTE;
}

void m2a_ios_default_config(struct m2a_ios_transport_cfg *out_cfg) {
    if (!out_cfg) {
        return;
    }
    memset(out_cfg, 0, sizeof(*out_cfg));
    init_default_selectors(&out_cfg->selectors);
}

m2a_status_t m2a_ios_pack_submit_payload(uint64_t qid,
                                         const struct m2a_ib *ibs, uint32_t ib_count,
                                         const struct m2a_sync_point *waits, uint32_t wait_count,
                                         const struct m2a_sync_point *signals, uint32_t signal_count,
                                         void *out_buf, size_t out_cap, size_t *out_written) {
    if (qid == 0u || !out_written) {
        return M2A_ERR_INVALID_ARG;
    }
    if ((ib_count > 0u && !ibs) || (wait_count > 0u && !waits) || (signal_count > 0u && !signals)) {
        return M2A_ERR_INVALID_ARG;
    }
    if (ib_count > M2A_IOS_MAX_SUBMIT_ITEMS ||
        wait_count > M2A_IOS_MAX_SUBMIT_ITEMS ||
        signal_count > M2A_IOS_MAX_SUBMIT_ITEMS) {
        return M2A_ERR_OVERFLOW;
    }

    uint64_t ib_bytes = 0u;
    uint64_t wait_bytes = 0u;
    uint64_t sig_bytes = 0u;
    uint64_t total = sizeof(struct m2a_ios_abi_submit_hdr);

    if (!m2a_checked_mul_u64((uint64_t)ib_count, sizeof(struct m2a_ios_abi_ib_desc), &ib_bytes) ||
        !m2a_checked_mul_u64((uint64_t)wait_count, sizeof(struct m2a_ios_abi_sync_desc), &wait_bytes) ||
        !m2a_checked_mul_u64((uint64_t)signal_count, sizeof(struct m2a_ios_abi_sync_desc), &sig_bytes)) {
        return M2A_ERR_OVERFLOW;
    }
    if (!m2a_checked_add_u64(total, ib_bytes, &total) ||
        !m2a_checked_add_u64(total, wait_bytes, &total) ||
        !m2a_checked_add_u64(total, sig_bytes, &total)) {
        return M2A_ERR_OVERFLOW;
    }
    if (total > (uint64_t)SIZE_MAX) {
        return M2A_ERR_OVERFLOW;
    }

    *out_written = (size_t)total;
    if (!out_buf) {
        return M2A_OK;
    }
    if (out_cap < (size_t)total) {
        return M2A_ERR_BOUNDS;
    }

    uint8_t *dst = (uint8_t *)out_buf;
    struct m2a_ios_abi_submit_hdr hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.qid = qid;
    hdr.ib_count = ib_count;
    hdr.wait_count = wait_count;
    hdr.signal_count = signal_count;
    memcpy(dst, &hdr, sizeof(hdr));
    dst += sizeof(hdr);

    for (uint32_t i = 0u; i < ib_count; i++) {
        struct m2a_ios_abi_ib_desc d;
        memset(&d, 0, sizeof(d));
        d.iova = ibs[i].iova;
        d.dwords = ibs[i].dwords;
        d.flags = ibs[i].flags;
        memcpy(dst, &d, sizeof(d));
        dst += sizeof(d);
    }
    for (uint32_t i = 0u; i < wait_count; i++) {
        struct m2a_ios_abi_sync_desc s;
        memset(&s, 0, sizeof(s));
        s.sync_id = waits[i].sync_id;
        s.value = waits[i].value;
        memcpy(dst, &s, sizeof(s));
        dst += sizeof(s);
    }
    for (uint32_t i = 0u; i < signal_count; i++) {
        struct m2a_ios_abi_sync_desc s;
        memset(&s, 0, sizeof(s));
        s.sync_id = signals[i].sync_id;
        s.value = signals[i].value;
        memcpy(dst, &s, sizeof(s));
        dst += sizeof(s);
    }
    return M2A_OK;
}

/**
 * Pack a fixed-size ABI v2 submit request using resolved BO handles for each IB.
 */
m2a_status_t m2a_ios_v2_pack_submit(uint64_t qid,
                                      const struct m2a_ib *ibs, uint32_t ib_count,
                                      const uint64_t *ib_handles,
                                      const struct m2a_sync_point *waits, uint32_t wait_count,
                                      uint64_t wait_timeout_ns,
                                      struct m2a_ios_v2_abi_submit_in *out_req) {
    if (qid == 0u || !out_req) {
        return M2A_ERR_INVALID_ARG;
    }
    if (ib_count > M2A_IOS_V2_MAX_SUBMIT_BUFS) {
        return M2A_ERR_OVERFLOW;
    }
    if ((ib_count > 0u && (!ibs || !ib_handles)) || (wait_count > 0u && !waits)) {
        return M2A_ERR_INVALID_ARG;
    }

    memset(out_req, 0, sizeof(*out_req));
    out_req->buffer_count = ib_count;
    out_req->queue = qid;
    if (wait_count > 0u && waits[0].value > 0u) {
        out_req->wait_fence = waits[0].value;
        out_req->wait_timeout_ns = (wait_timeout_ns > 0u) ? wait_timeout_ns : IOS_V2_DEFAULT_WAIT_NS;
    }

    for (uint32_t i = 0u; i < ib_count; i++) {
        uint64_t bytes = (uint64_t)ibs[i].dwords * 4ULL;
        if (bytes == 0u || ib_handles[i] == 0u) {
            return M2A_ERR_BAD_HANDLE;
        }
        out_req->buffers[i].handle = ib_handles[i];
        out_req->buffers[i].iova = ibs[i].iova;
        out_req->buffers[i].bytes = bytes;
    }
    return M2A_OK;
}

/* --------------------------------------------------------------------------
 * Mock IOKit Vtable Implementation
 * -------------------------------------------------------------------------- */

static struct ios_mock_bo *mock_find_bo(struct ios_mock_state *st, uint64_t handle) {
    for (uint32_t i = 0u; i < IOS_MOCK_MAX_BOS; i++) {
        if (st->bos[i].in_use && st->bos[i].handle == handle) {
            return &st->bos[i];
        }
    }
    return NULL;
}

static bool mock_range_mapped(struct ios_mock_state *st, uint64_t iova, uint64_t bytes) {
    uint64_t end = 0u;
    if (!m2a_checked_add_u64(iova, bytes, &end)) {
        return false;
    }
    for (uint32_t i = 0u; i < IOS_MOCK_MAX_VMA_MAPS; i++) {
        struct ios_mock_vma_map *m = &st->maps[i];
        if (!m->in_use) {
            continue;
        }
        if (iova >= m->iova && end <= m->iova + m->map_bytes) {
            return true;
        }
    }
    return false;
}

static int32_t mock_service_matching_open(void *uctx, const char *service_name,
                                          uint32_t open_type, uint64_t *out_conn) {
    struct ios_mock_state *st = (struct ios_mock_state *)uctx;
    if (!st || !service_name || service_name[0] == '\0' || !out_conn) {
        return -1;
    }
    pthread_mutex_lock(&st->lock);
    snprintf(st->opened_service, sizeof(st->opened_service), "%s", service_name);
    st->opened_type = open_type;
    st->connected = true;
    st->conn_id = 0x1001ULL;
    *out_conn = st->conn_id;
    pthread_mutex_unlock(&st->lock);
    return 0;
}

static int32_t mock_service_close(void *uctx, uint64_t conn) {
    struct ios_mock_state *st = (struct ios_mock_state *)uctx;
    if (!st || conn == 0u) {
        return -1;
    }
    pthread_mutex_lock(&st->lock);
    for (uint32_t i = 0u; i < IOS_MOCK_MAX_BOS; i++) {
        if (st->bos[i].in_use && st->bos[i].owned_backing) {
            free(st->bos[i].owned_backing);
            st->bos[i].owned_backing = NULL;
        }
        st->bos[i].in_use = false;
    }
    st->connected = false;
    st->conn_id = 0u;
    pthread_mutex_unlock(&st->lock);
    return 0;
}

static struct ios_mock_bo *mock_alloc_bo_slot(struct ios_mock_state *st) {
    for (uint32_t i = 0u; i < IOS_MOCK_MAX_BOS; i++) {
        if (!st->bos[i].in_use) {
            return &st->bos[i];
        }
    }
    return NULL;
}

static struct ios_mock_queue *mock_find_queue(struct ios_mock_state *st, uint64_t qid) {
    for (uint32_t i = 0u; i < M2A_MAX_QUEUES; i++) {
        if (st->queues[i].in_use && st->queues[i].qid == qid) {
            return &st->queues[i];
        }
    }
    return NULL;
}

static struct ios_mock_queue *mock_alloc_queue_slot(struct ios_mock_state *st, uint32_t *out_qslot) {
    for (uint32_t i = 0u; i < M2A_MAX_QUEUES; i++) {
        if (!st->queues[i].in_use) {
            *out_qslot = i;
            return &st->queues[i];
        }
    }
    return NULL;
}

static bool mock_range_mapped_for_bo(struct ios_mock_state *st, uint64_t bo_handle,
                                     uint64_t iova, uint64_t bytes) {
    uint64_t end = 0u;
    if (!m2a_checked_add_u64(iova, bytes, &end)) {
        return false;
    }
    for (uint32_t i = 0u; i < IOS_MOCK_MAX_VMA_MAPS; i++) {
        struct ios_mock_vma_map *m = &st->maps[i];
        if (!m->in_use) {
            continue;
        }
        if (bo_handle != 0u && m->bo_handle != bo_handle) {
            continue;
        }
        if (iova >= m->iova && end <= m->iova + m->map_bytes) {
            return true;
        }
    }
    return false;
}

static int32_t mock_add_vma_map(struct ios_mock_state *st, uint64_t bo_handle,
                                uint64_t bo_offset, uint64_t iova,
                                uint64_t map_bytes, uint32_t prot_flags) {
    for (uint32_t i = 0u; i < IOS_MOCK_MAX_VMA_MAPS; i++) {
        if (!st->maps[i].in_use) {
            st->maps[i].in_use = true;
            st->maps[i].bo_handle = bo_handle;
            st->maps[i].bo_offset = bo_offset;
            st->maps[i].iova = iova;
            st->maps[i].map_bytes = map_bytes;
            st->maps[i].prot_flags = prot_flags;
            return 0;
        }
    }
    return -3;
}

static void mock_unmap_bo_vmas(struct ios_mock_state *st, uint64_t bo_handle) {
    for (uint32_t i = 0u; i < IOS_MOCK_MAX_VMA_MAPS; i++) {
        if (st->maps[i].in_use && st->maps[i].bo_handle == bo_handle) {
            memset(&st->maps[i], 0, sizeof(st->maps[i]));
        }
    }
}

static uint64_t mock_monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int32_t mock_handle_v1_method(struct ios_mock_state *st, uint32_t selector,
                                     const void *in_struct, size_t in_struct_sz,
                                     uint64_t *out_scalars, uint32_t *io_out_scalar_cnt,
                                     void *out_struct, size_t *io_out_struct_sz) {
    const struct m2a_ios_selector_table *sel = &st->selectors;

    if (selector == sel->query_caps) {
        if (!out_struct || !io_out_struct_sz || *io_out_struct_sz < sizeof(struct m2a_ios_abi_caps_out)) {
            return -2;
        }
        struct m2a_ios_abi_caps_out caps;
        memset(&caps, 0, sizeof(caps));
        caps.abi_version = M2A_IOS_ABI_VERSION;
        caps.chip_id = 0x43051401u;
        caps.gpu_id = 750u;
        caps.gmem_bytes = 3u * 1024u * 1024u;
        caps.gmem_base = 0x10000000ULL;
        caps.uche_trap_base = 0x0ffffff000ULL;
        caps.va_start = 0x11000000ULL;
        caps.va_size = (1ULL << 36) - 0x20000000ULL;
        caps.host_page_size = st->host_page_size;
        caps.highest_bank_bit = 16u;
        caps.ubwc_swizzle = 0x6u;
        caps.macrotile_mode = 1u;
        caps.ubwc_version = 4u;
        caps.cap_flags = M2A_CAP_CLIENT_IOVA | M2A_CAP_HOST_IMPORT |
                         M2A_CAP_POST_SUBMIT_NOTE | M2A_CAP_KERNEL_PROTECTED;
        memcpy(out_struct, &caps, sizeof(caps));
        *io_out_struct_sz = sizeof(caps);
        return 0;
    }

    if (selector == sel->bo_alloc) {
        if (!in_struct || in_struct_sz < sizeof(struct m2a_ios_abi_bo_alloc_in) ||
            !out_struct || !io_out_struct_sz || *io_out_struct_sz < sizeof(struct m2a_ios_abi_bo_alloc_out)) {
            return -2;
        }
        struct m2a_ios_abi_bo_alloc_in req;
        memcpy(&req, in_struct, sizeof(req));
        uint64_t aligned = 0u;
        if (req.bytes == 0u || !m2a_align_up_u64(req.bytes, st->host_page_size, &aligned)) {
            return -2;
        }
        struct ios_mock_bo *bo = mock_alloc_bo_slot(st);
        if (!bo) {
            return -3;
        }
        uint8_t *buf = (uint8_t *)calloc(1u, (size_t)aligned);
        if (!buf) {
            return -3;
        }
        bo->in_use = true;
        bo->handle = ++st->next_bo_handle;
        bo->alloc_size = aligned;
        bo->flags = req.flags;
        bo->cpu_token = ++st->next_cpu_token;
        bo->surface_id = 0u;
        bo->owned_backing = buf;
        bo->external_backing = NULL;
        bo->cpu_mapped = false;

        struct m2a_ios_abi_bo_alloc_out resp;
        memset(&resp, 0, sizeof(resp));
        resp.bo_handle = bo->handle;
        resp.alloc_size = aligned;
        resp.cpu_token = bo->cpu_token;
        memcpy(out_struct, &resp, sizeof(resp));
        *io_out_struct_sz = sizeof(resp);
        return 0;
    }

    if (selector == sel->bo_free) {
        if (!in_struct || in_struct_sz < sizeof(struct m2a_ios_abi_bo_free_in)) {
            return -2;
        }
        struct m2a_ios_abi_bo_free_in req;
        memcpy(&req, in_struct, sizeof(req));
        struct ios_mock_bo *bo = mock_find_bo(st, req.bo_handle);
        if (!bo) {
            return -2;
        }
        mock_unmap_bo_vmas(st, bo->handle);
        free(bo->owned_backing);
        memset(bo, 0, sizeof(*bo));
        return 0;
    }

    if (selector == sel->bo_vma_map) {
        if (!in_struct || in_struct_sz < sizeof(struct m2a_ios_abi_vma_map_in)) {
            return -2;
        }
        struct m2a_ios_abi_vma_map_in req;
        memcpy(&req, in_struct, sizeof(req));
        struct ios_mock_bo *bo = mock_find_bo(st, req.bo_handle);
        if (!bo || req.map_bytes == 0u ||
            !m2a_range_in_bounds(0u, bo->alloc_size, req.bo_offset, req.map_bytes)) {
            return -2;
        }
        return mock_add_vma_map(st, req.bo_handle, req.bo_offset, req.iova,
                                req.map_bytes, req.prot_flags);
    }

    if (selector == sel->bo_vma_unmap) {
        if (!in_struct || in_struct_sz < sizeof(struct m2a_ios_abi_vma_unmap_in)) {
            return -2;
        }
        struct m2a_ios_abi_vma_unmap_in req;
        memcpy(&req, in_struct, sizeof(req));
        for (uint32_t i = 0u; i < IOS_MOCK_MAX_VMA_MAPS; i++) {
            if (st->maps[i].in_use &&
                st->maps[i].bo_handle == req.bo_handle &&
                st->maps[i].iova == req.iova &&
                st->maps[i].map_bytes == req.map_bytes) {
                memset(&st->maps[i], 0, sizeof(st->maps[i]));
                return 0;
            }
        }
        return -2;
    }

    if (selector == sel->bo_import_iosurface) {
        if (!in_struct || in_struct_sz < sizeof(struct m2a_ios_abi_import_in) ||
            !out_struct || !io_out_struct_sz || *io_out_struct_sz < sizeof(struct m2a_ios_abi_import_out)) {
            return -2;
        }
        struct m2a_ios_abi_import_in req;
        memcpy(&req, in_struct, sizeof(req));
        uint64_t aligned = 0u;
        if (req.bytes == 0u || (req.surface_id == 0u && req.host_addr == 0u) ||
            !m2a_align_up_u64(req.bytes, st->host_page_size, &aligned)) {
            return -2;
        }
        struct ios_mock_bo *bo = mock_alloc_bo_slot(st);
        if (!bo) {
            return -3;
        }
        bo->in_use = true;
        bo->handle = ++st->next_bo_handle;
        bo->alloc_size = aligned;
        bo->flags = req.flags;
        bo->cpu_token = ++st->next_cpu_token;
        bo->surface_id = req.surface_id;
        bo->owned_backing = NULL;
        bo->external_backing = (void *)(uintptr_t)req.host_addr;
        bo->cpu_mapped = false;

        struct m2a_ios_abi_import_out resp;
        memset(&resp, 0, sizeof(resp));
        resp.bo_handle = bo->handle;
        resp.alloc_size = aligned;
        resp.cpu_token = bo->cpu_token;
        memcpy(out_struct, &resp, sizeof(resp));
        *io_out_struct_sz = sizeof(resp);
        return 0;
    }

    if (selector == sel->bo_sync_cache) {
        if (!in_struct || in_struct_sz < sizeof(struct m2a_ios_abi_cache_sync_in)) {
            return -2;
        }
        struct m2a_ios_abi_cache_sync_in req;
        memcpy(&req, in_struct, sizeof(req));
        struct ios_mock_bo *bo = mock_find_bo(st, req.bo_handle);
        if (!bo || !m2a_range_in_bounds(0u, bo->alloc_size, req.offset, req.bytes)) {
            return -2;
        }
        if (req.dir & M2A_CACHE_CLEAN) {
            st->clean_count++;
        }
        if (req.dir & M2A_CACHE_INVALIDATE) {
            st->inval_count++;
        }
        return 0;
    }

    if (selector == sel->queue_create) {
        if (!in_struct || in_struct_sz < sizeof(struct m2a_ios_abi_queue_create_in) ||
            !out_struct || !io_out_struct_sz || *io_out_struct_sz < sizeof(struct m2a_ios_abi_queue_create_out)) {
            return -2;
        }
        struct m2a_ios_abi_queue_create_in req;
        memcpy(&req, in_struct, sizeof(req));
        uint32_t qslot = M2A_MAX_QUEUES;
        struct ios_mock_queue *q = mock_alloc_queue_slot(st, &qslot);
        if (!q) {
            return -3;
        }
        q->in_use = true;
        q->qid = ++st->next_qid;
        q->qslot = qslot;
        q->priority = req.priority;
        q->next_fence = 0u;

        struct m2a_ios_abi_queue_create_out resp;
        memset(&resp, 0, sizeof(resp));
        resp.qid = q->qid;
        resp.qslot = qslot;
        memcpy(out_struct, &resp, sizeof(resp));
        *io_out_struct_sz = sizeof(resp);
        return 0;
    }

    if (selector == sel->queue_destroy) {
        if (!in_struct || in_struct_sz < sizeof(struct m2a_ios_abi_queue_destroy_in)) {
            return -2;
        }
        struct m2a_ios_abi_queue_destroy_in req;
        memcpy(&req, in_struct, sizeof(req));
        struct ios_mock_queue *q = mock_find_queue(st, req.qid);
        if (!q) {
            return -2;
        }
        memset(q, 0, sizeof(*q));
        return 0;
    }

    if (selector == sel->submit) {
        if (!in_struct || in_struct_sz < sizeof(struct m2a_ios_abi_submit_hdr) ||
            !out_struct || !io_out_struct_sz || *io_out_struct_sz < sizeof(struct m2a_ios_abi_submit_out)) {
            return -2;
        }
        struct m2a_ios_abi_submit_hdr hdr;
        memcpy(&hdr, in_struct, sizeof(hdr));
        struct ios_mock_queue *q = mock_find_queue(st, hdr.qid);
        if (!q) {
            return -2;
        }
        uint64_t expected_sz = sizeof(hdr);
        uint64_t ib_bytes = 0u;
        uint64_t wait_bytes = 0u;
        uint64_t sig_bytes = 0u;
        if (!m2a_checked_mul_u64((uint64_t)hdr.ib_count, sizeof(struct m2a_ios_abi_ib_desc), &ib_bytes) ||
            !m2a_checked_mul_u64((uint64_t)hdr.wait_count, sizeof(struct m2a_ios_abi_sync_desc), &wait_bytes) ||
            !m2a_checked_mul_u64((uint64_t)hdr.signal_count, sizeof(struct m2a_ios_abi_sync_desc), &sig_bytes) ||
            !m2a_checked_add_u64(expected_sz, ib_bytes, &expected_sz) ||
            !m2a_checked_add_u64(expected_sz, wait_bytes, &expected_sz) ||
            !m2a_checked_add_u64(expected_sz, sig_bytes, &expected_sz) ||
            in_struct_sz < (size_t)expected_sz) {
            return -2;
        }
        const uint8_t *ptr = (const uint8_t *)in_struct + sizeof(hdr);
        for (uint32_t i = 0u; i < hdr.ib_count; i++) {
            struct m2a_ios_abi_ib_desc d;
            memcpy(&d, ptr + (size_t)i * sizeof(d), sizeof(d));
            if (d.dwords == 0u || !mock_range_mapped(st, d.iova, (uint64_t)d.dwords * 4u)) {
                return -4;
            }
        }
        uint64_t fence = ++q->next_fence;
        if (fence > st->max_fence) {
            st->max_fence = fence;
        }
        st->submit_count++;

        struct m2a_ios_abi_submit_out resp;
        memset(&resp, 0, sizeof(resp));
        resp.fence = fence;
        resp.status = 0;
        memcpy(out_struct, &resp, sizeof(resp));
        *io_out_struct_sz = sizeof(resp);
        return 0;
    }

    if (selector == sel->wait_fence) {
        if (!in_struct || in_struct_sz < sizeof(struct m2a_ios_abi_wait_fence_in)) {
            return -2;
        }
        struct m2a_ios_abi_wait_fence_in req;
        memcpy(&req, in_struct, sizeof(req));
        struct ios_mock_queue *q = mock_find_queue(st, req.qid);
        if (!q || req.fence > q->next_fence) {
            return -2;
        }
        return 0;
    }

    if (selector == sel->read_timestamp) {
        if (!out_scalars || !io_out_scalar_cnt || *io_out_scalar_cnt < 1u) {
            return -2;
        }
        out_scalars[0] = mock_monotonic_ns();
        *io_out_scalar_cnt = 1u;
        return 0;
    }

    if (selector == sel->set_priority) {
        if (!in_struct || in_struct_sz < sizeof(struct m2a_ios_abi_priority_in)) {
            return -2;
        }
        struct m2a_ios_abi_priority_in req;
        memcpy(&req, in_struct, sizeof(req));
        st->fg_priority = req.fg;
        st->bg_priority = req.bg;
        return 0;
    }

    if (selector == sel->send_note) {
        if (!in_struct || in_struct_sz < sizeof(struct m2a_ios_abi_note_in)) {
            return -2;
        }
        st->note_count++;
        return 0;
    }

    return -2;
}

static int32_t mock_handle_v2_method(struct ios_mock_state *st, uint32_t selector,
                                     const void *in_struct, size_t in_struct_sz,
                                     void *out_struct, size_t *io_out_struct_sz) {
    if (selector == M2A_IOS_V2_SEL_QUERY) {
        if (!out_struct || !io_out_struct_sz || *io_out_struct_sz < sizeof(struct m2a_ios_v2_abi_params)) {
            return -2;
        }
        struct m2a_ios_v2_abi_params p;
        memset(&p, 0, sizeof(p));
        p.gpu_va_base = 0x11000000ULL;
        p.gpu_va_size = (1ULL << 36) - 0x20000000ULL;
        p.max_bo_bytes = 256ULL * 1024ULL * 1024ULL;
        memcpy(out_struct, &p, sizeof(p));
        *io_out_struct_sz = sizeof(p);
        return 0;
    }

    if (selector == M2A_IOS_V2_SEL_GET_DEV_INFO) {
        if (!out_struct || !io_out_struct_sz ||
            *io_out_struct_sz < sizeof(struct m2a_ios_v2_abi_device_info)) {
            return -2;
        }
        struct m2a_ios_v2_abi_device_info info;
        memset(&info, 0, sizeof(info));
        info.chip_id = 0x43051401u;
        info.gmem_bytes = 3u * 1024u * 1024u;
        info.gmem_base = 0x10000000ULL;
        info.uche_trap_base = 0x0ffffff000ULL;
        info.va_start = 0x11000000ULL;
        info.va_size = (1ULL << 36) - 0x20000000ULL;
        info.highest_bank_bit = 16u;
        info.ubwc_swizzle = 0x6u;
        info.macrotile_mode = 1u;
        info.ubwc_version = 4u;
        memcpy(out_struct, &info, sizeof(info));
        *io_out_struct_sz = sizeof(info);
        return 0;
    }

    if (selector == M2A_IOS_V2_SEL_BO_ALLOC) {
        if (!in_struct || in_struct_sz != sizeof(struct m2a_ios_v2_abi_bo_alloc_in) ||
            !out_struct || !io_out_struct_sz ||
            *io_out_struct_sz < sizeof(struct m2a_ios_v2_abi_bo_alloc_out)) {
            return -2;
        }
        struct m2a_ios_v2_abi_bo_alloc_in req;
        memcpy(&req, in_struct, sizeof(req));
        uint64_t aligned = 0u;
        if (req.bytes == 0u || !m2a_align_up_u64(req.bytes, st->host_page_size, &aligned)) {
            return -2;
        }
        struct ios_mock_bo *bo = mock_alloc_bo_slot(st);
        if (!bo) {
            return -3;
        }
        uint8_t *buf = (uint8_t *)calloc(1u, (size_t)aligned);
        if (!buf) {
            return -3;
        }
        bo->in_use = true;
        bo->handle = ++st->next_bo_handle;
        bo->alloc_size = aligned;
        bo->flags = 0u;
        bo->cpu_token = 0u;
        bo->surface_id = 0u;
        bo->owned_backing = buf;
        bo->external_backing = NULL;
        bo->cpu_mapped = false;

        struct m2a_ios_v2_abi_bo_alloc_out resp = { .handle = bo->handle };
        memcpy(out_struct, &resp, sizeof(resp));
        *io_out_struct_sz = sizeof(resp);
        return 0;
    }

    if (selector == M2A_IOS_V2_SEL_BO_IMPORT) {
        if (!in_struct || in_struct_sz != sizeof(struct m2a_ios_v2_abi_bo_import_in) ||
            !out_struct || !io_out_struct_sz ||
            *io_out_struct_sz < sizeof(struct m2a_ios_v2_abi_bo_alloc_out)) {
            return -2;
        }
        struct m2a_ios_v2_abi_bo_import_in req;
        memcpy(&req, in_struct, sizeof(req));
        uint64_t aligned = 0u;
        if (req.address == 0u || (req.address & (M2A_GPU_PAGE_SIZE - 1u)) != 0u ||
            req.bytes == 0u || !m2a_align_up_u64(req.bytes, st->host_page_size, &aligned)) {
            return -2;
        }
        struct ios_mock_bo *bo = mock_alloc_bo_slot(st);
        if (!bo) {
            return -3;
        }
        bo->in_use = true;
        bo->handle = ++st->next_bo_handle;
        bo->alloc_size = aligned;
        bo->flags = M2A_BO_HOST_IMPORTED;
        bo->cpu_token = 0u;
        bo->surface_id = 0u;
        bo->owned_backing = NULL;
        bo->external_backing = (void *)(uintptr_t)req.address;
        bo->cpu_mapped = false;

        struct m2a_ios_v2_abi_bo_alloc_out resp = { .handle = bo->handle };
        memcpy(out_struct, &resp, sizeof(resp));
        *io_out_struct_sz = sizeof(resp);
        return 0;
    }

    if (selector == M2A_IOS_V2_SEL_BO_MAP) {
        if (!in_struct || in_struct_sz != sizeof(struct m2a_ios_v2_abi_bo_map_in) ||
            !out_struct || !io_out_struct_sz ||
            *io_out_struct_sz < sizeof(struct m2a_ios_v2_abi_bo_map_out)) {
            return -2;
        }
        struct m2a_ios_v2_abi_bo_map_in req;
        memcpy(&req, in_struct, sizeof(req));
        struct ios_mock_bo *bo = mock_find_bo(st, req.handle);
        if (!bo || req.iova == 0u) {
            return -2;
        }
        int32_t rc = mock_add_vma_map(st, bo->handle, 0u, req.iova, bo->alloc_size, req.permissions);
        if (rc != 0) {
            return rc;
        }
        struct m2a_ios_v2_abi_bo_map_out resp = { .iova = req.iova };
        memcpy(out_struct, &resp, sizeof(resp));
        *io_out_struct_sz = sizeof(resp);
        return 0;
    }

    if (selector == M2A_IOS_V2_SEL_BO_FREE) {
        if (!in_struct || in_struct_sz != sizeof(struct m2a_ios_v2_abi_bo_free_in)) {
            return -2;
        }
        struct m2a_ios_v2_abi_bo_free_in req;
        memcpy(&req, in_struct, sizeof(req));
        struct ios_mock_bo *bo = mock_find_bo(st, req.handle);
        if (!bo) {
            return -2;
        }
        mock_unmap_bo_vmas(st, bo->handle);
        free(bo->owned_backing);
        memset(bo, 0, sizeof(*bo));
        return 0;
    }

    if (selector == M2A_IOS_V2_SEL_BO_CPU_MAP) {
        if (!in_struct || in_struct_sz != sizeof(struct m2a_ios_v2_abi_bo_cpu_map_in) ||
            !out_struct || !io_out_struct_sz ||
            *io_out_struct_sz < sizeof(struct m2a_ios_v2_abi_bo_cpu_map_out)) {
            return -2;
        }
        struct m2a_ios_v2_abi_bo_cpu_map_in req;
        memcpy(&req, in_struct, sizeof(req));
        struct ios_mock_bo *bo = mock_find_bo(st, req.handle);
        if (!bo) {
            return -2;
        }
        if (bo->cpu_token == 0u) {
            bo->cpu_token = ++st->next_cpu_token;
        }
        struct m2a_ios_v2_abi_bo_cpu_map_out resp;
        memset(&resp, 0, sizeof(resp));
        resp.token = bo->cpu_token;
        resp.bytes = bo->alloc_size;
        memcpy(out_struct, &resp, sizeof(resp));
        *io_out_struct_sz = sizeof(resp);
        return 0;
    }

    if (selector == M2A_IOS_V2_SEL_BO_CPU_UNMAP) {
        if (!in_struct || in_struct_sz != sizeof(struct m2a_ios_v2_abi_bo_cpu_unmap_in)) {
            return -2;
        }
        struct m2a_ios_v2_abi_bo_cpu_unmap_in req;
        memcpy(&req, in_struct, sizeof(req));
        struct ios_mock_bo *bo = mock_find_bo(st, req.handle);
        if (!bo || bo->cpu_token == 0u || bo->cpu_token != req.token) {
            return -2;
        }
        bo->cpu_mapped = false;
        bo->cpu_token = 0u;
        return 0;
    }

    if (selector == M2A_IOS_V2_SEL_CREATE_QUEUE) {
        if (!in_struct || in_struct_sz != sizeof(struct m2a_ios_v2_abi_queue_in) ||
            !out_struct || !io_out_struct_sz ||
            *io_out_struct_sz < sizeof(struct m2a_ios_v2_abi_queue_out)) {
            return -2;
        }
        uint32_t qslot = M2A_MAX_QUEUES;
        struct ios_mock_queue *q = mock_alloc_queue_slot(st, &qslot);
        if (!q) {
            return -3;
        }
        q->in_use = true;
        q->qid = ++st->next_qid;
        q->qslot = qslot;
        q->priority = 0u;
        q->next_fence = 0u;

        struct m2a_ios_v2_abi_queue_out resp = { .queue = q->qid };
        memcpy(out_struct, &resp, sizeof(resp));
        *io_out_struct_sz = sizeof(resp);
        return 0;
    }

    if (selector == M2A_IOS_V2_SEL_CLOSE_QUEUE) {
        if (!in_struct || in_struct_sz != sizeof(struct m2a_ios_v2_abi_queue_in)) {
            return -2;
        }
        struct m2a_ios_v2_abi_queue_in req;
        memcpy(&req, in_struct, sizeof(req));
        struct ios_mock_queue *q = mock_find_queue(st, req.queue);
        if (!q) {
            return -2;
        }
        memset(q, 0, sizeof(*q));
        return 0;
    }

    if (selector == M2A_IOS_V2_SEL_SUBMIT) {
        if (!in_struct || in_struct_sz != sizeof(struct m2a_ios_v2_abi_submit_in) ||
            !out_struct || !io_out_struct_sz ||
            *io_out_struct_sz < sizeof(struct m2a_ios_v2_abi_submit_out)) {
            return -2;
        }
        struct m2a_ios_v2_abi_submit_in *req = (struct m2a_ios_v2_abi_submit_in *)calloc(1u, sizeof(*req));
        if (!req) {
            return -3;
        }
        memcpy(req, in_struct, sizeof(*req));
        struct ios_mock_queue *q = mock_find_queue(st, req->queue);
        if (!q || req->buffer_count == 0u || req->buffer_count > M2A_IOS_V2_MAX_SUBMIT_BUFS) {
            free(req);
            return -2;
        }
        for (uint32_t i = 0u; i < req->buffer_count; i++) {
            const struct m2a_ios_v2_abi_submit_buffer *b = &req->buffers[i];
            if (b->handle == 0u || b->bytes == 0u ||
                !mock_find_bo(st, b->handle) ||
                !mock_range_mapped_for_bo(st, b->handle, b->iova, b->bytes)) {
                free(req);
                return -4;
            }
        }
        free(req);
        uint64_t fence = ++st->max_fence;
        q->next_fence = fence;
        st->submit_count++;

        struct m2a_ios_v2_abi_submit_out resp = { .fence = fence };
        memcpy(out_struct, &resp, sizeof(resp));
        *io_out_struct_sz = sizeof(resp);
        return 0;
    }

    if (selector == M2A_IOS_V2_SEL_WAIT_FENCE) {
        if (!in_struct || in_struct_sz != sizeof(struct m2a_ios_v2_abi_wait_fence_in)) {
            return -2;
        }
        struct m2a_ios_v2_abi_wait_fence_in req;
        memcpy(&req, in_struct, sizeof(req));
        if (req.fence == 0u || req.fence > st->max_fence) {
            return -2;
        }
        return 0;
    }

    if (selector == M2A_IOS_V2_SEL_GET_TIMESTAMP) {
        if (!out_struct || !io_out_struct_sz ||
            *io_out_struct_sz < sizeof(struct m2a_ios_v2_abi_timestamp_out)) {
            return -2;
        }
        struct m2a_ios_v2_abi_timestamp_out resp = { .ticks = mock_monotonic_ns() };
        memcpy(out_struct, &resp, sizeof(resp));
        *io_out_struct_sz = sizeof(resp);
        return 0;
    }

    if (selector == M2A_IOS_V2_SEL_SET_PRIORITY) {
        if (!in_struct || in_struct_sz != sizeof(struct m2a_ios_v2_abi_priority_in)) {
            return -2;
        }
        struct m2a_ios_v2_abi_priority_in req;
        memcpy(&req, in_struct, sizeof(req));
        st->fg_priority = req.foreground;
        st->bg_priority = req.background;
        return 0;
    }

    if (selector == M2A_IOS_V2_SEL_NOTE) {
        if (!in_struct || in_struct_sz != sizeof(struct m2a_ios_v2_abi_note_in)) {
            return -2;
        }
        st->note_count++;
        return 0;
    }

    return -2;
}

static int32_t mock_call_method(void *uctx, uint64_t conn, uint32_t selector,
                                const uint64_t *in_scalars, uint32_t in_scalar_cnt,
                                const void *in_struct, size_t in_struct_sz,
                                uint64_t *out_scalars, uint32_t *io_out_scalar_cnt,
                                void *out_struct, size_t *io_out_struct_sz) {
    struct ios_mock_state *st = (struct ios_mock_state *)uctx;
    (void)in_scalars;
    (void)in_scalar_cnt;
    if (!st || conn == 0u) {
        return -1;
    }

    pthread_mutex_lock(&st->lock);
    if (!st->connected || st->conn_id != conn) {
        pthread_mutex_unlock(&st->lock);
        return -1;
    }
    st->last_selector = selector;

    int32_t rc = -2;
    if (st->abi_v2) {
        if (st->tunnel_magic != 0u) {
            /* Simulate sandbox rejection for non-tunneled selectors or wrong carrier */
            if (selector != st->tunnel_carrier_sel || !in_struct ||
                in_struct_sz < sizeof(struct m2a_ios_v2_tunnel_hdr)) {
                pthread_mutex_unlock(&st->lock);
                return -EACCES;
            }
            struct m2a_ios_v2_tunnel_hdr hdr;
            memcpy(&hdr, in_struct, sizeof(hdr));
            if (hdr.magic != st->tunnel_magic) {
                pthread_mutex_unlock(&st->lock);
                return -EACCES;
            }
            const void *inner_in = (in_struct_sz > sizeof(hdr))
                                       ? (const void *)((const uint8_t *)in_struct + sizeof(hdr))
                                       : NULL;
            size_t inner_sz = in_struct_sz - sizeof(hdr);
            st->tunnel_call_count++;
            rc = mock_handle_v2_method(st, hdr.method, inner_in, inner_sz,
                                       out_struct, io_out_struct_sz);
        } else {
            rc = mock_handle_v2_method(st, selector, in_struct, in_struct_sz,
                                       out_struct, io_out_struct_sz);
        }
    } else {
        rc = mock_handle_v1_method(st, selector, in_struct, in_struct_sz,
                                   out_scalars, io_out_scalar_cnt,
                                   out_struct, io_out_struct_sz);
    }

    pthread_mutex_unlock(&st->lock);
    return rc;
}

static int32_t mock_map_memory64(void *uctx, uint64_t conn, uint32_t mem_type,
                                 uint64_t *io_addr, uint64_t *io_size, uint32_t options) {
    struct ios_mock_state *st = (struct ios_mock_state *)uctx;
    (void)options;
    if (!st || conn == 0u || !io_addr || !io_size) {
        return -1;
    }
    pthread_mutex_lock(&st->lock);
    for (uint32_t i = 0u; i < IOS_MOCK_MAX_BOS; i++) {
        if (st->bos[i].in_use && st->bos[i].cpu_token == mem_type) {
            void *ptr = st->bos[i].owned_backing ? (void *)st->bos[i].owned_backing
                                                 : st->bos[i].external_backing;
            if (!ptr) {
                pthread_mutex_unlock(&st->lock);
                return -2;
            }
            st->bos[i].cpu_mapped = true;
            *io_addr = (uint64_t)(uintptr_t)ptr;
            *io_size = st->bos[i].alloc_size;
            pthread_mutex_unlock(&st->lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&st->lock);
    return -2;
}

static int32_t mock_unmap_memory64(void *uctx, uint64_t conn, uint32_t mem_type, uint64_t addr) {
    struct ios_mock_state *st = (struct ios_mock_state *)uctx;
    (void)addr;
    if (!st || conn == 0u) {
        return -1;
    }
    pthread_mutex_lock(&st->lock);
    for (uint32_t i = 0u; i < IOS_MOCK_MAX_BOS; i++) {
        if (st->bos[i].in_use && st->bos[i].cpu_token == mem_type) {
            st->bos[i].cpu_mapped = false;
            pthread_mutex_unlock(&st->lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&st->lock);
    return 0;
}

static int32_t mock_iosurface_lookup(void *uctx, uint32_t surface_id, void *surface_ref,
                                     uint32_t plane, uint64_t *out_bytes,
                                     void **out_base_addr, uint32_t *out_surface_id,
                                     void **out_retained_ref) {
    struct ios_mock_state *st = (struct ios_mock_state *)uctx;
    (void)plane;
    if (!st || !out_bytes || !out_base_addr || !out_surface_id || !out_retained_ref) {
        return -1;
    }
    pthread_mutex_lock(&st->lock);
    for (uint32_t i = 0u; i < IOS_MAX_MOCK_SURF; i++) {
        struct ios_mock_surface *s = &st->surfaces[i];
        if (!s->in_use) {
            continue;
        }
        if ((surface_ref != NULL && (void *)s == surface_ref) ||
            (surface_id != 0u && s->surface_id == surface_id)) {
            s->refcnt++;
            *out_bytes = s->bytes;
            *out_base_addr = s->backing;
            *out_surface_id = s->surface_id;
            *out_retained_ref = (void *)s;
            pthread_mutex_unlock(&st->lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&st->lock);
    return -2;
}

static void mock_iosurface_release(void *uctx, void *retained_ref) {
    struct ios_mock_state *st = (struct ios_mock_state *)uctx;
    if (!st || !retained_ref) {
        return;
    }
    pthread_mutex_lock(&st->lock);
    struct ios_mock_surface *s = (struct ios_mock_surface *)retained_ref;
    if (s->in_use && s->refcnt > 0u) {
        s->refcnt--;
    }
    pthread_mutex_unlock(&st->lock);
}

static uint32_t mock_iosurface_get_seed(void *uctx, void *retained_ref) {
    struct ios_mock_state *st = (struct ios_mock_state *)uctx;
    if (!st || !retained_ref) {
        return 0u;
    }
    pthread_mutex_lock(&st->lock);
    struct ios_mock_surface *s = (struct ios_mock_surface *)retained_ref;
    uint32_t seed = s->in_use ? s->seed : 0u;
    pthread_mutex_unlock(&st->lock);
    return seed;
}

static uint32_t mock_host_range_vm_flags(void *uctx, const void *addr, uint64_t bytes) {
    (void)addr;
    (void)bytes;
    struct ios_mock_state *st = (struct ios_mock_state *)uctx;
    if (!st) {
        return 0u;
    }
    pthread_mutex_lock(&st->lock);
    uint32_t flags = st->host_vm_flags;
    pthread_mutex_unlock(&st->lock);
    return flags;
}

static const struct m2a_ios_iokit_vtable g_mock_iokit_vtable = {
    .service_matching_open = mock_service_matching_open,
    .service_close         = mock_service_close,
    .call_method           = mock_call_method,
    .map_memory64          = mock_map_memory64,
    .unmap_memory64        = mock_unmap_memory64,
    .iosurface_lookup      = mock_iosurface_lookup,
    .iosurface_release     = mock_iosurface_release,
    .iosurface_get_seed    = mock_iosurface_get_seed,
    .host_range_vm_flags   = mock_host_range_vm_flags,
};

/* --------------------------------------------------------------------------
 * Apple Darwin / iOS IOKit + IOSurface Backend
 * -------------------------------------------------------------------------- */

#ifdef __APPLE__
static int32_t apple_service_matching_open(void *uctx, const char *service_name,
                                           uint32_t open_type, uint64_t *out_conn) {
    (void)uctx;
    if (!service_name || !out_conn) {
        return -1;
    }
    CFMutableDictionaryRef matching = IOServiceMatching(service_name);
    if (!matching) {
        return -1;
    }
#ifdef kIOMainPortDefault
    mach_port_t main_port = kIOMainPortDefault;
#else
    mach_port_t main_port = MACH_PORT_NULL;
#endif
    io_service_t svc = IOServiceGetMatchingService(main_port, matching);
    if (svc == IO_OBJECT_NULL) {
        CFMutableDictionaryRef by_name = IOServiceNameMatching(service_name);
        if (by_name) {
            svc = IOServiceGetMatchingService(main_port, by_name);
        }
    }
    if (svc == IO_OBJECT_NULL) {
        return -2;
    }
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), open_type, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL) {
        return (int32_t)kr;
    }
    *out_conn = (uint64_t)conn;
    return 0;
}

static int32_t apple_service_close(void *uctx, uint64_t conn) {
    (void)uctx;
    if (conn == 0u) {
        return 0;
    }
    return (int32_t)IOServiceClose((io_connect_t)conn);
}

static int32_t apple_call_method(void *uctx, uint64_t conn, uint32_t selector,
                                 const uint64_t *in_scalars, uint32_t in_scalar_cnt,
                                 const void *in_struct, size_t in_struct_sz,
                                 uint64_t *out_scalars, uint32_t *io_out_scalar_cnt,
                                 void *out_struct, size_t *io_out_struct_sz) {
    (void)uctx;
    uint32_t out_sc = io_out_scalar_cnt ? *io_out_scalar_cnt : 0u;
    size_t out_st = io_out_struct_sz ? *io_out_struct_sz : 0u;
    kern_return_t kr = IOConnectCallMethod((io_connect_t)conn,
                                           selector,
                                           in_scalars, in_scalar_cnt,
                                           in_struct, in_struct_sz,
                                           out_scalars, io_out_scalar_cnt ? &out_sc : NULL,
                                           out_struct, io_out_struct_sz ? &out_st : NULL);
    if (io_out_scalar_cnt) {
        *io_out_scalar_cnt = out_sc;
    }
    if (io_out_struct_sz) {
        *io_out_struct_sz = out_st;
    }
    return (int32_t)kr;
}

static int32_t apple_map_memory64(void *uctx, uint64_t conn, uint32_t mem_type,
                                  uint64_t *io_addr, uint64_t *io_size, uint32_t options) {
    (void)uctx;
    if (!io_addr || !io_size) {
        return -1;
    }
    mach_vm_address_t addr = (mach_vm_address_t)(*io_addr);
    mach_vm_size_t sz = (mach_vm_size_t)(*io_size);
    kern_return_t kr = IOConnectMapMemory64((io_connect_t)conn, mem_type, mach_task_self(),
                                            &addr, &sz,
                                            (options != 0u) ? options : kIOMapAnywhere);
    if (kr == KERN_SUCCESS) {
        *io_addr = (uint64_t)addr;
        *io_size = (uint64_t)sz;
    }
    return (int32_t)kr;
}

static int32_t apple_unmap_memory64(void *uctx, uint64_t conn, uint32_t mem_type, uint64_t addr) {
    (void)uctx;
    return (int32_t)IOConnectUnmapMemory64((io_connect_t)conn, mem_type, mach_task_self(),
                                           (mach_vm_address_t)addr);
}

static int32_t apple_iosurface_lookup(void *uctx, uint32_t surface_id, void *surface_ref,
                                      uint32_t plane, uint64_t *out_bytes,
                                      void **out_base_addr, uint32_t *out_surface_id,
                                      void **out_retained_ref) {
    (void)uctx;
    if (!out_bytes || !out_base_addr || !out_surface_id || !out_retained_ref) {
        return -1;
    }
    IOSurfaceRef surf = (IOSurfaceRef)surface_ref;
    if (surf != NULL) {
        CFRetain(surf);
    } else if (surface_id != 0u) {
        surf = IOSurfaceLookup((IOSurfaceID)surface_id);
    }
    if (!surf) {
        return -2;
    }
    uint64_t alloc_sz = (uint64_t)IOSurfaceGetAllocSize(surf);
    void *base = (plane > 0u) ? IOSurfaceGetBaseAddressOfPlane(surf, (size_t)plane)
                              : IOSurfaceGetBaseAddress(surf);
    if (!base && plane > 0u) {
        base = IOSurfaceGetBaseAddress(surf);
    }
    if (!base) {
        (void)IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
        base = (plane > 0u) ? IOSurfaceGetBaseAddressOfPlane(surf, (size_t)plane)
                            : IOSurfaceGetBaseAddress(surf);
        if (!base && plane > 0u) {
            base = IOSurfaceGetBaseAddress(surf);
        }
        (void)IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
    }
    *out_bytes = alloc_sz;
    *out_base_addr = base;
    *out_surface_id = (uint32_t)IOSurfaceGetID(surf);
    *out_retained_ref = (void *)surf;
    return 0;
}

static void apple_iosurface_release(void *uctx, void *retained_ref) {
    (void)uctx;
    if (retained_ref) {
        CFRelease((CFTypeRef)retained_ref);
    }
}

static uint32_t apple_iosurface_get_seed(void *uctx, void *retained_ref) {
    (void)uctx;
    if (!retained_ref) {
        return 0u;
    }
    return (uint32_t)IOSurfaceGetSeed((IOSurfaceRef)retained_ref);
}

static uint32_t apple_host_range_vm_flags(void *uctx, const void *addr, uint64_t bytes) {
    (void)uctx;
    if (!addr || bytes == 0u) {
        return 0u;
    }
    uintptr_t start_u = (uintptr_t)addr;
    if (bytes > (uint64_t)(UINTPTR_MAX - start_u)) {
        return 0u;
    }
    vm_address_t cursor = (vm_address_t)start_u;
    vm_address_t end = (vm_address_t)(start_u + (uintptr_t)bytes);
    bool all_ro = true;
    bool all_max_ro = true;
    bool any_shared = false;

    while (cursor < end) {
        vm_address_t raddr = cursor;
        vm_size_t rsize = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj_name = MACH_PORT_NULL;
        kern_return_t kr = vm_region_64(mach_task_self(), &raddr, &rsize,
                                        VM_REGION_BASIC_INFO_64,
                                        (vm_region_info_t)&info, &cnt, &obj_name);
        if (obj_name != MACH_PORT_NULL) {
            (void)mach_port_deallocate(mach_task_self(), obj_name);
        }
        if (kr != KERN_SUCCESS || rsize == 0 || raddr > cursor) {
            return 0u;
        }
        if ((info.protection & VM_PROT_WRITE) != 0) {
            all_ro = false;
        }
        if ((info.max_protection & VM_PROT_WRITE) != 0) {
            all_max_ro = false;
        }
        if (info.shared) {
            any_shared = true;
        }
        if (rsize > (vm_size_t)(UINTPTR_MAX - (uintptr_t)raddr)) {
            break;
        }
        cursor = raddr + rsize;
    }

    bool all_file_backed = false;
    bool all_cow_or_priv = false;
    if (all_ro && any_shared) {
        all_file_backed = true;
        all_cow_or_priv = true;
        vm_address_t ecursor = (vm_address_t)start_u;
        while (ecursor < end) {
            vm_address_t eraddr = ecursor;
            vm_size_t ersize = 0;
            vm_region_extended_info_data_t ext;
            mach_msg_type_number_t ecnt = VM_REGION_EXTENDED_INFO_COUNT;
            mach_port_t eobj = MACH_PORT_NULL;
            kern_return_t ekr = vm_region_64(mach_task_self(), &eraddr, &ersize,
                                             VM_REGION_EXTENDED_INFO,
                                             (vm_region_info_t)&ext, &ecnt, &eobj);
            if (eobj != MACH_PORT_NULL) {
                (void)mach_port_deallocate(mach_task_self(), eobj);
            }
            if (ekr != KERN_SUCCESS || ersize == 0 || eraddr > ecursor) {
                all_file_backed = false;
                all_cow_or_priv = false;
                break;
            }
            if (ext.external_pager == 0) {
                all_file_backed = false;
            }
            if (ext.share_mode != SM_COW &&
                ext.share_mode != SM_PRIVATE &&
                ext.share_mode != SM_EMPTY) {
                all_cow_or_priv = false;
            }
            if (ersize > (vm_size_t)(UINTPTR_MAX - (uintptr_t)eraddr)) {
                break;
            }
            ecursor = eraddr + ersize;
        }
    }

    uint32_t flags = 0u;
    if (all_ro) {
        flags |= M2A_IOS_VM_FLAG_READONLY;
    }
    if (all_max_ro) {
        flags |= M2A_IOS_VM_FLAG_MAX_READONLY;
    }
    if (any_shared) {
        flags |= M2A_IOS_VM_FLAG_SHARED;
    }
    if (all_file_backed) {
        flags |= M2A_IOS_VM_FLAG_FILE_BACKED;
    }
    if (all_cow_or_priv) {
        flags |= M2A_IOS_VM_FLAG_COW_OR_PRIV;
    }
    return flags;
}

static const struct m2a_ios_iokit_vtable g_apple_iokit_vtable = {
    .service_matching_open = apple_service_matching_open,
    .service_close         = apple_service_close,
    .call_method           = apple_call_method,
    .map_memory64          = apple_map_memory64,
    .unmap_memory64        = apple_unmap_memory64,
    .iosurface_lookup      = apple_iosurface_lookup,
    .iosurface_release     = apple_iosurface_release,
    .iosurface_get_seed    = apple_iosurface_get_seed,
    .host_range_vm_flags   = apple_host_range_vm_flags,
};
#endif

/* --------------------------------------------------------------------------
 * Transport Implementation (Shared Across Apple IOKit & Host Mock ABI)
 * -------------------------------------------------------------------------- */

static int32_t ios_call(struct m2a_ios_ctx *ctx, uint32_t selector,
                        const uint64_t *in_scalars, uint32_t in_scalar_cnt,
                        const void *in_struct, size_t in_struct_sz,
                        uint64_t *out_scalars, uint32_t *io_out_scalar_cnt,
                        void *out_struct, size_t *io_out_struct_sz) {
    pthread_mutex_lock(&ctx->lock);
    ctx->stats.call_method_count++;
    ctx->stats.last_selector = selector;
    pthread_mutex_unlock(&ctx->lock);
    return ctx->vt->call_method(ctx->vt_ctx, ctx->conn, selector,
                                in_scalars, in_scalar_cnt,
                                in_struct, in_struct_sz,
                                out_scalars, io_out_scalar_cnt,
                                out_struct, io_out_struct_sz);
}

static int32_t v2_call_tunnel_magic(struct m2a_ios_ctx *ctx, uint32_t carrier_sel,
                                    uint32_t magic, uint32_t method,
                                    const void *in_buf, size_t in_sz,
                                    void *out_buf, size_t *io_out_sz) {
    uint8_t stack_buf[3200];
    uint8_t *heap_buf = NULL;
    size_t total_in = sizeof(struct m2a_ios_v2_tunnel_hdr) + in_sz;
    uint8_t *wire = stack_buf;
    if (total_in > sizeof(stack_buf)) {
        heap_buf = (uint8_t *)malloc(total_in);
        if (!heap_buf) {
            return -1;
        }
        wire = heap_buf;
    }
    struct m2a_ios_v2_tunnel_hdr hdr = {
        .magic = magic,
        .method = method,
    };
    memcpy(wire, &hdr, sizeof(hdr));
    if (in_sz > 0u && in_buf) {
        memcpy(wire + sizeof(hdr), in_buf, in_sz);
    }
    int32_t kr = ios_call(ctx, carrier_sel, NULL, 0u, wire, total_in,
                          NULL, NULL, out_buf, io_out_sz);
    free(heap_buf);
    return kr;
}

static int32_t v2_call_tunnel(struct m2a_ios_ctx *ctx, uint32_t carrier_sel,
                              uint32_t method, const void *in_buf, size_t in_sz,
                              void *out_buf, size_t *io_out_sz) {
    return v2_call_tunnel_magic(ctx, carrier_sel, ctx->tunnel_magic, method,
                                in_buf, in_sz, out_buf, io_out_sz);
}

static int32_t v2_call(struct m2a_ios_ctx *ctx, uint32_t method,
                       const void *in_buf, size_t in_sz,
                       void *out_buf, size_t expected_out_sz) {
    size_t out_sz = expected_out_sz;
    if (!ctx->use_tunnel) {
        int32_t kr = ios_call(ctx, method, NULL, 0u, in_buf, in_sz,
                              NULL, NULL, out_buf, expected_out_sz ? &out_sz : NULL);
        if (kr == 0 && (expected_out_sz == 0u || out_sz == expected_out_sz)) {
            return 0;
        }
        /* Engage tunnel fallback only when explicitly configured with non-zero magic */
        if (method == M2A_IOS_V2_SEL_QUERY && ctx->tunnel_magic != 0u) {
            uint32_t start_c = ctx->tunnel_carrier_fixed ? ctx->tunnel_carrier_sel : 0u;
            uint32_t end_c = ctx->tunnel_carrier_fixed ? ctx->tunnel_carrier_sel : M2A_IOS_V2_SEL_NOTE;
            for (uint32_t carrier = start_c; carrier <= end_c; carrier++) {
                out_sz = expected_out_sz;
                if (v2_call_tunnel(ctx, carrier, method, in_buf, in_sz,
                                   out_buf, expected_out_sz ? &out_sz : NULL) == 0 &&
                    (expected_out_sz == 0u || out_sz == expected_out_sz)) {
                    ctx->use_tunnel = true;
                    ctx->tunnel_carrier_sel = carrier;
                    return 0;
                }
            }
        }
        return (kr != 0) ? kr : -1;
    }

    out_sz = expected_out_sz;
    int32_t kr = v2_call_tunnel(ctx, ctx->tunnel_carrier_sel, method, in_buf, in_sz,
                                out_buf, expected_out_sz ? &out_sz : NULL);
    if (kr != 0 || (expected_out_sz != 0u && out_sz != expected_out_sz)) {
        return (kr != 0) ? kr : -1;
    }
    return 0;
}

static inline uint32_t ios_bo_hash_slot(uint64_t handle) {
    return (uint32_t)((handle * 11400714819323198485ULL) >> 50) & (IOS_BO_HASH_CAP - 1u);
}

static struct ios_tracked_bo *ios_hash_find_locked(struct m2a_ios_ctx *ctx, uint64_t handle) {
    if (handle == 0u) {
        return NULL;
    }
    uint32_t mask = IOS_BO_HASH_CAP - 1u;
    uint32_t idx = ios_bo_hash_slot(handle);
    for (uint32_t probe = 0u; probe < IOS_BO_HASH_CAP; probe++) {
        struct ios_tracked_bo *slot = &ctx->bos[(idx + probe) & mask];
        if (slot->slot_state == IOS_BO_SLOT_EMPTY) {
            return NULL;
        }
        if (slot->slot_state == IOS_BO_SLOT_USED && slot->handle == handle) {
            return slot;
        }
    }
    return NULL;
}

static inline uint32_t ios_vma_cache_slot(uint64_t iova) {
    return (uint32_t)((iova >> 12) & (IOS_VMA_CACHE_CAP - 1u));
}

static m2a_status_t ios_track_vma(struct m2a_ios_ctx *ctx, uint64_t bo_handle,
                                  uint64_t iova, uint64_t map_bytes) {
    pthread_mutex_lock(&ctx->lock);
    if (ctx->vma_count >= IOS_MAX_VMA_MAPS) {
        pthread_mutex_unlock(&ctx->lock);
        return M2A_ERR_NO_MEM;
    }
    struct ios_tracked_vma *v = &ctx->vma_maps[ctx->vma_count++];
    v->in_use = true;
    v->bo_handle = bo_handle;
    v->iova = iova;
    v->map_bytes = map_bytes;
    ctx->vma_cache[ios_vma_cache_slot(iova)] = *v;
    pthread_mutex_unlock(&ctx->lock);
    return M2A_OK;
}

static void ios_untrack_vma(struct m2a_ios_ctx *ctx, uint64_t bo_handle, uint64_t iova) {
    pthread_mutex_lock(&ctx->lock);
    for (uint32_t i = 0u; i < ctx->vma_count; i++) {
        if (ctx->vma_maps[i].in_use && ctx->vma_maps[i].bo_handle == bo_handle &&
            (iova == 0u || ctx->vma_maps[i].iova == iova)) {
            uint32_t last = ctx->vma_count - 1u;
            if (i != last) {
                ctx->vma_maps[i] = ctx->vma_maps[last];
            }
            memset(&ctx->vma_maps[last], 0, sizeof(ctx->vma_maps[last]));
            ctx->vma_count--;
            i--;
        }
    }
    for (uint32_t i = 0u; i < IOS_VMA_CACHE_CAP; i++) {
        if (ctx->vma_cache[i].in_use && ctx->vma_cache[i].bo_handle == bo_handle &&
            (iova == 0u || ctx->vma_cache[i].iova == iova)) {
            memset(&ctx->vma_cache[i], 0, sizeof(ctx->vma_cache[i]));
        }
    }
    pthread_mutex_unlock(&ctx->lock);
}

static bool ios_lookup_vma_handle(struct m2a_ios_ctx *ctx, uint64_t iova, uint64_t bytes,
                                  uint64_t *out_handle) {
    pthread_mutex_lock(&ctx->lock);
    uint32_t slot = ios_vma_cache_slot(iova);
    const struct ios_tracked_vma *c = &ctx->vma_cache[slot];
    if (c->in_use && m2a_addr_range_in_bounds(c->iova, c->map_bytes, iova, bytes)) {
        *out_handle = c->bo_handle;
        pthread_mutex_unlock(&ctx->lock);
        return true;
    }
    for (uint32_t i = 0u; i < ctx->vma_count; i++) {
        if (!ctx->vma_maps[i].in_use) {
            continue;
        }
        if (m2a_addr_range_in_bounds(ctx->vma_maps[i].iova, ctx->vma_maps[i].map_bytes,
                                     iova, bytes)) {
            *out_handle = ctx->vma_maps[i].bo_handle;
            ctx->vma_cache[slot] = ctx->vma_maps[i];
            pthread_mutex_unlock(&ctx->lock);
            return true;
        }
    }
    pthread_mutex_unlock(&ctx->lock);
    return false;
}

static bool ios_update_tracked_bo_cpu(struct m2a_ios_ctx *ctx, uint64_t handle,
                                      bool mapped, uint32_t token, uint64_t addr) {
    pthread_mutex_lock(&ctx->lock);
    struct ios_tracked_bo *slot = ios_hash_find_locked(ctx, handle);
    if (slot) {
        slot->cpu_mapped = mapped;
        slot->cpu_token = token;
        slot->cpu_map_addr = addr;
        pthread_mutex_unlock(&ctx->lock);
        return true;
    }
    pthread_mutex_unlock(&ctx->lock);
    return false;
}

static m2a_status_t ios_track_bo(struct m2a_ios_ctx *ctx, uint64_t handle, uint64_t alloc_size,
                                 uint32_t flags, uint32_t cpu_token, uint32_t surface_id,
                                 void *retained_surface, void *surface_cpu_addr,
                                 bool host_imported) {
    if (handle == 0u) {
        return M2A_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&ctx->lock);
    uint32_t mask = IOS_BO_HASH_CAP - 1u;
    uint32_t base = ios_bo_hash_slot(handle);
    int32_t first_tombstone = -1;
    int32_t target = -1;
    bool replacing = false;
    for (uint32_t probe = 0u; probe < IOS_BO_HASH_CAP; probe++) {
        uint32_t idx = (base + probe) & mask;
        struct ios_tracked_bo *slot = &ctx->bos[idx];
        if (slot->slot_state == IOS_BO_SLOT_EMPTY) {
            target = (first_tombstone >= 0) ? first_tombstone : (int32_t)idx;
            break;
        }
        if (slot->slot_state == IOS_BO_SLOT_TOMBSTONE) {
            if (first_tombstone < 0) {
                first_tombstone = (int32_t)idx;
            }
            continue;
        }
        if (slot->handle == handle) {
            target = (int32_t)idx;
            replacing = true;
            break;
        }
    }
    if (target < 0 && first_tombstone >= 0) {
        target = first_tombstone;
    }
    if (target < 0 || (!replacing && ctx->bo_count >= IOS_MAX_TRACKED_BOS)) {
        pthread_mutex_unlock(&ctx->lock);
        return M2A_ERR_NO_MEM;
    }

    struct ios_tracked_bo *dst = &ctx->bos[target];
    memset(dst, 0, sizeof(*dst));
    dst->slot_state = IOS_BO_SLOT_USED;
    dst->in_use = true;
    dst->handle = handle;
    dst->logical_size = alloc_size;
    dst->alloc_size = alloc_size;
    dst->flags = flags;
    dst->cpu_token = cpu_token;
    dst->surface_id = surface_id;
    dst->retained_surface = retained_surface;
    dst->surface_cpu_addr = surface_cpu_addr;
    dst->host_imported = host_imported;
    if (!replacing) {
        ctx->bo_count++;
    }
    pthread_mutex_unlock(&ctx->lock);
    return M2A_OK;
}

static void ios_set_tracked_bo_surface_state(struct m2a_ios_ctx *ctx, uint64_t handle,
                                             uint64_t logical_size, bool seed_valid,
                                             uint32_t seed) {
    pthread_mutex_lock(&ctx->lock);
    struct ios_tracked_bo *slot = ios_hash_find_locked(ctx, handle);
    if (slot) {
        slot->logical_size = logical_size;
        slot->seed_valid = seed_valid;
        slot->last_cleaned_seed = seed;
    }
    pthread_mutex_unlock(&ctx->lock);
}

static void ios_set_tracked_bo_nocopy_state(struct m2a_ios_ctx *ctx, uint64_t handle,
                                            uint64_t logical_size, uint32_t vm_flags) {
    pthread_mutex_lock(&ctx->lock);
    struct ios_tracked_bo *slot = ios_hash_find_locked(ctx, handle);
    if (slot) {
        slot->logical_size = logical_size;
        slot->nocopy_vm_flags = vm_flags;
    }
    pthread_mutex_unlock(&ctx->lock);
}

static bool ios_find_tracked_bo(struct m2a_ios_ctx *ctx, uint64_t handle,
                                struct ios_tracked_bo *out_copy) {
    pthread_mutex_lock(&ctx->lock);
    struct ios_tracked_bo *slot = ios_hash_find_locked(ctx, handle);
    if (slot) {
        *out_copy = *slot;
        pthread_mutex_unlock(&ctx->lock);
        return true;
    }
    pthread_mutex_unlock(&ctx->lock);
    return false;
}

static void ios_untrack_bo(struct m2a_ios_ctx *ctx, uint64_t handle,
                           struct ios_tracked_bo *out_removed) {
    memset(out_removed, 0, sizeof(*out_removed));
    pthread_mutex_lock(&ctx->lock);
    struct ios_tracked_bo *slot = ios_hash_find_locked(ctx, handle);
    if (slot) {
        *out_removed = *slot;
        memset(slot, 0, sizeof(*slot));
        slot->slot_state = IOS_BO_SLOT_TOMBSTONE;
        if (ctx->bo_count > 0u) {
            ctx->bo_count--;
        }
    }
    pthread_mutex_unlock(&ctx->lock);
}

static uint32_t ios_v2_derive_gpu_id(uint32_t chip_id) {
    if (chip_id == 0x43051401u || (chip_id >> 24u) == 0x43u) {
        return 750u;
    }
    if ((chip_id >> 16u) == 0x4405u) {
        return 840u;
    }
    if ((chip_id >> 24u) == 0x44u) {
        return 830u;
    }
    return 750u;
}

static m2a_status_t ios_probe_caps_v1(struct m2a_ios_ctx *ctx) {
    struct m2a_ios_abi_caps_out raw;
    memset(&raw, 0, sizeof(raw));
    size_t out_sz = sizeof(raw);

    if (ios_call(ctx, ctx->selectors.query_caps, NULL, 0u, NULL, 0u,
                 NULL, NULL, &raw, &out_sz) != 0 ||
        out_sz < sizeof(raw)) {
        return M2A_ERR_IO;
    }
    if (raw.abi_version != M2A_IOS_ABI_VERSION) {
        return M2A_ERR_UNSUPPORTED;
    }

    uint32_t hps = raw.host_page_size;
    if (hps < M2A_GPU_PAGE_SIZE || !m2a_is_pow2_u64(hps)) {
        hps = detect_host_page_size();
    }

    ctx->abi_v2 = false;
    memset(&ctx->caps, 0, sizeof(ctx->caps));
    ctx->caps.chip_id = raw.chip_id;
    ctx->caps.gpu_id = raw.gpu_id;
    ctx->caps.gmem_bytes = raw.gmem_bytes;
    ctx->caps.gmem_base = raw.gmem_base;
    ctx->caps.uche_trap_base = raw.uche_trap_base;
    ctx->caps.va_start = raw.va_start;
    ctx->caps.va_size = raw.va_size;
    ctx->caps.host_page_size = hps;
    ctx->caps.highest_bank_bit = raw.highest_bank_bit;
    ctx->caps.ubwc_swizzle = raw.ubwc_swizzle;
    ctx->caps.macrotile_mode = raw.macrotile_mode;
    ctx->caps.ubwc_version = raw.ubwc_version;
    ctx->caps.cap_flags = raw.cap_flags | M2A_CAP_CLIENT_IOVA;
    if (ctx->cfg.cap_flags_mask != 0u) {
        ctx->caps.cap_flags &= ctx->cfg.cap_flags_mask;
    }
    return M2A_OK;
}

static m2a_status_t ios_probe_caps_v2(struct m2a_ios_ctx *ctx) {
    struct m2a_ios_v2_abi_params params;
    memset(&params, 0, sizeof(params));
    if (v2_call(ctx, M2A_IOS_V2_SEL_QUERY, NULL, 0u, &params, sizeof(params)) != 0) {
        return M2A_ERR_IO;
    }
    struct m2a_ios_v2_abi_device_info devinfo;
    memset(&devinfo, 0, sizeof(devinfo));
    if (v2_call(ctx, M2A_IOS_V2_SEL_GET_DEV_INFO, NULL, 0u, &devinfo, sizeof(devinfo)) != 0) {
        return M2A_ERR_IO;
    }

    ctx->abi_v2 = true;
    ctx->max_bo_bytes = params.max_bo_bytes;

    memset(&ctx->caps, 0, sizeof(ctx->caps));
    ctx->caps.chip_id = devinfo.chip_id ? devinfo.chip_id : 0x43051401u;
    ctx->caps.gpu_id = ios_v2_derive_gpu_id(ctx->caps.chip_id);
    ctx->caps.gmem_bytes = devinfo.gmem_bytes;
    ctx->caps.gmem_base = devinfo.gmem_base;
    ctx->caps.uche_trap_base = devinfo.uche_trap_base;
    ctx->caps.va_start = devinfo.va_start ? devinfo.va_start : params.gpu_va_base;
    ctx->caps.va_size = devinfo.va_size ? devinfo.va_size : params.gpu_va_size;
    ctx->caps.host_page_size = detect_host_page_size();
    ctx->caps.highest_bank_bit = devinfo.highest_bank_bit;
    ctx->caps.ubwc_swizzle = devinfo.ubwc_swizzle;
    ctx->caps.macrotile_mode = devinfo.macrotile_mode;
    ctx->caps.ubwc_version = devinfo.ubwc_version;
    ctx->caps.cap_flags = M2A_CAP_CLIENT_IOVA | M2A_CAP_HOST_IMPORT |
                          M2A_CAP_POST_SUBMIT_NOTE | M2A_CAP_KERNEL_PROTECTED;
    if (ctx->cfg.cap_flags_mask != 0u) {
        ctx->caps.cap_flags &= ctx->cfg.cap_flags_mask;
    }
    return M2A_OK;
}

static m2a_status_t ios_probe_caps(struct m2a_ios_ctx *ctx) {
    if (ctx->abi_mode == M2A_IOS_ABI_V1) {
        return ios_probe_caps_v1(ctx);
    }
    if (ctx->abi_mode == M2A_IOS_ABI_V2) {
        return ios_probe_caps_v2(ctx);
    }

    /* Auto mode: prefer v2 first for real devices when tunnel magic or IOAcceleratorES is active */
    if (!ctx->owns_mock && !ctx->cfg.use_custom_selectors &&
        (ctx->tunnel_magic != 0u || strcmp(ctx->service_name, "IOAcceleratorES") == 0)) {
        if (ios_probe_caps_v2(ctx) == M2A_OK) {
            return M2A_OK;
        }
        return ios_probe_caps_v1(ctx);
    }

    m2a_status_t st = ios_probe_caps_v1(ctx);
    if (st == M2A_OK) {
        return M2A_OK;
    }
    if (!ctx->owns_mock && ios_probe_caps_v2(ctx) == M2A_OK) {
        return M2A_OK;
    }
    return st;
}

static m2a_status_t ios_query_caps(void *vctx, struct m2a_gpu_caps *out) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || !out) {
        return M2A_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&ctx->lock);
    *out = ctx->caps;
    pthread_mutex_unlock(&ctx->lock);
    return M2A_OK;
}

static int32_t ios_release_bo_handle(struct m2a_ios_ctx *ctx, uint64_t handle) {
    if (ctx->abi_v2) {
        struct m2a_ios_v2_abi_bo_free_in freq = { .handle = handle };
        return v2_call(ctx, M2A_IOS_V2_SEL_BO_FREE, &freq, sizeof(freq), NULL, 0u);
    } else {
        struct m2a_ios_abi_bo_free_in freq;
        memset(&freq, 0, sizeof(freq));
        freq.bo_handle = handle;
        return ios_call(ctx, ctx->selectors.bo_free, NULL, 0u, &freq, sizeof(freq),
                        NULL, NULL, NULL, NULL);
    }
}

static m2a_status_t ios_v2_bo_import_addr(struct m2a_ios_ctx *ctx, void *host_addr,
                                          uint64_t aligned, uint64_t *out_handle) {
    if (!host_addr || (((uintptr_t)host_addr) & (M2A_GPU_PAGE_SIZE - 1u)) != 0u ||
        (ctx->max_bo_bytes > 0u && aligned > ctx->max_bo_bytes)) {
        return M2A_ERR_INVALID_ARG;
    }
    struct m2a_ios_v2_abi_bo_import_in req = {
        .address = (uint64_t)(uintptr_t)host_addr,
        .bytes = aligned,
    };
    struct m2a_ios_v2_abi_bo_alloc_out resp = { .handle = 0u };
    int32_t kr = v2_call(ctx, M2A_IOS_V2_SEL_BO_IMPORT, &req, sizeof(req),
                         &resp, sizeof(resp));
    if (kr != 0) {
        uint32_t u = (uint32_t)kr;
        if (u == 0xe00002beu /* kIOReturnNoResources */ ||
            u == 0xe00002bdu /* kIOReturnNoMemory */) {
            return M2A_ERR_NO_MEM;
        }
        return M2A_ERR_IO;
    }
    if (resp.handle == 0u) {
        return M2A_ERR_IO;
    }
    *out_handle = resp.handle;
    return M2A_OK;
}

static m2a_status_t ios_bo_alloc(void *vctx, uint64_t bytes, uint32_t flags, struct m2a_bo *out) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || bytes == 0u || !out) {
        return M2A_ERR_INVALID_ARG;
    }

    uint64_t aligned = 0u;
    if (!m2a_align_up_u64(bytes, ctx->caps.host_page_size, &aligned)) {
        return M2A_ERR_OVERFLOW;
    }

    uint64_t handle = 0u;
    uint64_t actual_sz = aligned;
    uint32_t cpu_token = 0u;

    if (ctx->abi_v2) {
        if (ctx->max_bo_bytes > 0u && aligned > ctx->max_bo_bytes) {
            return M2A_ERR_NO_MEM;
        }
        struct m2a_ios_v2_abi_bo_alloc_in req;
        memset(&req, 0, sizeof(req));
        req.bytes = aligned;
        req.align_log2 = 12u;
        req.contiguous = 0u;
        struct m2a_ios_v2_abi_bo_alloc_out resp = { .handle = 0u };
        if (v2_call(ctx, M2A_IOS_V2_SEL_BO_ALLOC, &req, sizeof(req),
                    &resp, sizeof(resp)) != 0 ||
            resp.handle == 0u) {
            return M2A_ERR_NO_MEM;
        }
        handle = resp.handle;
    } else {
        struct m2a_ios_abi_bo_alloc_in req;
        memset(&req, 0, sizeof(req));
        req.bytes = aligned;
        req.flags = flags;

        struct m2a_ios_abi_bo_alloc_out resp;
        memset(&resp, 0, sizeof(resp));
        size_t resp_sz = sizeof(resp);

        if (ios_call(ctx, ctx->selectors.bo_alloc, NULL, 0u, &req, sizeof(req),
                     NULL, NULL, &resp, &resp_sz) != 0 ||
            resp_sz < sizeof(resp) || resp.bo_handle == 0u) {
            return M2A_ERR_NO_MEM;
        }
        handle = resp.bo_handle;
        actual_sz = (resp.alloc_size >= aligned) ? resp.alloc_size : aligned;
        cpu_token = resp.cpu_token;
    }

    if (ios_track_bo(ctx, handle, actual_sz, flags, cpu_token,
                     0u, NULL, NULL, false) != M2A_OK) {
        ios_release_bo_handle(ctx, handle);
        return M2A_ERR_NO_MEM;
    }

    pthread_mutex_lock(&ctx->lock);
    ctx->stats.bo_alloc_count++;
    pthread_mutex_unlock(&ctx->lock);

    memset(out, 0, sizeof(*out));
    out->handle = handle;
    out->logical_size = bytes;
    out->alloc_size = actual_sz;
    out->cpu_token = cpu_token;
    out->flags = flags;
    return M2A_OK;
}

static m2a_status_t ios_bo_vma_map(void *vctx, struct m2a_bo *bo, uint64_t bo_off,
                                   uint64_t iova, uint64_t map_bytes, uint32_t prot_flags) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || !bo || bo->handle == 0u || map_bytes == 0u) {
        return M2A_ERR_INVALID_ARG;
    }
    if (!m2a_range_in_bounds(0u, bo->alloc_size, bo_off, map_bytes)) {
        return M2A_ERR_BOUNDS;
    }

    if (ctx->abi_v2) {
        if (bo_off != 0u || map_bytes != bo->alloc_size) {
            return M2A_ERR_UNSUPPORTED;
        }
        struct m2a_ios_v2_abi_bo_map_in req;
        memset(&req, 0, sizeof(req));
        req.handle = bo->handle;
        req.iova = iova;
        bool map_ro = ((bo->flags & M2A_BO_IMMUTABLE_RO) != 0u);
        req.permissions = 1u | ((!map_ro && (prot_flags & M2A_PROT_WRITE)) ? 2u : 0u);
        req.writeback = 0u;
        req.shareability = 2u;
        struct m2a_ios_v2_abi_bo_map_out resp = { .iova = 0u };
        if (v2_call(ctx, M2A_IOS_V2_SEL_BO_MAP, &req, sizeof(req),
                    &resp, sizeof(resp)) != 0 ||
            resp.iova != iova) {
            return M2A_ERR_IO;
        }
        if (ios_track_vma(ctx, bo->handle, iova, map_bytes) != M2A_OK) {
            return M2A_ERR_NO_MEM;
        }
    } else {
        struct m2a_ios_abi_vma_map_in req;
        memset(&req, 0, sizeof(req));
        req.bo_handle = bo->handle;
        req.bo_offset = bo_off;
        req.iova = iova;
        req.map_bytes = map_bytes;
        req.prot_flags = prot_flags;

        if (ios_call(ctx, ctx->selectors.bo_vma_map, NULL, 0u, &req, sizeof(req),
                     NULL, NULL, NULL, NULL) != 0) {
            return M2A_ERR_IO;
        }
    }

    pthread_mutex_lock(&ctx->lock);
    ctx->stats.vma_map_count++;
    pthread_mutex_unlock(&ctx->lock);
    return M2A_OK;
}

static void ios_bo_vma_unmap(void *vctx, struct m2a_bo *bo, uint64_t iova, uint64_t map_bytes) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || !bo || bo->handle == 0u || map_bytes == 0u) {
        return;
    }
    if (ctx->abi_v2) {
        /* abi_v2 unmaps in kernel inside M2A_IOS_V2_SEL_BO_FREE (ios_bo_free).
         * Keep VMA tracked until BO_FREE succeeds so retries keep IOVA intact. */
        return;
    }
    struct m2a_ios_abi_vma_unmap_in req;
    memset(&req, 0, sizeof(req));
    req.bo_handle = bo->handle;
    req.iova = iova;
    req.map_bytes = map_bytes;
    (void)ios_call(ctx, ctx->selectors.bo_vma_unmap, NULL, 0u, &req, sizeof(req),
                   NULL, NULL, NULL, NULL);
}

m2a_status_t m2a_ios_bo_import_iosurface(void *vctx, uint32_t surface_id,
                                         void *iosurface_ref, uint32_t plane,
                                         uint64_t logical_bytes, uint32_t flags,
                                         struct m2a_bo *out) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || !out || (surface_id == 0u && iosurface_ref == NULL)) {
        return M2A_ERR_INVALID_ARG;
    }
    if (!ctx->vt->iosurface_lookup) {
        return M2A_ERR_UNSUPPORTED;
    }

    uint64_t surf_bytes = 0u;
    void *base_addr = NULL;
    uint32_t resolved_id = surface_id;
    void *retained = NULL;
    if (ctx->vt->iosurface_lookup(ctx->vt_ctx, surface_id, iosurface_ref, plane,
                                  &surf_bytes, &base_addr, &resolved_id, &retained) != 0) {
        return M2A_ERR_IO;
    }

    uint64_t req_bytes = (logical_bytes > 0u) ? logical_bytes : surf_bytes;
    if (req_bytes == 0u || (surf_bytes > 0u && req_bytes > surf_bytes)) {
        if (ctx->vt->iosurface_release && retained) {
            ctx->vt->iosurface_release(ctx->vt_ctx, retained);
        }
        return M2A_ERR_BOUNDS;
    }

    uint64_t aligned = 0u;
    if (!m2a_align_up_u64(req_bytes, ctx->caps.host_page_size, &aligned)) {
        if (ctx->vt->iosurface_release && retained) {
            ctx->vt->iosurface_release(ctx->vt_ctx, retained);
        }
        return M2A_ERR_OVERFLOW;
    }

    uint64_t handle = 0u;
    uint64_t actual_sz = aligned;
    uint32_t cpu_token = 0u;
    bool did_init_flush = false;

    if (ctx->abi_v2) {
        if ((flags & M2A_BO_GPU_READ_WRITE) != 0u && base_addr != NULL &&
            req_bytes <= (16ULL * 1024ULL * 1024ULL)) {
            /* abi_v2 maps this BO immediately via NativeAdrenoVm::map(), which calls
             * publishForDevice() (dc civac) for non-coherent mappings; avoid double flush. */
            did_init_flush = true;
        }
        m2a_status_t imp_st = ios_v2_bo_import_addr(ctx, base_addr, aligned, &handle);
        if (imp_st != M2A_OK) {
            if (ctx->vt->iosurface_release && retained) {
                ctx->vt->iosurface_release(ctx->vt_ctx, retained);
            }
            return imp_st;
        }
    } else {
        struct m2a_ios_abi_import_in req;
        memset(&req, 0, sizeof(req));
        req.host_addr = (uint64_t)(uintptr_t)base_addr;
        req.bytes = aligned;
        req.surface_id = resolved_id;
        req.plane = plane;
        req.flags = flags | M2A_BO_HOST_IMPORTED | M2A_BO_IOSURFACE;

        struct m2a_ios_abi_import_out resp;
        memset(&resp, 0, sizeof(resp));
        size_t resp_sz = sizeof(resp);

        if (ios_call(ctx, ctx->selectors.bo_import_iosurface, NULL, 0u, &req, sizeof(req),
                     NULL, NULL, &resp, &resp_sz) != 0 ||
            resp_sz < sizeof(resp) || resp.bo_handle == 0u) {
            if (ctx->vt->iosurface_release && retained) {
                ctx->vt->iosurface_release(ctx->vt_ctx, retained);
            }
            return M2A_ERR_IO;
        }
        handle = resp.bo_handle;
        actual_sz = (resp.alloc_size >= aligned) ? resp.alloc_size : aligned;
        cpu_token = resp.cpu_token;
    }

    uint32_t full_flags = flags | M2A_BO_HOST_IMPORTED | M2A_BO_IOSURFACE;
    if (ios_track_bo(ctx, handle, actual_sz, full_flags, cpu_token,
                     resolved_id, retained, base_addr, true) != M2A_OK) {
        ios_release_bo_handle(ctx, handle);
        if (ctx->vt->iosurface_release && retained) {
            ctx->vt->iosurface_release(ctx->vt_ctx, retained);
        }
        return M2A_ERR_NO_MEM;
    }
    uint32_t init_seed = 0u;
    bool init_seed_valid = false;
    if (did_init_flush && ctx->vt->iosurface_get_seed && retained) {
        init_seed = ctx->vt->iosurface_get_seed(ctx->vt_ctx, retained);
        init_seed_valid = true;
    }
    ios_set_tracked_bo_surface_state(ctx, handle, req_bytes, init_seed_valid, init_seed);

    pthread_mutex_lock(&ctx->lock);
    ctx->stats.iosurface_import_count++;
    pthread_mutex_unlock(&ctx->lock);

    memset(out, 0, sizeof(*out));
    out->handle = handle;
    out->logical_size = req_bytes;
    out->alloc_size = actual_sz;
    out->cpu_token = cpu_token;
    out->flags = full_flags;
    return M2A_OK;
}

static inline bool ios_vm_flags_are_immutable_ro(uint32_t vm_flags) {
    return ((vm_flags & M2A_IOS_VM_FLAG_READONLY) != 0u) &&
           (((vm_flags & M2A_IOS_VM_FLAG_SHARED) == 0u) ||
            ((vm_flags & (M2A_IOS_VM_FLAG_MAX_READONLY | M2A_IOS_VM_FLAG_FILE_BACKED |
                          M2A_IOS_VM_FLAG_COW_OR_PRIV)) != 0u));
}

static m2a_status_t ios_bo_import_host(void *vctx, void *host_addr, uint64_t bytes,
                                       uint32_t flags, struct m2a_bo *out) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || !host_addr || bytes == 0u || !out) {
        return M2A_ERR_INVALID_ARG;
    }

    if (flags & M2A_BO_IOSURFACE) {
        const struct m2a_ios_surface_import_desc *desc =
            (const struct m2a_ios_surface_import_desc *)host_addr;
        uint64_t span = (desc->bytes > 0u) ? desc->bytes : bytes;
        return m2a_ios_bo_import_iosurface(ctx, desc->surface_id, desc->iosurface_ref,
                                           desc->plane, span, flags, out);
    }

    uint64_t aligned = 0u;
    if (!m2a_align_up_u64(bytes, ctx->caps.host_page_size, &aligned)) {
        return M2A_ERR_OVERFLOW;
    }

    uint64_t handle = 0u;
    uint64_t actual_sz = aligned;
    uint32_t cpu_token = 0u;

    if (ctx->abi_v2) {
        ios_flush_cpu_dcache_range(host_addr, aligned, 0ULL, bytes, false);
        m2a_status_t imp_st = ios_v2_bo_import_addr(ctx, host_addr, aligned, &handle);
        if (imp_st != M2A_OK) {
            return imp_st;
        }
    } else {
        struct m2a_ios_abi_import_in req;
        memset(&req, 0, sizeof(req));
        req.host_addr = (uint64_t)(uintptr_t)host_addr;
        req.bytes = aligned;
        req.surface_id = 0u;
        req.plane = 0u;
        req.flags = flags | M2A_BO_HOST_IMPORTED;

        struct m2a_ios_abi_import_out resp;
        memset(&resp, 0, sizeof(resp));
        size_t resp_sz = sizeof(resp);

        if (ios_call(ctx, ctx->selectors.bo_import_iosurface, NULL, 0u, &req, sizeof(req),
                     NULL, NULL, &resp, &resp_sz) != 0 ||
            resp_sz < sizeof(resp) || resp.bo_handle == 0u) {
            return M2A_ERR_IO;
        }
        handle = resp.bo_handle;
        actual_sz = (resp.alloc_size >= aligned) ? resp.alloc_size : aligned;
        cpu_token = resp.cpu_token;
    }

    uint32_t full_flags = flags | M2A_BO_HOST_IMPORTED;
    if (ios_track_bo(ctx, handle, actual_sz, full_flags, cpu_token,
                     0u, NULL, host_addr, true) != M2A_OK) {
        ios_release_bo_handle(ctx, handle);
        return M2A_ERR_NO_MEM;
    }
    uint32_t vm_flags = (ctx->vt->host_range_vm_flags != NULL)
                            ? ctx->vt->host_range_vm_flags(ctx->vt_ctx, host_addr, bytes)
                            : 0u;
    ios_set_tracked_bo_nocopy_state(ctx, handle, bytes, vm_flags);
    if (ctx->abi_v2 && ios_vm_flags_are_immutable_ro(vm_flags)) {
        full_flags |= M2A_BO_IMMUTABLE_RO;
    }

    memset(out, 0, sizeof(*out));
    out->handle = handle;
    out->logical_size = bytes;
    out->alloc_size = actual_sz;
    out->cpu_token = cpu_token;
    out->flags = full_flags;
    return M2A_OK;
}

static void *ios_bo_cpu_map(void *vctx, struct m2a_bo *bo) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || !bo || bo->handle == 0u || bo->alloc_size == 0u) {
        return NULL;
    }

    struct ios_tracked_bo tracked;
    bool found = ios_find_tracked_bo(ctx, bo->handle, &tracked);
    if (found && tracked.host_imported && tracked.surface_cpu_addr) {
#ifdef __APPLE__
        if (tracked.retained_surface && !tracked.cpu_mapped) {
            (void)IOSurfaceLock((IOSurfaceRef)tracked.retained_surface, 0u, NULL);
        }
#endif
        (void)ios_update_tracked_bo_cpu(ctx, bo->handle, true, 0u,
                                        (uint64_t)(uintptr_t)tracked.surface_cpu_addr);
        return tracked.surface_cpu_addr;
    }

    if (!ctx->vt->map_memory64) {
        return NULL;
    }

    uint32_t token = bo->cpu_token;
    bool leased = false;
    if (ctx->abi_v2) {
        if (found && tracked.cpu_mapped && tracked.cpu_map_addr != 0u) {
            return (void *)(uintptr_t)tracked.cpu_map_addr;
        }
        struct m2a_ios_v2_abi_bo_cpu_map_in req = { .handle = bo->handle };
        struct m2a_ios_v2_abi_bo_cpu_map_out resp;
        memset(&resp, 0, sizeof(resp));
        if (v2_call(ctx, M2A_IOS_V2_SEL_BO_CPU_MAP, &req, sizeof(req),
                    &resp, sizeof(resp)) != 0 ||
            resp.token == 0u) {
            return NULL;
        }
        token = resp.token;
        leased = true;
    }

    uint64_t addr = 0u;
    uint64_t sz = bo->alloc_size;
    if (ctx->vt->map_memory64(ctx->vt_ctx, ctx->conn, token, &addr, &sz, 0u) != 0 ||
        addr == 0u) {
        if (leased) {
            struct m2a_ios_v2_abi_bo_cpu_unmap_in ureq = {
                .handle = bo->handle,
                .token = token,
                .reserved = 0u,
            };
            (void)v2_call(ctx, M2A_IOS_V2_SEL_BO_CPU_UNMAP, &ureq, sizeof(ureq), NULL, 0u);
        }
        return NULL;
    }

    if (ctx->abi_v2) {
        bo->cpu_token = token;
        (void)ios_update_tracked_bo_cpu(ctx, bo->handle, true, token, addr);
    }
    return (void *)(uintptr_t)addr;
}

static void ios_bo_cpu_unmap(void *vctx, struct m2a_bo *bo) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || !bo || !bo->cpu_ptr || bo->handle == 0u) {
        return;
    }

    struct ios_tracked_bo tracked;
    bool found = ios_find_tracked_bo(ctx, bo->handle, &tracked);
    if (found && tracked.host_imported && tracked.surface_cpu_addr) {
#ifdef __APPLE__
        if (tracked.retained_surface && tracked.cpu_mapped) {
            (void)IOSurfaceUnlock((IOSurfaceRef)tracked.retained_surface, 0u, NULL);
        }
#endif
        (void)ios_update_tracked_bo_cpu(ctx, bo->handle, false, 0u, 0u);
        return;
    }

    uint32_t token = (found && tracked.cpu_token != 0u) ? tracked.cpu_token : bo->cpu_token;
    if (ctx->vt->unmap_memory64) {
        (void)ctx->vt->unmap_memory64(ctx->vt_ctx, ctx->conn, token,
                                      (uint64_t)(uintptr_t)bo->cpu_ptr);
    }
    if (ctx->abi_v2 && found && tracked.cpu_mapped) {
        struct m2a_ios_v2_abi_bo_cpu_unmap_in ureq = {
            .handle = bo->handle,
            .token = token,
            .reserved = 0u,
        };
        (void)v2_call(ctx, M2A_IOS_V2_SEL_BO_CPU_UNMAP, &ureq, sizeof(ureq), NULL, 0u);
        (void)ios_update_tracked_bo_cpu(ctx, bo->handle, false, 0u, 0u);
    }
}

static void ios_bo_sync_cache(void *vctx, struct m2a_bo *bo,
                              uint64_t offset, uint64_t bytes, uint32_t dir) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || !bo || bo->handle == 0u || bytes == 0u) {
        return;
    }

    if (ctx->abi_v2) {
        bool did_clean = false;
        bool did_inval_stat = false;
        if ((bo->flags & M2A_BO_HOST_IMPORTED) != 0u) {
            struct ios_tracked_bo tracked;
            if (ios_find_tracked_bo(ctx, bo->handle, &tracked) &&
                tracked.host_imported && tracked.surface_cpu_addr != NULL) {
                uint64_t kib = (bytes + 1023ULL) >> 10;
                if ((bo->flags & M2A_BO_IOSURFACE) != 0u) {
                    uint64_t clean_threshold =
                        (tracked.logical_size > 0ULL && tracked.logical_size <= tracked.alloc_size)
                            ? tracked.logical_size
                            : tracked.alloc_size;
                    bool whole_pre_clean = ((dir & M2A_CACHE_CLEAN) != 0u) &&
                                           ((dir & M2A_CACHE_INVALIDATE) == 0u) &&
                                           offset == 0ULL && bytes >= clean_threshold;
                    if (whole_pre_clean) {
                        if (tracked.alloc_size > (16ULL * 1024ULL * 1024ULL)) {
                            atomic_fetch_add_explicit(&ctx->atomic_iosurf_clean_skip_count, 1u,
                                                      memory_order_relaxed);
                        } else if (ctx->vt->iosurface_get_seed && tracked.retained_surface) {
                            uint32_t cur_seed =
                                ctx->vt->iosurface_get_seed(ctx->vt_ctx, tracked.retained_surface);
                            if (tracked.seed_valid && cur_seed == tracked.last_cleaned_seed) {
                                atomic_fetch_add_explicit(&ctx->atomic_iosurf_clean_skip_count, 1u,
                                                          memory_order_relaxed);
                            } else {
                                ios_flush_cpu_dcache_range(tracked.surface_cpu_addr, tracked.alloc_size,
                                                           offset, bytes, true);
                                ios_set_tracked_bo_surface_state(ctx, bo->handle, tracked.logical_size,
                                                                 true, cur_seed);
                                atomic_fetch_add_explicit(&ctx->atomic_iosurf_clean_run_count, 1u,
                                                          memory_order_relaxed);
                                atomic_fetch_add_explicit(&ctx->atomic_iosurf_clean_kib, kib,
                                                          memory_order_relaxed);
                                did_clean = true;
                            }
                        } else {
                            ios_flush_cpu_dcache_range(tracked.surface_cpu_addr, tracked.alloc_size,
                                                       offset, bytes, true);
                            atomic_fetch_add_explicit(&ctx->atomic_iosurf_clean_run_count, 1u,
                                                      memory_order_relaxed);
                            atomic_fetch_add_explicit(&ctx->atomic_iosurf_clean_kib, kib,
                                                      memory_order_relaxed);
                            did_clean = true;
                        }
                    } else {
                        ios_flush_cpu_dcache_range(tracked.surface_cpu_addr, tracked.alloc_size,
                                                   offset, bytes, true);
                        if (dir & M2A_CACHE_CLEAN) {
                            atomic_fetch_add_explicit(&ctx->atomic_iosurf_clean_run_count, 1u,
                                                      memory_order_relaxed);
                            atomic_fetch_add_explicit(&ctx->atomic_iosurf_clean_kib, kib,
                                                      memory_order_relaxed);
                            did_clean = true;
                        }
                        if (dir & M2A_CACHE_INVALIDATE) {
                            did_inval_stat = true;
                        }
                    }
                } else {
                    uint64_t clean_threshold =
                        (tracked.logical_size > 0ULL && tracked.logical_size <= tracked.alloc_size)
                            ? tracked.logical_size
                            : tracked.alloc_size;
                    bool whole_pre_clean = ((dir & M2A_CACHE_CLEAN) != 0u) &&
                                           ((dir & M2A_CACHE_INVALIDATE) == 0u) &&
                                           offset == 0ULL && bytes >= clean_threshold;
                    bool immutable_ro = ios_vm_flags_are_immutable_ro(tracked.nocopy_vm_flags);
                    if (whole_pre_clean && immutable_ro) {
                        atomic_fetch_add_explicit(&ctx->atomic_nocopy_ro_skip_count, 1u,
                                                  memory_order_relaxed);
                        atomic_fetch_add_explicit(&ctx->atomic_nocopy_ro_skip_kib, kib,
                                                  memory_order_relaxed);
                    } else {
                        bool do_inval = ((dir & M2A_CACHE_INVALIDATE) != 0u);
                        ios_flush_cpu_dcache_range(tracked.surface_cpu_addr, tracked.alloc_size,
                                                   offset, bytes, do_inval);
                        if (dir & M2A_CACHE_CLEAN) {
                            atomic_fetch_add_explicit(&ctx->atomic_nocopy_clean_run_count, 1u,
                                                      memory_order_relaxed);
                            atomic_fetch_add_explicit(&ctx->atomic_nocopy_clean_kib, kib,
                                                      memory_order_relaxed);
                            if ((tracked.nocopy_vm_flags &
                                 (M2A_IOS_VM_FLAG_READONLY | M2A_IOS_VM_FLAG_SHARED)) ==
                                (M2A_IOS_VM_FLAG_READONLY | M2A_IOS_VM_FLAG_SHARED)) {
                                atomic_fetch_add_explicit(&ctx->atomic_nocopy_sro_clean_count, 1u,
                                                          memory_order_relaxed);
                                atomic_fetch_add_explicit(&ctx->atomic_nocopy_sro_clean_kib, kib,
                                                          memory_order_relaxed);
                            }
                            did_clean = true;
                        }
                        if (dir & M2A_CACHE_INVALIDATE) {
                            did_inval_stat = true;
                        }
                    }
                }
            }
        } else {
            if (dir & M2A_CACHE_CLEAN) {
                did_clean = true;
            }
            if (dir & M2A_CACHE_INVALIDATE) {
                did_inval_stat = true;
            }
        }
        atomic_thread_fence(memory_order_acq_rel);
        if (did_clean) {
            atomic_fetch_add_explicit(&ctx->atomic_cache_clean_count, 1u, memory_order_relaxed);
        }
        if (did_inval_stat) {
            atomic_fetch_add_explicit(&ctx->atomic_cache_inval_count, 1u, memory_order_relaxed);
        }
        return;
    }

    struct m2a_ios_abi_cache_sync_in req;
    memset(&req, 0, sizeof(req));
    req.bo_handle = bo->handle;
    req.offset = offset;
    req.bytes = bytes;
    req.dir = dir;

    if (ios_call(ctx, ctx->selectors.bo_sync_cache, NULL, 0u, &req, sizeof(req),
                 NULL, NULL, NULL, NULL) == 0) {
        pthread_mutex_lock(&ctx->lock);
        if (dir & M2A_CACHE_CLEAN) {
            ctx->stats.cache_clean_count++;
        }
        if (dir & M2A_CACHE_INVALIDATE) {
            ctx->stats.cache_inval_count++;
        }
        pthread_mutex_unlock(&ctx->lock);
    }
}

static void ios_bo_free(void *vctx, struct m2a_bo *bo) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || !bo || bo->handle == 0u) {
        return;
    }

    if (ctx->abi_v2) {
        struct ios_tracked_bo tracked;
        bool found = ios_find_tracked_bo(ctx, bo->handle, &tracked);
        if (found && !tracked.host_imported && tracked.cpu_mapped && tracked.cpu_token != 0u) {
            if (ctx->vt->unmap_memory64 && tracked.cpu_map_addr != 0u) {
                (void)ctx->vt->unmap_memory64(ctx->vt_ctx, ctx->conn, tracked.cpu_token,
                                              tracked.cpu_map_addr);
            }
            struct m2a_ios_v2_abi_bo_cpu_unmap_in ureq = {
                .handle = bo->handle,
                .token = tracked.cpu_token,
                .reserved = 0u,
            };
            (void)v2_call(ctx, M2A_IOS_V2_SEL_BO_CPU_UNMAP, &ureq, sizeof(ureq), NULL, 0u);
            (void)ios_update_tracked_bo_cpu(ctx, bo->handle, false, 0u, 0u);
        }

        int32_t frc = ios_release_bo_handle(ctx, bo->handle);
        if (frc != 0) {
            bo->free_busy = true;
            return;
        }
        bo->free_busy = false;
        struct ios_tracked_bo removed;
        ios_untrack_bo(ctx, bo->handle, &removed);
        ios_untrack_vma(ctx, bo->handle, 0u);
        if (removed.retained_surface && ctx->vt->iosurface_release) {
            ctx->vt->iosurface_release(ctx->vt_ctx, removed.retained_surface);
        }
        return;
    }

    struct ios_tracked_bo removed;
    ios_untrack_bo(ctx, bo->handle, &removed);
    (void)ios_release_bo_handle(ctx, bo->handle);

    if (removed.retained_surface && ctx->vt->iosurface_release) {
        ctx->vt->iosurface_release(ctx->vt_ctx, removed.retained_surface);
    }
}

static m2a_status_t ios_queue_create(void *vctx, uint32_t priority,
                                     uint32_t *out_qslot, uint64_t *out_qid) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || !out_qslot || !out_qid) {
        return M2A_ERR_INVALID_ARG;
    }

    if (ctx->abi_v2) {
        struct m2a_ios_v2_abi_queue_in req = { .queue = 0u };
        struct m2a_ios_v2_abi_queue_out resp = { .queue = 0u };
        if (v2_call(ctx, M2A_IOS_V2_SEL_CREATE_QUEUE, &req, sizeof(req),
                    &resp, sizeof(resp)) != 0 ||
            resp.queue == 0u) {
            return M2A_ERR_IO;
        }
        *out_qslot = (uint32_t)(resp.queue % M2A_MAX_QUEUES);
        *out_qid = resp.queue;
        return M2A_OK;
    }

    struct m2a_ios_abi_queue_create_in req;
    memset(&req, 0, sizeof(req));
    req.priority = priority;

    struct m2a_ios_abi_queue_create_out resp;
    memset(&resp, 0, sizeof(resp));
    size_t resp_sz = sizeof(resp);

    if (ios_call(ctx, ctx->selectors.queue_create, NULL, 0u, &req, sizeof(req),
                 NULL, NULL, &resp, &resp_sz) != 0 ||
        resp_sz < sizeof(resp) || resp.qid == 0u) {
        return M2A_ERR_IO;
    }

    *out_qslot = resp.qslot;
    *out_qid = resp.qid;
    return M2A_OK;
}

static void ios_queue_destroy(void *vctx, uint32_t qslot, uint64_t qid) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || qid == 0u) {
        return;
    }
    if (ctx->abi_v2) {
        struct m2a_ios_v2_abi_queue_in req = { .queue = qid };
        (void)v2_call(ctx, M2A_IOS_V2_SEL_CLOSE_QUEUE, &req, sizeof(req), NULL, 0u);
        return;
    }
    struct m2a_ios_abi_queue_destroy_in req;
    memset(&req, 0, sizeof(req));
    req.qid = qid;
    req.qslot = qslot;
    (void)ios_call(ctx, ctx->selectors.queue_destroy, NULL, 0u, &req, sizeof(req),
                   NULL, NULL, NULL, NULL);
}

static m2a_status_t ios_submit_v2(struct m2a_ios_ctx *ctx, uint64_t qid,
                                  const struct m2a_ib *ibs, uint32_t ib_count,
                                  const struct m2a_sync_point *waits, uint32_t wait_count,
                                  uint64_t *out_fence) {
    if (ib_count > M2A_IOS_V2_MAX_SUBMIT_BUFS) {
        return M2A_ERR_OVERFLOW;
    }
    uint64_t handles[M2A_IOS_V2_MAX_SUBMIT_BUFS];
    for (uint32_t i = 0u; i < ib_count; i++) {
        uint64_t bytes = (uint64_t)ibs[i].dwords * 4ULL;
        handles[i] = 0u;
        if (bytes == 0u || !ios_lookup_vma_handle(ctx, ibs[i].iova, bytes, &handles[i])) {
            return M2A_ERR_BAD_HANDLE;
        }
    }

    struct m2a_ios_v2_abi_submit_in req;
    m2a_status_t st = m2a_ios_v2_pack_submit(qid, ibs, ib_count, handles,
                                             waits, wait_count, IOS_V2_DEFAULT_WAIT_NS, &req);
    if (st != M2A_OK) {
        return st;
    }

    struct m2a_ios_v2_abi_submit_out resp = { .fence = 0u };
#if defined(__aarch64__)
    /* Publish WC IBs and descriptors once per submission, including inline commits. */
    if (ctx->caps.gpu_id >= 800u)
        __asm__ volatile("dsb sy" ::: "memory");
#endif
    int32_t kr = v2_call(ctx, M2A_IOS_V2_SEL_SUBMIT, &req, sizeof(req), &resp, sizeof(resp));
    if (kr != 0 || resp.fence == 0u) {
        return M2A_ERR_GPU_FAULT;
    }

    pthread_mutex_lock(&ctx->lock);
    ctx->stats.submit_count++;
    pthread_mutex_unlock(&ctx->lock);
    *out_fence = resp.fence;
    return M2A_OK;
}

static m2a_status_t ios_submit(void *vctx, uint64_t qid,
                               const struct m2a_ib *ibs, uint32_t ib_count,
                               const struct m2a_sync_point *waits, uint32_t wait_count,
                               const struct m2a_sync_point *signals, uint32_t signal_count,
                               uint64_t *out_fence) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || qid == 0u || !out_fence) {
        return M2A_ERR_INVALID_ARG;
    }
    if (ib_count == 0u || !ibs) {
        *out_fence = 0u;
        return M2A_OK;
    }

    if (ctx->abi_v2) {
        return ios_submit_v2(ctx, qid, ibs, ib_count, waits, wait_count, out_fence);
    }

    size_t need = 0u;
    m2a_status_t st = m2a_ios_pack_submit_payload(qid, ibs, ib_count, waits, wait_count,
                                                  signals, signal_count, NULL, 0u, &need);
    if (st != M2A_OK) {
        return st;
    }

    uint8_t stack_buf[IOS_MAX_INLINE_BYTES];
    uint8_t *heap_buf = NULL;
    uint8_t *payload = stack_buf;
    if (need > sizeof(stack_buf)) {
        heap_buf = (uint8_t *)malloc(need);
        if (!heap_buf) {
            return M2A_ERR_NO_MEM;
        }
        payload = heap_buf;
    }

    size_t written = 0u;
    st = m2a_ios_pack_submit_payload(qid, ibs, ib_count, waits, wait_count,
                                     signals, signal_count, payload, need, &written);
    if (st != M2A_OK) {
        free(heap_buf);
        return st;
    }

    struct m2a_ios_abi_submit_out resp;
    memset(&resp, 0, sizeof(resp));
    size_t resp_sz = sizeof(resp);

    int32_t kr = ios_call(ctx, ctx->selectors.submit, NULL, 0u, payload, written,
                          NULL, NULL, &resp, &resp_sz);
    free(heap_buf);

    if (kr != 0 || resp_sz < sizeof(resp) || resp.status != 0) {
        return M2A_ERR_GPU_FAULT;
    }

    pthread_mutex_lock(&ctx->lock);
    ctx->stats.submit_count++;
    pthread_mutex_unlock(&ctx->lock);

    *out_fence = resp.fence;
    return M2A_OK;
}

static m2a_status_t ios_wait_fence(void *vctx, uint64_t qid, uint64_t fence, uint64_t timeout_ns) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || qid == 0u) {
        return M2A_ERR_INVALID_ARG;
    }
    if (fence == 0u) {
        return M2A_OK;
    }

    if (ctx->abi_v2) {
        uint64_t bounded = (timeout_ns == 0u || timeout_ns > IOS_V2_DEFAULT_WAIT_NS)
                               ? IOS_V2_DEFAULT_WAIT_NS
                               : timeout_ns;
        struct m2a_ios_v2_abi_wait_fence_in req = {
            .fence = fence,
            .timeout_ns = bounded,
        };
        int32_t kr = v2_call(ctx, M2A_IOS_V2_SEL_WAIT_FENCE, &req, sizeof(req), NULL, 0u);
        if (kr != 0) {
            if ((uint32_t)kr == 0xe00002d6u || kr == ETIMEDOUT) {
                return M2A_ERR_TIMEOUT;
            }
            return M2A_ERR_GPU_FAULT;
        }
        pthread_mutex_lock(&ctx->lock);
        ctx->stats.wait_fence_count++;
        pthread_mutex_unlock(&ctx->lock);
        return M2A_OK;
    }

    struct m2a_ios_abi_wait_fence_in req;
    memset(&req, 0, sizeof(req));
    req.qid = qid;
    req.fence = fence;
    req.timeout_ns = timeout_ns;

    int32_t kr = ios_call(ctx, ctx->selectors.wait_fence, NULL, 0u, &req, sizeof(req),
                          NULL, NULL, NULL, NULL);
    if (kr == ETIMEDOUT) {
        return M2A_ERR_TIMEOUT;
    }
    if (kr != 0) {
        return M2A_ERR_GPU_FAULT;
    }

    pthread_mutex_lock(&ctx->lock);
    ctx->stats.wait_fence_count++;
    pthread_mutex_unlock(&ctx->lock);
    return M2A_OK;
}

static uint64_t ios_read_timestamp(void *vctx) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx) {
        return 0u;
    }
    if (ctx->abi_v2) {
        struct m2a_ios_v2_abi_timestamp_out ts_reply = { .ticks = 0u };
        if (v2_call(ctx, M2A_IOS_V2_SEL_GET_TIMESTAMP, NULL, 0u,
                    &ts_reply, sizeof(ts_reply)) == 0) {
            return ts_reply.ticks;
        }
    } else {
        uint64_t out_sc = 0u;
        uint32_t sc_cnt = 1u;
        if (ios_call(ctx, ctx->selectors.read_timestamp, NULL, 0u, NULL, 0u,
                     &out_sc, &sc_cnt, NULL, NULL) == 0 && sc_cnt >= 1u) {
            return out_sc;
        }
    }
    return mock_monotonic_ns();
}

static void ios_set_priority(void *vctx, uint32_t fg, uint32_t bg) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx) {
        return;
    }
    if (ctx->abi_v2) {
        uint32_t clamped_fg = (fg > 5u) ? 5u : fg;
        uint32_t clamped_bg = (bg > 5u) ? 5u : bg;
        if (clamped_fg == 3u) {
            clamped_fg = 2u;
        }
        struct m2a_ios_v2_abi_priority_in req = {
            .foreground = clamped_fg,
            .background = clamped_bg,
        };
        (void)v2_call(ctx, M2A_IOS_V2_SEL_SET_PRIORITY, &req, sizeof(req), NULL, 0u);
        return;
    }
    struct m2a_ios_abi_priority_in req;
    memset(&req, 0, sizeof(req));
    req.fg = fg;
    req.bg = bg;
    (void)ios_call(ctx, ctx->selectors.set_priority, NULL, 0u, &req, sizeof(req),
                   NULL, NULL, NULL, NULL);
}

static void ios_send_note(void *vctx, uint32_t kind, const uint32_t *words, uint32_t count) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || (count > 0u && !words)) {
        return;
    }
    if (ctx->abi_v2) {
        struct m2a_ios_v2_abi_note_in req;
        memset(&req, 0, sizeof(req));
#if defined(M2A_IOS_LOG_NOTE_MAGIC) && (M2A_IOS_LOG_NOTE_MAGIC != 0u)
        if (kind == M2A_NOTE_TRACE_LOG_LINE && count > 0u) {
            req.kind = 1u;
            req.words[0] = (uint32_t)M2A_IOS_LOG_NOTE_MAGIC;
            uint32_t max_payload = M2A_IOS_V2_MAX_NOTE_WORDS - 1u;
            uint32_t n = (count > max_payload) ? max_payload : count;
            req.count = 1u + n;
            memcpy(&req.words[1], words, (size_t)n * sizeof(uint32_t));
            ((char *)&req.words[1])[115] = '\0';
        } else
#endif
        {
            req.kind = (kind == 2u) ? 2u : 1u;
            uint32_t n = (count > M2A_IOS_V2_MAX_NOTE_WORDS) ? M2A_IOS_V2_MAX_NOTE_WORDS : count;
            req.count = n;
            if (n > 0u) {
                memcpy(req.words, words, (size_t)n * sizeof(uint32_t));
            }
        }
        if (v2_call(ctx, M2A_IOS_V2_SEL_NOTE, &req, sizeof(req), NULL, 0u) == 0) {
            pthread_mutex_lock(&ctx->lock);
            ctx->stats.note_count++;
            pthread_mutex_unlock(&ctx->lock);
        }
        return;
    }
    struct m2a_ios_abi_note_in req;
    memset(&req, 0, sizeof(req));
    req.kind = kind;
    uint32_t n = (count > M2A_IOS_MAX_NOTE_WORDS) ? M2A_IOS_MAX_NOTE_WORDS : count;
    req.count = n;
    if (n > 0u) {
        memcpy(req.words, words, (size_t)n * sizeof(uint32_t));
    }
    if (ios_call(ctx, ctx->selectors.send_note, NULL, 0u, &req, sizeof(req),
                 NULL, NULL, NULL, NULL) == 0) {
        pthread_mutex_lock(&ctx->lock);
        ctx->stats.note_count++;
        pthread_mutex_unlock(&ctx->lock);
    }
}

struct ios_ubwc_reg_in {
    uint64_t linear_va;
    uint64_t shadow_handle;
    uint32_t data_offset;
    uint32_t data_pitch;
    uint32_t meta_offset;
    uint32_t meta_pitch;
    uint32_t width;
    uint32_t height;
    uint32_t flags;
    uint32_t reserved;
};
_Static_assert(sizeof(struct ios_ubwc_reg_in) == 48u, "ios_ubwc_reg_in ABI size");

struct ios_ubwc_reg_out {
    uint32_t accepted;
    uint32_t gen;
};
_Static_assert(sizeof(struct ios_ubwc_reg_out) == 8u, "ios_ubwc_reg_out ABI size");

struct ios_xproc_ubwc_in {
    uint32_t op;
    uint32_t base_fmt;
    uint64_t linear_va;
    uint64_t shadow_handle;
    uint32_t data_offset;
    uint32_t data_pitch;
    uint32_t meta_offset;
    uint32_t meta_pitch;
    uint32_t width;
    uint32_t height;
    uint32_t ios_seed;
    uint32_t reserved;
};
_Static_assert(sizeof(struct ios_xproc_ubwc_in) == 56u, "ios_xproc_ubwc_in ABI size");

struct ios_xproc_ubwc_out {
    uint32_t accepted;
    uint32_t gen;
    uint32_t ios_seed;
    uint32_t base_fmt;
    uint64_t handle;
    uint64_t bytes;
    uint32_t data_offset;
    uint32_t data_pitch;
    uint32_t meta_offset;
    uint32_t meta_pitch;
    uint32_t width;
    uint32_t height;
};
_Static_assert(sizeof(struct ios_xproc_ubwc_out) == 56u, "ios_xproc_ubwc_out ABI size");

static int32_t ios_call_v2_on_conn(struct m2a_ios_ctx *ctx, uint64_t conn,
                                   uint32_t method, const void *in_buf, size_t in_sz,
                                   void *out_buf, size_t expected_out_sz) {
    if (!ctx || conn == 0u || !ctx->vt || !ctx->vt->call_method) {
        return -1;
    }
    size_t out_sz = expected_out_sz;
    if (!ctx->use_tunnel) {
        int32_t kr = ctx->vt->call_method(ctx->vt_ctx, conn, method, NULL, 0u,
                                          in_buf, in_sz, NULL, NULL,
                                          out_buf, expected_out_sz ? &out_sz : NULL);
        if (kr == 0 && (expected_out_sz == 0u || out_sz == expected_out_sz)) {
            return 0;
        }
    }
    uint8_t stack_buf[256];
    uint8_t *heap_buf = NULL;
    size_t total_in = sizeof(struct m2a_ios_v2_tunnel_hdr) + in_sz;
    uint8_t *wire = stack_buf;
    if (total_in > sizeof(stack_buf)) {
        heap_buf = (uint8_t *)malloc(total_in);
        if (!heap_buf) {
            return -1;
        }
        wire = heap_buf;
    }
    struct m2a_ios_v2_tunnel_hdr hdr = {
        .magic = ctx->use_tunnel ? ctx->tunnel_magic : 0x4e544e4cu,
        .method = method,
    };
    memcpy(wire, &hdr, sizeof(hdr));
    if (in_sz > 0u && in_buf) {
        memcpy(wire + sizeof(hdr), in_buf, in_sz);
    }
    uint32_t carrier = ctx->use_tunnel ? ctx->tunnel_carrier_sel : M2A_IOS_V2_SEL_GET_DEV_INFO;
    out_sz = expected_out_sz;
    int32_t kr = ctx->vt->call_method(ctx->vt_ctx, conn, carrier, NULL, 0u,
                                      wire, total_in, NULL, NULL,
                                      out_buf, expected_out_sz ? &out_sz : NULL);
    free(heap_buf);
    if (kr != 0 || (expected_out_sz != 0u && out_sz != expected_out_sz)) {
        return (kr != 0) ? kr : -1;
    }
    return 0;
}

static m2a_status_t ios_register_ubwc_shadow(void *vctx,
                                             uint64_t linear_va,
                                             uint64_t shadow_handle,
                                             uint32_t data_offset, uint32_t data_pitch,
                                             uint32_t meta_offset, uint32_t meta_pitch,
                                             uint32_t width, uint32_t height,
                                             uint32_t flags) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || !ctx->abi_v2) {
        return M2A_ERR_UNSUPPORTED;
    }
    struct ios_ubwc_reg_in req;
    memset(&req, 0, sizeof(req));
    req.linear_va = linear_va;
    req.shadow_handle = shadow_handle;
    req.data_offset = data_offset;
    req.data_pitch = data_pitch;
    req.meta_offset = meta_offset;
    req.meta_pitch = meta_pitch;
    req.width = width;
    req.height = height;
    req.flags = flags;
    struct ios_ubwc_reg_out resp;
    memset(&resp, 0, sizeof(resp));
    if (flags == 1u || flags == 2u) {
        uint64_t snap_conn = 0u;
        char svc_name[IOS_SERVICE_NAME_LEN];
        memset(svc_name, 0, sizeof(svc_name));
        pthread_mutex_lock(&ctx->lock);
        snap_conn = ctx->snap_conn;
        snprintf(svc_name, sizeof(svc_name), "%s", ctx->service_name);
        pthread_mutex_unlock(&ctx->lock);
        if (snap_conn == 0u && svc_name[0] != '\0' && ctx->vt && ctx->vt->service_matching_open) {
            uint64_t opened = 0u;
            if (ctx->vt->service_matching_open(ctx->vt_ctx, svc_name, 0x4148u, &opened) == 0 &&
                opened != 0u) {
                pthread_mutex_lock(&ctx->lock);
                if (ctx->snap_conn == 0u) {
                    ctx->snap_conn = opened;
                    opened = 0u;
                }
                snap_conn = ctx->snap_conn;
                pthread_mutex_unlock(&ctx->lock);
                if (opened != 0u && ctx->vt->service_close) {
                    (void)ctx->vt->service_close(ctx->vt_ctx, opened);
                }
            }
        }
        if (snap_conn == 0u) {
            return M2A_ERR_UNSUPPORTED;
        }
        int32_t kr = ios_call_v2_on_conn(ctx, snap_conn, 0x7103u, &req, sizeof(req),
                                         &resp, sizeof(resp));
        return (kr == 0 && resp.accepted != 0u) ? M2A_OK : M2A_ERR_UNSUPPORTED;
    }
    int32_t kr = v2_call(ctx, 0x7103u, &req, sizeof(req), &resp, sizeof(resp));
    if (kr != 0 && !ctx->use_tunnel) {
        size_t out_sz = sizeof(resp);
        kr = v2_call_tunnel_magic(ctx, M2A_IOS_V2_SEL_GET_DEV_INFO, 0x4e544e4cu,
                                  0x7103u, &req, sizeof(req), &resp, &out_sz);
        if (kr != 0 || out_sz != sizeof(resp)) {
            return M2A_ERR_UNSUPPORTED;
        }
    } else if (kr != 0) {
        return M2A_ERR_UNSUPPORTED;
    }
    return (resp.accepted != 0u) ? M2A_OK : M2A_ERR_UNSUPPORTED;
}

static m2a_status_t ios_xproc_ubwc(void *vctx,
                                   uint32_t op,
                                   uint64_t linear_va,
                                   uint64_t shadow_handle,
                                   uint32_t base_fmt,
                                   uint32_t data_offset, uint32_t data_pitch,
                                   uint32_t meta_offset, uint32_t meta_pitch,
                                   uint32_t width, uint32_t height,
                                   uint32_t ios_seed,
                                   struct m2a_xproc_ubwc_info *out) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || !ctx->abi_v2 || !out) {
        return M2A_ERR_UNSUPPORTED;
    }
    memset(out, 0, sizeof(*out));
    struct ios_xproc_ubwc_in req;
    memset(&req, 0, sizeof(req));
    req.op = op;
    req.base_fmt = base_fmt;
    req.linear_va = linear_va;
    req.shadow_handle = shadow_handle;
    req.data_offset = data_offset;
    req.data_pitch = data_pitch;
    req.meta_offset = meta_offset;
    req.meta_pitch = meta_pitch;
    req.width = width;
    req.height = height;
    req.ios_seed = ios_seed;
    struct ios_xproc_ubwc_out resp;
    memset(&resp, 0, sizeof(resp));
    int32_t kr = v2_call(ctx, 0x7104u, &req, sizeof(req), &resp, sizeof(resp));
    if (kr != 0 && !ctx->use_tunnel) {
        size_t out_sz = sizeof(resp);
        kr = v2_call_tunnel_magic(ctx, M2A_IOS_V2_SEL_GET_DEV_INFO, 0x4e544e4cu,
                                  0x7104u, &req, sizeof(req), &resp, &out_sz);
        if (kr != 0 || out_sz != sizeof(resp)) {
            return M2A_ERR_UNSUPPORTED;
        }
    } else if (kr != 0) {
        return M2A_ERR_UNSUPPORTED;
    }
    if (resp.accepted != 0u && op == 4u && resp.handle != 0u) {
        m2a_status_t trk = ios_track_bo(ctx, resp.handle, resp.bytes,
                                        M2A_BO_GPU_READ_ONLY | M2A_BO_EXPLICIT_SYNC,
                                        0u, 0u, NULL, NULL, true);
        if (trk != M2A_OK) {
            (void)ios_release_bo_handle(ctx, resp.handle);
            return trk;
        }
    }
    out->accepted = resp.accepted;
    out->gen = resp.gen;
    out->ios_seed = resp.ios_seed;
    out->base_fmt = resp.base_fmt;
    out->handle = resp.handle;
    out->bytes = resp.bytes;
    out->data_offset = resp.data_offset;
    out->data_pitch = resp.data_pitch;
    out->meta_offset = resp.meta_offset;
    out->meta_pitch = resp.meta_pitch;
    out->width = resp.width;
    out->height = resp.height;
    return (resp.accepted != 0u) ? M2A_OK : M2A_ERR_UNSUPPORTED;
}

static const struct m2a_transport_ops g_ios_transport_ops = {
    .query_caps     = ios_query_caps,
    .bo_alloc       = ios_bo_alloc,
    .bo_vma_map     = ios_bo_vma_map,
    .bo_vma_unmap   = ios_bo_vma_unmap,
    .bo_import_host = ios_bo_import_host,
    .bo_cpu_map     = ios_bo_cpu_map,
    .bo_cpu_unmap   = ios_bo_cpu_unmap,
    .bo_sync_cache  = ios_bo_sync_cache,
    .bo_free        = ios_bo_free,
    .queue_create   = ios_queue_create,
    .queue_destroy  = ios_queue_destroy,
    .submit         = ios_submit,
    .wait_fence     = ios_wait_fence,
    .read_timestamp = ios_read_timestamp,
    .set_priority   = ios_set_priority,
    .send_note      = ios_send_note,
    .register_ubwc_shadow = ios_register_ubwc_shadow,
    .xproc_ubwc     = ios_xproc_ubwc,
};

/* --------------------------------------------------------------------------
 * Public Lifecycle, Device Helper & Offline Mock Helpers
 * -------------------------------------------------------------------------- */

static bool parse_u32_env(const char *env_name, uint32_t *out_val) {
    const char *raw = getenv(env_name);
    if (!raw || raw[0] == '\0') {
        return false;
    }
    char *endp = NULL;
    unsigned long parsed = strtoul(raw, &endp, 0);
    if (endp == raw || *endp != '\0') {
        return false;
    }
    *out_val = (uint32_t)parsed;
    return true;
}

static enum m2a_ios_abi_mode parse_abi_mode_str(const char *s, enum m2a_ios_abi_mode fallback) {
    if (!s || s[0] == '\0') {
        return fallback;
    }
    if (strcmp(s, "1") == 0 || strcmp(s, "v1") == 0 || strcmp(s, "V1") == 0) {
        return M2A_IOS_ABI_V1;
    }
    if (strcmp(s, "2") == 0 || strcmp(s, "v2") == 0 || strcmp(s, "V2") == 0) {
        return M2A_IOS_ABI_V2;
    }
    if (strcmp(s, "0") == 0 || strcmp(s, "auto") == 0 || strcmp(s, "AUTO") == 0) {
        return M2A_IOS_ABI_AUTO;
    }
    return fallback;
}

static void resolve_transport_config(struct m2a_ios_ctx *ctx,
                                     const struct m2a_ios_transport_cfg *cfg) {
    const char *env_svc = getenv(M2A_IOS_ENV_SERVICE);
    const char *chosen = NULL;
    if (cfg && cfg->service_name && cfg->service_name[0] != '\0') {
        chosen = cfg->service_name;
        ctx->service_explicit = true;
    } else if (env_svc && env_svc[0] != '\0') {
        chosen = env_svc;
        ctx->service_explicit = true;
    } else {
        chosen = M2A_IOS_DEFAULT_SERVICE;
        ctx->service_explicit = false;
    }
    snprintf(ctx->service_name, sizeof(ctx->service_name), "%s", chosen);

    uint32_t open_t = (cfg && cfg->open_type != 0u) ? cfg->open_type
                                                    : (uint32_t)M2A_IOS_DEFAULT_OPEN_TYPE;
    (void)parse_u32_env(M2A_IOS_ENV_OPEN_TYPE, &open_t);
    ctx->open_type = open_t;

    enum m2a_ios_abi_mode abi_m = (cfg && cfg->abi_mode != M2A_IOS_ABI_AUTO)
                                      ? cfg->abi_mode
                                      : (enum m2a_ios_abi_mode)M2A_IOS_DEFAULT_ABI;
    const char *env_abi = getenv(M2A_IOS_ENV_ABI_VERSION);
    if (!env_abi || env_abi[0] == '\0') {
        env_abi = getenv(M2A_IOS_ENV_ABI);
    }
    ctx->abi_mode = parse_abi_mode_str(env_abi, abi_m);

    uint32_t tmagic = (cfg && cfg->tunnel_magic != 0u) ? cfg->tunnel_magic
                                                       : (uint32_t)M2A_IOS_DEFAULT_TUNNEL_MAGIC;
    (void)parse_u32_env(M2A_IOS_ENV_TUNNEL_MAGIC, &tmagic);
    ctx->tunnel_magic = tmagic;

    uint32_t tcarrier = cfg ? cfg->tunnel_carrier_sel : 0u;
    bool tfixed = cfg ? cfg->tunnel_carrier_fixed : false;
    if (parse_u32_env(M2A_IOS_ENV_TUNNEL_CARRIER, &tcarrier)) {
        tfixed = true;
    }
    ctx->tunnel_carrier_sel = tcarrier;
    ctx->tunnel_carrier_fixed = tfixed;
}

static bool ios_open_service_with_fallback(struct m2a_ios_ctx *ctx, bool use_mock) {
    if (ctx->vt->service_matching_open(ctx->vt_ctx, ctx->service_name,
                                       ctx->open_type, &ctx->conn) == 0 &&
        ctx->conn != 0u) {
        return true;
    }
    if (ctx->service_explicit || use_mock) {
        return false;
    }
    static const struct {
        const char *name;
        uint32_t    open_type;
        uint32_t    tunnel_magic;
    } k_fallback_services[] = {
        { "NativeAdrenoGpu",  0x4147u, 0x4e544e4cu },
        { "IOAcceleratorES",  0u,      0u          },
        { "M2AAdrenoDriver",  0u,      0u          },
    };
    for (size_t i = 0u; i < M2A_ARRAY_SIZE(k_fallback_services); i++) {
        const char *svc_name = k_fallback_services[i].name;
        uint32_t try_open = (k_fallback_services[i].open_type != 0u)
                                ? k_fallback_services[i].open_type
                                : ctx->open_type;
        if (strcmp(ctx->service_name, svc_name) == 0 && try_open == ctx->open_type) {
            continue;
        }
        uint64_t conn = 0u;
        if (ctx->vt->service_matching_open(ctx->vt_ctx, svc_name,
                                           try_open, &conn) == 0 &&
            conn != 0u) {
            snprintf(ctx->service_name, sizeof(ctx->service_name), "%s", svc_name);
            ctx->open_type = try_open;
            if (ctx->tunnel_magic == 0u && k_fallback_services[i].tunnel_magic != 0u) {
                ctx->tunnel_magic = k_fallback_services[i].tunnel_magic;
            }
            ctx->conn = conn;
            return true;
        }
    }
    return false;
}

m2a_status_t m2a_ios_adreno_create(const struct m2a_ios_transport_cfg *cfg,
                                   const struct m2a_transport_ops **out_ops,
                                   void **out_ctx) {
    if (!out_ops || !out_ctx) {
        return M2A_ERR_INVALID_ARG;
    }

    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)calloc(1u, sizeof(*ctx));
    if (!ctx) {
        return M2A_ERR_NO_MEM;
    }
    if (pthread_mutex_init(&ctx->lock, NULL) != 0) {
        free(ctx);
        return M2A_ERR_NO_MEM;
    }

    if (cfg) {
        ctx->cfg = *cfg;
    } else {
        m2a_ios_default_config(&ctx->cfg);
    }
    resolve_transport_config(ctx, cfg);

    if (cfg && cfg->use_custom_selectors) {
        ctx->selectors = cfg->selectors;
    } else {
        init_default_selectors(&ctx->selectors);
    }

    bool use_mock = (cfg && cfg->force_mock_backend);
#ifndef __APPLE__
    if (!cfg || !cfg->iokit_vtable) {
        use_mock = true;
    }
#endif

    if (cfg && cfg->iokit_vtable) {
        ctx->vt = cfg->iokit_vtable;
        ctx->vt_ctx = cfg->iokit_user_ctx;
    } else if (use_mock) {
        ctx->mock = (struct ios_mock_state *)calloc(1u, sizeof(*ctx->mock));
        if (!ctx->mock) {
            pthread_mutex_destroy(&ctx->lock);
            free(ctx);
            return M2A_ERR_NO_MEM;
        }
        if (pthread_mutex_init(&ctx->mock->lock, NULL) != 0) {
            free(ctx->mock);
            pthread_mutex_destroy(&ctx->lock);
            free(ctx);
            return M2A_ERR_NO_MEM;
        }
        ctx->mock->selectors = ctx->selectors;
        ctx->mock->host_page_size = detect_host_page_size();
        ctx->mock->abi_v2 = (ctx->abi_mode == M2A_IOS_ABI_V2);
        ctx->mock->tunnel_magic = ctx->tunnel_magic;
        ctx->mock->tunnel_carrier_sel = ctx->tunnel_carrier_sel;
        ctx->owns_mock = true;
        ctx->vt = &g_mock_iokit_vtable;
        ctx->vt_ctx = ctx->mock;
    } else {
#ifdef __APPLE__
        ctx->vt = &g_apple_iokit_vtable;
        ctx->vt_ctx = NULL;
#else
        pthread_mutex_destroy(&ctx->lock);
        free(ctx);
        return M2A_ERR_UNSUPPORTED;
#endif
    }

    if (!ctx->vt->service_matching_open || !ctx->vt->call_method || !ctx->vt->service_close) {
        m2a_ios_adreno_destroy(ctx);
        return M2A_ERR_INVALID_ARG;
    }

    if (!ios_open_service_with_fallback(ctx, use_mock)) {
        m2a_ios_adreno_destroy(ctx);
        return M2A_ERR_IO;
    }

    m2a_status_t st = ios_probe_caps(ctx);
    if (st != M2A_OK) {
        m2a_ios_adreno_destroy(ctx);
        return st;
    }

    *out_ops = &g_ios_transport_ops;
    *out_ctx = ctx;
    return M2A_OK;
}

void m2a_ios_adreno_destroy(void *vctx) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx) {
        return;
    }
    for (uint32_t i = 0u; i < IOS_BO_HASH_CAP; i++) {
        if (ctx->bos[i].slot_state == IOS_BO_SLOT_USED) {
            if (ctx->bos[i].retained_surface && ctx->vt && ctx->vt->iosurface_release) {
                ctx->vt->iosurface_release(ctx->vt_ctx, ctx->bos[i].retained_surface);
            }
            ctx->bos[i].in_use = false;
            ctx->bos[i].slot_state = IOS_BO_SLOT_EMPTY;
        }
    }
    ctx->bo_count = 0u;
    ctx->vma_count = 0u;
    memset(ctx->vma_cache, 0, sizeof(ctx->vma_cache));
    if (ctx->snap_conn != 0u && ctx->vt && ctx->vt->service_close) {
        (void)ctx->vt->service_close(ctx->vt_ctx, ctx->snap_conn);
        ctx->snap_conn = 0u;
    }
    if (ctx->conn != 0u && ctx->vt && ctx->vt->service_close) {
        (void)ctx->vt->service_close(ctx->vt_ctx, ctx->conn);
        ctx->conn = 0u;
    }
    if (ctx->owns_mock && ctx->mock) {
        pthread_mutex_destroy(&ctx->mock->lock);
        free(ctx->mock);
        ctx->mock = NULL;
    }
    pthread_mutex_destroy(&ctx->lock);
    free(ctx);
}

m2a_status_t m2a_ios_import_iosurface(struct m2a_device *dev, uint32_t surface_id,
                                      void *iosurface_ref, uint32_t plane,
                                      uint64_t logical_bytes, uint32_t flags,
                                      struct m2a_bo **out_bo) {
    if (!dev || !out_bo || (surface_id == 0u && iosurface_ref == NULL)) {
        return M2A_ERR_INVALID_ARG;
    }
    struct m2a_ios_surface_import_desc desc;
    memset(&desc, 0, sizeof(desc));
    desc.surface_id = surface_id;
    desc.plane = plane;
    desc.iosurface_ref = iosurface_ref;
    desc.bytes = logical_bytes;

    uint64_t span = (logical_bytes > 0u) ? logical_bytes : (uint64_t)M2A_GPU_PAGE_SIZE;
    return m2a_bo_import_host(dev, &desc, span, flags | M2A_BO_IOSURFACE, out_bo);
}

m2a_status_t m2a_ios_adreno_get_stats(void *vctx, struct m2a_ios_transport_stats *out_stats) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || !out_stats) {
        return M2A_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&ctx->lock);
    *out_stats = ctx->stats;
    pthread_mutex_unlock(&ctx->lock);
    out_stats->cache_clean_count +=
        (uint64_t)atomic_load_explicit(&ctx->atomic_cache_clean_count, memory_order_relaxed);
    out_stats->cache_inval_count +=
        (uint64_t)atomic_load_explicit(&ctx->atomic_cache_inval_count, memory_order_relaxed);
    out_stats->iosurf_clean_skip_count =
        (uint64_t)atomic_load_explicit(&ctx->atomic_iosurf_clean_skip_count, memory_order_relaxed);
    out_stats->iosurf_clean_run_count =
        (uint64_t)atomic_load_explicit(&ctx->atomic_iosurf_clean_run_count, memory_order_relaxed);
    out_stats->iosurf_clean_kib =
        (uint64_t)atomic_load_explicit(&ctx->atomic_iosurf_clean_kib, memory_order_relaxed);
    out_stats->nocopy_clean_run_count =
        (uint64_t)atomic_load_explicit(&ctx->atomic_nocopy_clean_run_count, memory_order_relaxed);
    out_stats->nocopy_clean_kib =
        (uint64_t)atomic_load_explicit(&ctx->atomic_nocopy_clean_kib, memory_order_relaxed);
    out_stats->nocopy_ro_skip_count =
        (uint64_t)atomic_load_explicit(&ctx->atomic_nocopy_ro_skip_count, memory_order_relaxed);
    out_stats->nocopy_ro_skip_kib =
        (uint64_t)atomic_load_explicit(&ctx->atomic_nocopy_ro_skip_kib, memory_order_relaxed);
    out_stats->nocopy_sro_clean_count =
        (uint64_t)atomic_load_explicit(&ctx->atomic_nocopy_sro_clean_count, memory_order_relaxed);
    out_stats->nocopy_sro_clean_kib =
        (uint64_t)atomic_load_explicit(&ctx->atomic_nocopy_sro_clean_kib, memory_order_relaxed);
    return M2A_OK;
}

const char *m2a_ios_adreno_service_name(void *vctx) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    return ctx ? ctx->service_name : NULL;
}

uint32_t m2a_ios_adreno_open_type(void *vctx) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    return ctx ? ctx->open_type : 0u;
}

uint32_t m2a_ios_adreno_abi_version(void *vctx) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx) {
        return 0u;
    }
    return ctx->abi_v2 ? M2A_IOS_ABI_VERSION_V2 : M2A_IOS_ABI_VERSION;
}

bool m2a_ios_adreno_tunnel_active(void *vctx, uint32_t *out_carrier_sel) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || !ctx->use_tunnel) {
        return false;
    }
    if (out_carrier_sel) {
        *out_carrier_sel = ctx->tunnel_carrier_sel;
    }
    return true;
}

m2a_status_t m2a_ios_mock_register_surface(void *vctx, uint32_t surface_id,
                                           void *backing, uint64_t bytes,
                                           void **out_ref) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || !ctx->mock || surface_id == 0u || !backing || bytes == 0u) {
        return M2A_ERR_INVALID_ARG;
    }
    struct ios_mock_state *st = ctx->mock;
    pthread_mutex_lock(&st->lock);
    for (uint32_t i = 0u; i < IOS_MAX_MOCK_SURF; i++) {
        if (st->surfaces[i].in_use && st->surfaces[i].surface_id == surface_id) {
            pthread_mutex_unlock(&st->lock);
            return M2A_ERR_BUSY;
        }
    }
    for (uint32_t i = 0u; i < IOS_MAX_MOCK_SURF; i++) {
        if (!st->surfaces[i].in_use) {
            st->surfaces[i].in_use = true;
            st->surfaces[i].surface_id = surface_id;
            st->surfaces[i].backing = backing;
            st->surfaces[i].bytes = bytes;
            st->surfaces[i].refcnt = 0u;
            st->surfaces[i].seed = 1u;
            if (out_ref) {
                *out_ref = (void *)&st->surfaces[i];
            }
            pthread_mutex_unlock(&st->lock);
            return M2A_OK;
        }
    }
    pthread_mutex_unlock(&st->lock);
    return M2A_ERR_NO_MEM;
}

void m2a_ios_mock_unregister_surface(void *vctx, uint32_t surface_id) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || !ctx->mock || surface_id == 0u) {
        return;
    }
    struct ios_mock_state *st = ctx->mock;
    pthread_mutex_lock(&st->lock);
    for (uint32_t i = 0u; i < IOS_MAX_MOCK_SURF; i++) {
        if (st->surfaces[i].in_use && st->surfaces[i].surface_id == surface_id) {
            memset(&st->surfaces[i], 0, sizeof(st->surfaces[i]));
            break;
        }
    }
    pthread_mutex_unlock(&st->lock);
}

void m2a_ios_mock_bump_surface_seed(void *vctx, uint32_t surface_id) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || !ctx->mock || surface_id == 0u) {
        return;
    }
    struct ios_mock_state *st = ctx->mock;
    pthread_mutex_lock(&st->lock);
    for (uint32_t i = 0u; i < IOS_MAX_MOCK_SURF; i++) {
        if (st->surfaces[i].in_use && st->surfaces[i].surface_id == surface_id) {
            st->surfaces[i].seed++;
            break;
        }
    }
    pthread_mutex_unlock(&st->lock);
}

void m2a_ios_mock_set_host_vm_flags(void *vctx, uint32_t flags) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || !ctx->mock) {
        return;
    }
    struct ios_mock_state *st = ctx->mock;
    pthread_mutex_lock(&st->lock);
    st->host_vm_flags = flags;
    pthread_mutex_unlock(&st->lock);
}

m2a_status_t m2a_ios_mock_verify_vma_mapped(void *vctx, uint64_t iova, uint64_t bytes,
                                            bool *out_mapped) {
    struct m2a_ios_ctx *ctx = (struct m2a_ios_ctx *)vctx;
    if (!ctx || !ctx->mock || !out_mapped) {
        return M2A_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&ctx->mock->lock);
    *out_mapped = mock_range_mapped(ctx->mock, iova, bytes);
    pthread_mutex_unlock(&ctx->mock->lock);
    return M2A_OK;
}
