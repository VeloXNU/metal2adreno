#include "m2a/m2a_transport.h"
#include "transport/kgsl_uapi.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define KGSL_DEFAULT_DEVICE_PATH "/dev/kgsl-3d0"
#define KGSL_MAX_TRACKED_BOS     2048u
#define KGSL_PROF_SLOTS          16u
#define KGSL_ALWAYSON_HZ         19200000ULL

struct kgsl_tracked_bo {
    bool     in_use;
    uint32_t id;
    uint64_t gpuaddr;
    uint64_t alloc_size;
    uint64_t flags;
};

struct kgsl_prof_slot {
    uint32_t id;
    uint64_t gpuaddr;
    uint64_t size;
    struct m2a_kgsl_cmdbatch_profiling_buffer *cpu_ptr;
    uint32_t context_id;
    uint32_t timestamp;
    bool     in_flight;
};

struct m2a_kgsl_ctx {
    int                           fd;
    pthread_mutex_t               lock;
    struct m2a_gpu_caps           caps;
    struct m2a_android_kgsl_config cfg;
    uint32_t                      device_id;
    bool                          profiling_supported;

    struct kgsl_tracked_bo        bos[KGSL_MAX_TRACKED_BOS];
    bool                          qslot_used[M2A_MAX_QUEUES];
    uint32_t                      qslot_ctxt[M2A_MAX_QUEUES];

    struct kgsl_prof_slot         prof[KGSL_PROF_SLOTS];
    uint32_t                      prof_next;
    atomic_uint_fast64_t          last_gpu_time_ns;
};

static int safe_ioctl(int fd, unsigned long req, void *arg) {
    int ret = -1;
    do {
#ifdef __ANDROID__
        ret = ioctl(fd, (unsigned int)req, arg);
#else
        ret = ioctl(fd, req, arg);
#endif
    } while (ret == -1 && (errno == EINTR || errno == EAGAIN));
    return ret;
}

static int get_kgsl_prop(int fd, unsigned int type, void *val, size_t sz) {
    struct m2a_kgsl_device_getproperty prop;
    memset(&prop, 0, sizeof(prop));
    prop.type = type;
    prop.value = val;
    prop.sizebytes = sz;
    return safe_ioctl(fd, M2A_IOCTL_KGSL_DEVICE_GETPROPERTY, &prop);
}

static uint32_t infer_gpu_id(uint32_t chip_id, uint32_t devinfo_gpu_id) {
    if (devinfo_gpu_id != 0u && devinfo_gpu_id < 1000u) {
        return devinfo_gpu_id;
    }
    uint32_t core = (chip_id >> 24) & 0xffu;
    if (core >= 0x44u) {
        /* Gen8 chip_id encoding (e.g. 0x44050a31 => Adreno 840) */
        uint32_t maj_min = (chip_id >> 8) & 0xffffu;
        if (maj_min == 0x050au) {
            return 840u;
        }
        if (maj_min == 0x0300u) {
            return 830u;
        }
        return 800u;
    }
    if (core >= 0x40u) {
        /* Gen7 chip_id encoding (e.g. 0x43051401 => Adreno 750) */
        uint32_t maj_min = (chip_id >> 8) & 0xffffu;
        if (maj_min == 0x0514u) {
            return 750u;
        }
        if (maj_min == 0x050au || maj_min == 0x050bu) {
            return 740u;
        }
        if (maj_min == 0x0300u) {
            return 730u;
        }
        return 700u;
    }
    return core * 100u + ((chip_id >> 16) & 0xffu) * 10u + ((chip_id >> 8) & 0xffu);
}

static uint64_t ticks_to_ns(uint64_t ticks) {
    return (ticks * 1000000000ULL) / KGSL_ALWAYSON_HZ;
}

static m2a_status_t kgsl_probe_caps(struct m2a_kgsl_ctx *ctx) {
    struct m2a_kgsl_devinfo info;
    memset(&info, 0, sizeof(info));
    if (get_kgsl_prop(ctx->fd, M2A_KGSL_PROP_DEVICE_INFO, &info, sizeof(info)) != 0) {
        return M2A_ERR_IO;
    }

    ctx->device_id = info.device_id;

    uint64_t gmem_base = (uint64_t)info.gmem_gpubaseaddr;
    uint64_t prop_gmem_base = 0u;
    if (get_kgsl_prop(ctx->fd, M2A_KGSL_PROP_UCHE_GMEM_VADDR, &prop_gmem_base,
                      sizeof(prop_gmem_base)) == 0 && prop_gmem_base != 0u) {
        gmem_base = prop_gmem_base;
    }

    uint32_t hbb = 16u;
    (void)get_kgsl_prop(ctx->fd, M2A_KGSL_PROP_HIGHEST_BANK_BIT, &hbb, sizeof(hbb));

    uint32_t ubwc_mode = M2A_KGSL_UBWC_NONE;
    (void)get_kgsl_prop(ctx->fd, M2A_KGSL_PROP_UBWC_MODE, &ubwc_mode, sizeof(ubwc_mode));

    uint64_t va_start = 0x10000000ULL;
    uint64_t va_top = (1ULL << 39);
    uint64_t va64_size = 0u;
    if (get_kgsl_prop(ctx->fd, M2A_KGSL_PROP_GPU_VA64_SIZE, &va64_size, sizeof(va64_size)) == 0 &&
        va64_size > va_start) {
        va_top = va64_size;
    } else {
        uint32_t bitness = 0u;
        if (get_kgsl_prop(ctx->fd, M2A_KGSL_PROP_DEVICE_BITNESS, &bitness, sizeof(bitness)) == 0 &&
            bitness >= 32u && bitness <= 48u) {
            va_top = (bitness == 48u) ? (1ULL << 48) : (1ULL << bitness);
        }
    }

    uint64_t trap_base = 0u;
    if (get_kgsl_prop(ctx->fd, M2A_KGSL_PROP_UCHE_TRAP_BASE, &trap_base,
                      sizeof(trap_base)) != 0 || trap_base == 0u) {
        trap_base = va_top;
    }
    if (trap_base > va_start && trap_base < va_top) {
        va_top = trap_base;
    }

    long page_sz = sysconf(_SC_PAGESIZE);
    if (page_sz < (long)M2A_GPU_PAGE_SIZE) {
        page_sz = (long)M2A_GPU_PAGE_SIZE;
    }

    memset(&ctx->caps, 0, sizeof(ctx->caps));
    ctx->caps.chip_id = (uint32_t)info.chip_id;
    ctx->caps.gpu_id = infer_gpu_id((uint32_t)info.chip_id, (uint32_t)info.gpu_id);
    ctx->caps.gmem_bytes = (uint32_t)info.gmem_sizebytes;
    ctx->caps.gmem_base = gmem_base;
    ctx->caps.uche_trap_base = trap_base;
    ctx->caps.va_start = va_start;
    ctx->caps.va_size = (va_top > va_start) ? (va_top - va_start) : 0ULL;
    ctx->caps.host_page_size = (uint32_t)page_sz;
    ctx->caps.highest_bank_bit = hbb;
    ctx->caps.ubwc_version = ubwc_mode;
    switch (ubwc_mode) {
    case M2A_KGSL_UBWC_1_0:
        ctx->caps.ubwc_swizzle = 0x7u;
        ctx->caps.macrotile_mode = 0u;
        break;
    case M2A_KGSL_UBWC_2_0:
    case M2A_KGSL_UBWC_3_0:
        ctx->caps.ubwc_swizzle = 0x6u;
        ctx->caps.macrotile_mode = 0u;
        break;
    case M2A_KGSL_UBWC_4_0:
        ctx->caps.ubwc_swizzle = 0x6u;
        ctx->caps.macrotile_mode = 1u;
        break;
    default:
        ctx->caps.ubwc_swizzle = 0x6u;
        ctx->caps.macrotile_mode = 1u;
        break;
    }
    /* KGSL assigns GPU IOVAs in kernel via GPUOBJ_ALLOC + GPUOBJ_INFO;
     * M2A_CAP_CLIENT_IOVA is intentionally 0. M2A_CAP_IO_COHERENT is left 0 so
     * explicit IOCTL_KGSL_GPUOBJ_SYNC clean/invalidate paths are always exercised. */
    ctx->caps.cap_flags = M2A_CAP_KERNEL_PROTECTED;
    return M2A_OK;
}

static m2a_status_t kgsl_query_caps(void *vctx, struct m2a_gpu_caps *out) {
    struct m2a_kgsl_ctx *ctx = (struct m2a_kgsl_ctx *)vctx;
    if (!ctx || !out) {
        return M2A_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&ctx->lock);
    *out = ctx->caps;
    pthread_mutex_unlock(&ctx->lock);
    return M2A_OK;
}

static m2a_status_t kgsl_track_bo(struct m2a_kgsl_ctx *ctx, uint32_t id,
                                  uint64_t gpuaddr, uint64_t alloc_size, uint64_t flags) {
    pthread_mutex_lock(&ctx->lock);
    for (uint32_t i = 0u; i < KGSL_MAX_TRACKED_BOS; i++) {
        if (!ctx->bos[i].in_use) {
            ctx->bos[i].in_use = true;
            ctx->bos[i].id = id;
            ctx->bos[i].gpuaddr = gpuaddr;
            ctx->bos[i].alloc_size = alloc_size;
            ctx->bos[i].flags = flags;
            pthread_mutex_unlock(&ctx->lock);
            return M2A_OK;
        }
    }
    pthread_mutex_unlock(&ctx->lock);
    return M2A_ERR_NO_MEM;
}

static void kgsl_untrack_bo(struct m2a_kgsl_ctx *ctx, uint32_t id) {
    pthread_mutex_lock(&ctx->lock);
    for (uint32_t i = 0u; i < KGSL_MAX_TRACKED_BOS; i++) {
        if (ctx->bos[i].in_use && ctx->bos[i].id == id) {
            memset(&ctx->bos[i], 0, sizeof(ctx->bos[i]));
            break;
        }
    }
    pthread_mutex_unlock(&ctx->lock);
}

static bool kgsl_find_bo_by_iova(struct m2a_kgsl_ctx *ctx, uint64_t iova,
                                 uint32_t *out_id, uint64_t *out_off) {
    pthread_mutex_lock(&ctx->lock);
    for (uint32_t i = 0u; i < KGSL_MAX_TRACKED_BOS; i++) {
        if (!ctx->bos[i].in_use) {
            continue;
        }
        uint64_t start = ctx->bos[i].gpuaddr;
        uint64_t end = start + ctx->bos[i].alloc_size;
        if (iova >= start && iova < end) {
            *out_id = ctx->bos[i].id;
            *out_off = iova - start;
            pthread_mutex_unlock(&ctx->lock);
            return true;
        }
    }
    pthread_mutex_unlock(&ctx->lock);
    return false;
}

static m2a_status_t kgsl_bo_alloc(void *vctx, uint64_t bytes, uint32_t flags, struct m2a_bo *out) {
    struct m2a_kgsl_ctx *ctx = (struct m2a_kgsl_ctx *)vctx;
    if (!ctx || bytes == 0u || !out) {
        return M2A_ERR_INVALID_ARG;
    }

    uint64_t aligned = 0u;
    if (!m2a_align_up_u64(bytes, ctx->caps.host_page_size, &aligned)) {
        return M2A_ERR_OVERFLOW;
    }

    uint64_t kflags = 0u;
    if (flags & (M2A_BO_CPU_CACHED | M2A_BO_DESC_HEAP)) {
        kflags |= (M2A_KGSL_CACHEMODE_WRITEBACK << M2A_KGSL_CACHEMODE_SHIFT);
    } else {
        kflags |= (M2A_KGSL_CACHEMODE_WRITECOMBINE << M2A_KGSL_CACHEMODE_SHIFT);
    }
    if (flags & (M2A_BO_GPU_READ_ONLY | M2A_BO_SHADER | M2A_BO_DESC_HEAP)) {
        kflags |= M2A_KGSL_MEMFLAGS_GPUREADONLY;
    }

    struct m2a_kgsl_gpuobj_alloc alloc_req;
    memset(&alloc_req, 0, sizeof(alloc_req));
    alloc_req.size = aligned;
    alloc_req.flags = kflags;
    alloc_req.va_len = aligned;

    if (safe_ioctl(ctx->fd, M2A_IOCTL_KGSL_GPUOBJ_ALLOC, &alloc_req) != 0) {
        return M2A_ERR_NO_MEM;
    }

    struct m2a_kgsl_gpuobj_info info_req;
    memset(&info_req, 0, sizeof(info_req));
    info_req.id = alloc_req.id;
    if (safe_ioctl(ctx->fd, M2A_IOCTL_KGSL_GPUOBJ_INFO, &info_req) != 0 ||
        info_req.gpuaddr == 0u) {
        struct m2a_kgsl_gpuobj_free free_req;
        memset(&free_req, 0, sizeof(free_req));
        free_req.id = alloc_req.id;
        (void)safe_ioctl(ctx->fd, M2A_IOCTL_KGSL_GPUOBJ_FREE, &free_req);
        return M2A_ERR_IO;
    }

    uint64_t actual_sz = (alloc_req.mmapsize > 0u) ? (uint64_t)alloc_req.mmapsize : aligned;
    if (info_req.size > actual_sz) {
        actual_sz = (uint64_t)info_req.size;
    }

    if (kgsl_track_bo(ctx, alloc_req.id, (uint64_t)info_req.gpuaddr, actual_sz, kflags) != M2A_OK) {
        struct m2a_kgsl_gpuobj_free free_req;
        memset(&free_req, 0, sizeof(free_req));
        free_req.id = alloc_req.id;
        (void)safe_ioctl(ctx->fd, M2A_IOCTL_KGSL_GPUOBJ_FREE, &free_req);
        return M2A_ERR_NO_MEM;
    }

    memset(out, 0, sizeof(*out));
    out->handle = (uint64_t)alloc_req.id;
    out->iova = (uint64_t)info_req.gpuaddr;
    out->logical_size = bytes;
    out->alloc_size = actual_sz;
    out->flags = flags;
    return M2A_OK;
}

static void *kgsl_bo_cpu_map(void *vctx, struct m2a_bo *bo) {
    struct m2a_kgsl_ctx *ctx = (struct m2a_kgsl_ctx *)vctx;
    if (!ctx || !bo || bo->handle == 0u || bo->alloc_size == 0u) {
        return NULL;
    }
    off_t map_off = (off_t)(bo->handle << 12);
    void *ptr = mmap(NULL, (size_t)bo->alloc_size, PROT_READ | PROT_WRITE,
                     MAP_SHARED, ctx->fd, map_off);
    if (ptr == MAP_FAILED) {
        return NULL;
    }
    return ptr;
}

static void kgsl_bo_cpu_unmap(void *vctx, struct m2a_bo *bo) {
    (void)vctx;
    if (!bo || !bo->cpu_ptr || bo->alloc_size == 0u) {
        return;
    }
    (void)munmap(bo->cpu_ptr, (size_t)bo->alloc_size);
}

static void kgsl_bo_sync_cache(void *vctx, struct m2a_bo *bo,
                               uint64_t offset, uint64_t bytes, uint32_t dir) {
    struct m2a_kgsl_ctx *ctx = (struct m2a_kgsl_ctx *)vctx;
    if (!ctx || !bo || bo->handle == 0u || bytes == 0u) {
        return;
    }
    unsigned int op = 0u;
    if (dir & M2A_CACHE_CLEAN) {
        op |= M2A_KGSL_GPUMEM_CACHE_CLEAN;
    }
    if (dir & M2A_CACHE_INVALIDATE) {
        op |= M2A_KGSL_GPUMEM_CACHE_INV;
    }
    if (op == 0u) {
        return;
    }

    struct m2a_kgsl_gpuobj_sync_obj obj;
    memset(&obj, 0, sizeof(obj));
    obj.offset = offset;
    obj.length = bytes;
    obj.id = (unsigned int)bo->handle;
    obj.op = op;

    struct m2a_kgsl_gpuobj_sync sync_req;
    memset(&sync_req, 0, sizeof(sync_req));
    sync_req.objs = (__u64)(uintptr_t)&obj;
    sync_req.obj_len = (unsigned int)sizeof(obj);
    sync_req.count = 1u;

    (void)safe_ioctl(ctx->fd, M2A_IOCTL_KGSL_GPUOBJ_SYNC, &sync_req);
}

static void kgsl_bo_free(void *vctx, struct m2a_bo *bo) {
    struct m2a_kgsl_ctx *ctx = (struct m2a_kgsl_ctx *)vctx;
    if (!ctx || !bo || bo->handle == 0u) {
        return;
    }
    uint32_t id = (uint32_t)bo->handle;
    kgsl_untrack_bo(ctx, id);

    struct m2a_kgsl_gpuobj_free req;
    memset(&req, 0, sizeof(req));
    req.id = id;
    (void)safe_ioctl(ctx->fd, M2A_IOCTL_KGSL_GPUOBJ_FREE, &req);
}

static m2a_status_t kgsl_queue_create(void *vctx, uint32_t priority,
                                      uint32_t *out_qslot, uint64_t *out_qid) {
    struct m2a_kgsl_ctx *ctx = (struct m2a_kgsl_ctx *)vctx;
    if (!ctx || !out_qslot || !out_qid) {
        return M2A_ERR_INVALID_ARG;
    }

    unsigned int flags = M2A_KGSL_CONTEXT_SAVE_GMEM |
                         M2A_KGSL_CONTEXT_NO_GMEM_ALLOC |
                         M2A_KGSL_CONTEXT_PREAMBLE |
                         M2A_KGSL_CONTEXT_PER_CONTEXT_TS |
                         M2A_KGSL_CONTEXT_NO_FAULT_TOLERANCE |
                         (M2A_KGSL_CONTEXT_TYPE_VK << M2A_KGSL_CONTEXT_TYPE_SHIFT);
    if (priority > 0u) {
        uint32_t p = (priority > 15u) ? 15u : priority;
        flags |= (p << M2A_KGSL_CONTEXT_PRIORITY_SHIFT) & M2A_KGSL_CONTEXT_PRIORITY_MASK;
    }

    struct m2a_kgsl_drawctxt_create req;
    memset(&req, 0, sizeof(req));
    req.flags = flags;
    if (safe_ioctl(ctx->fd, M2A_IOCTL_KGSL_DRAWCTXT_CREATE, &req) != 0) {
        /* Retry without optional NO_FAULT_TOLERANCE / PER_CONTEXT_TS / TYPE_VK if restricted */
        memset(&req, 0, sizeof(req));
        req.flags = M2A_KGSL_CONTEXT_SAVE_GMEM |
                    M2A_KGSL_CONTEXT_NO_GMEM_ALLOC |
                    M2A_KGSL_CONTEXT_PREAMBLE;
        if (safe_ioctl(ctx->fd, M2A_IOCTL_KGSL_DRAWCTXT_CREATE, &req) != 0) {
            return M2A_ERR_IO;
        }
    }

    pthread_mutex_lock(&ctx->lock);
    uint32_t chosen = M2A_MAX_QUEUES;
    for (uint32_t i = 0u; i < M2A_MAX_QUEUES; i++) {
        if (!ctx->qslot_used[i]) {
            chosen = i;
            ctx->qslot_used[i] = true;
            ctx->qslot_ctxt[i] = req.drawctxt_id;
            break;
        }
    }
    pthread_mutex_unlock(&ctx->lock);

    if (chosen >= M2A_MAX_QUEUES) {
        struct m2a_kgsl_drawctxt_destroy dreq;
        memset(&dreq, 0, sizeof(dreq));
        dreq.drawctxt_id = req.drawctxt_id;
        (void)safe_ioctl(ctx->fd, M2A_IOCTL_KGSL_DRAWCTXT_DESTROY, &dreq);
        return M2A_ERR_NO_MEM;
    }

    *out_qslot = chosen;
    *out_qid = (uint64_t)req.drawctxt_id;
    return M2A_OK;
}

static void kgsl_queue_destroy(void *vctx, uint32_t qslot, uint64_t qid) {
    struct m2a_kgsl_ctx *ctx = (struct m2a_kgsl_ctx *)vctx;
    if (!ctx || qid == 0u) {
        return;
    }
    pthread_mutex_lock(&ctx->lock);
    if (qslot < M2A_MAX_QUEUES && ctx->qslot_used[qslot] &&
        ctx->qslot_ctxt[qslot] == (uint32_t)qid) {
        ctx->qslot_used[qslot] = false;
        ctx->qslot_ctxt[qslot] = 0u;
    }
    pthread_mutex_unlock(&ctx->lock);

    struct m2a_kgsl_drawctxt_destroy dreq;
    memset(&dreq, 0, sizeof(dreq));
    dreq.drawctxt_id = (unsigned int)qid;
    (void)safe_ioctl(ctx->fd, M2A_IOCTL_KGSL_DRAWCTXT_DESTROY, &dreq);
}

static struct kgsl_prof_slot *acquire_prof_slot(struct m2a_kgsl_ctx *ctx) {
    if (!ctx->profiling_supported) {
        return NULL;
    }
    pthread_mutex_lock(&ctx->lock);
    struct kgsl_prof_slot *slot = &ctx->prof[ctx->prof_next];
    if (slot->id == 0u) {
        pthread_mutex_unlock(&ctx->lock);
        return NULL;
    }
    ctx->prof_next = (ctx->prof_next + 1u) % KGSL_PROF_SLOTS;
    memset(slot->cpu_ptr, 0, sizeof(*slot->cpu_ptr));
    slot->in_flight = false;
    pthread_mutex_unlock(&ctx->lock);
    return slot;
}

static void kgsl_update_profiling_on_wait(struct m2a_kgsl_ctx *ctx,
                                          uint32_t ctxt_id, uint32_t ts) {
    if (!ctx->profiling_supported) {
        return;
    }
    pthread_mutex_lock(&ctx->lock);
    for (uint32_t i = 0u; i < KGSL_PROF_SLOTS; i++) {
        struct kgsl_prof_slot *s = &ctx->prof[i];
        if (s->in_flight && s->context_id == ctxt_id && s->timestamp == ts) {
            if (s->cpu_ptr) {
                uint64_t sub = (uint64_t)s->cpu_ptr->gpu_ticks_submitted;
                uint64_t ret = (uint64_t)s->cpu_ptr->gpu_ticks_retired;
                if (ret >= sub && sub != 0u) {
                    atomic_store_explicit(&ctx->last_gpu_time_ns,
                                          ticks_to_ns(ret - sub),
                                          memory_order_release);
                }
            }
            s->in_flight = false;
            break;
        }
    }
    pthread_mutex_unlock(&ctx->lock);
}

static m2a_status_t kgsl_submit(void *vctx, uint64_t qid,
                                const struct m2a_ib *ibs, uint32_t ib_count,
                                const struct m2a_sync_point *waits, uint32_t wait_count,
                                const struct m2a_sync_point *signals, uint32_t signal_count,
                                uint64_t *out_fence) {
    struct m2a_kgsl_ctx *ctx = (struct m2a_kgsl_ctx *)vctx;
    (void)waits;
    (void)wait_count;
    (void)signals;
    (void)signal_count;
    if (!ctx || qid == 0u || !out_fence) {
        return M2A_ERR_INVALID_ARG;
    }
    if (ib_count == 0u || !ibs) {
        *out_fence = 0u;
        return M2A_OK;
    }

    struct m2a_kgsl_command_object *cmds = (struct m2a_kgsl_command_object *)calloc(
        ib_count, sizeof(*cmds));
    if (!cmds) {
        return M2A_ERR_NO_MEM;
    }

    uint32_t valid_cmds = 0u;
    for (uint32_t i = 0u; i < ib_count; i++) {
        if (ibs[i].dwords == 0u) {
            continue;
        }
        uint32_t bo_id = 0u;
        uint64_t bo_off = 0u;
        if (!kgsl_find_bo_by_iova(ctx, ibs[i].iova, &bo_id, &bo_off)) {
            free(cmds);
            return M2A_ERR_BOUNDS;
        }
        cmds[valid_cmds].offset = 0u;
        cmds[valid_cmds].gpuaddr = ibs[i].iova;
        cmds[valid_cmds].size = (uint64_t)ibs[i].dwords * 4ULL;
        cmds[valid_cmds].flags = M2A_KGSL_CMDLIST_IB;
        cmds[valid_cmds].id = bo_id;
        valid_cmds++;
    }

    if (valid_cmds == 0u) {
        free(cmds);
        *out_fence = 0u;
        return M2A_OK;
    }

    struct kgsl_prof_slot *pslot = acquire_prof_slot(ctx);
    struct m2a_kgsl_command_object prof_obj;
    memset(&prof_obj, 0, sizeof(prof_obj));

    struct m2a_kgsl_gpu_command req;
    memset(&req, 0, sizeof(req));
    req.flags = M2A_KGSL_CMDBATCH_SUBMIT_IB_LIST;
    req.cmdlist = (__u64)(uintptr_t)cmds;
    req.cmdsize = (unsigned int)sizeof(cmds[0]);
    req.numcmds = valid_cmds;
    req.context_id = (unsigned int)qid;

    if (pslot) {
        prof_obj.offset = 0u;
        prof_obj.gpuaddr = pslot->gpuaddr;
        prof_obj.size = sizeof(struct m2a_kgsl_cmdbatch_profiling_buffer);
        prof_obj.flags = M2A_KGSL_OBJLIST_MEMOBJ | M2A_KGSL_OBJLIST_PROFILE;
        prof_obj.id = pslot->id;
        req.flags |= M2A_KGSL_CMDBATCH_PROFILING;
        req.objlist = (__u64)(uintptr_t)&prof_obj;
        req.objsize = (unsigned int)sizeof(prof_obj);
        req.numobjs = 1u;
    }

    int ret = safe_ioctl(ctx->fd, M2A_IOCTL_KGSL_GPU_COMMAND, &req);
    if (ret != 0 && pslot) {
        /* Fallback without profiling if kernel rejects KGSL_CMDBATCH_PROFILING */
        req.flags = M2A_KGSL_CMDBATCH_SUBMIT_IB_LIST;
        req.objlist = 0u;
        req.objsize = 0u;
        req.numobjs = 0u;
        pslot = NULL;
        ret = safe_ioctl(ctx->fd, M2A_IOCTL_KGSL_GPU_COMMAND, &req);
    }

    free(cmds);
    if (ret != 0) {
        static uint32_t s_submit_log = 0u;
        const char *dbg = getenv("M2A_KGSL_DEBUG");
        if ((dbg && dbg[0]) || s_submit_log < 5u) {
            s_submit_log++;
            fprintf(stderr, "M2A KGSL submit fault: errno=%d (%s) qid=%llu\n",
                    errno, strerror(errno), (unsigned long long)qid);
        }
        return M2A_ERR_GPU_FAULT;
    }

    if (pslot) {
        pthread_mutex_lock(&ctx->lock);
        pslot->context_id = (uint32_t)qid;
        pslot->timestamp = req.timestamp;
        pslot->in_flight = true;
        pthread_mutex_unlock(&ctx->lock);
    }

    *out_fence = (uint64_t)req.timestamp;
    return M2A_OK;
}

static m2a_status_t kgsl_wait_fence(void *vctx, uint64_t qid, uint64_t fence, uint64_t timeout_ns) {
    struct m2a_kgsl_ctx *ctx = (struct m2a_kgsl_ctx *)vctx;
    if (!ctx || qid == 0u) {
        return M2A_ERR_INVALID_ARG;
    }
    if (fence == 0u) {
        return M2A_OK;
    }

    unsigned int timeout_ms = 0u;
    if (timeout_ns >= (uint64_t)INT64_MAX) {
        timeout_ms = UINT32_MAX;
    } else {
        uint64_t ms = timeout_ns / 1000000ULL;
        timeout_ms = (ms >= (uint64_t)UINT32_MAX) ? UINT32_MAX : (unsigned int)ms;
    }

    struct m2a_kgsl_device_waittimestamp_ctxtid wait_req;
    memset(&wait_req, 0, sizeof(wait_req));
    wait_req.context_id = (unsigned int)qid;
    wait_req.timestamp = (unsigned int)fence;
    wait_req.timeout = timeout_ms;

    struct timespec start_ts;
    clock_gettime(CLOCK_MONOTONIC, &start_ts);

    for (;;) {
        int ret = ioctl(ctx->fd, M2A_IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID, &wait_req);
        if (ret == 0) {
            kgsl_update_profiling_on_wait(ctx, (uint32_t)qid, (uint32_t)fence);
            return M2A_OK;
        }
        if (errno == EINTR || errno == EAGAIN) {
            if (timeout_ms == UINT32_MAX) {
                continue;
            }
            struct timespec now_ts;
            clock_gettime(CLOCK_MONOTONIC, &now_ts);
            uint64_t elapsed_ms = (uint64_t)(now_ts.tv_sec - start_ts.tv_sec) * 1000ULL;
            if (now_ts.tv_nsec >= start_ts.tv_nsec) {
                elapsed_ms += (uint64_t)(now_ts.tv_nsec - start_ts.tv_nsec) / 1000000ULL;
            } else {
                elapsed_ms -= 1000ULL;
                elapsed_ms += (uint64_t)(1000000000L + now_ts.tv_nsec - start_ts.tv_nsec) / 1000000ULL;
            }
            if (elapsed_ms >= (uint64_t)timeout_ms) {
                return M2A_ERR_TIMEOUT;
            }
            wait_req.timeout = timeout_ms - (unsigned int)elapsed_ms;
            continue;
        }
        if (errno == ETIMEDOUT) {
            return M2A_ERR_TIMEOUT;
        }
        static uint32_t s_wait_log = 0u;
        const char *dbg = getenv("M2A_KGSL_DEBUG");
        if ((dbg && dbg[0]) || s_wait_log < 5u) {
            s_wait_log++;
            fprintf(stderr, "M2A KGSL wait fault: errno=%d (%s) qid=%llu fence=%llu\n",
                    errno, strerror(errno), (unsigned long long)qid, (unsigned long long)fence);
        }
        return M2A_ERR_GPU_FAULT;
    }
}

static uint64_t kgsl_read_timestamp(void *vctx) {
    struct m2a_kgsl_ctx *ctx = (struct m2a_kgsl_ctx *)vctx;
    if (!ctx) {
        return 0u;
    }
    struct m2a_kgsl_perfcounter_read_group grp;
    memset(&grp, 0, sizeof(grp));
    grp.groupid = M2A_KGSL_PERFCOUNTER_GROUP_ALWAYSON;
    grp.countable = 0u;
    grp.value = 0u;

    struct m2a_kgsl_perfcounter_read req;
    memset(&req, 0, sizeof(req));
    req.reads = &grp;
    req.count = 1u;

    if (safe_ioctl(ctx->fd, M2A_IOCTL_KGSL_PERFCOUNTER_READ, &req) == 0) {
        return ticks_to_ns((uint64_t)grp.value);
    }

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void kgsl_set_priority(void *vctx, uint32_t fg, uint32_t bg) {
    (void)vctx;
    (void)fg;
    (void)bg;
}

static void kgsl_send_note(void *vctx, uint32_t kind, const uint32_t *words, uint32_t count) {
    (void)vctx;
    (void)kind;
    (void)words;
    (void)count;
}

static const struct m2a_transport_ops g_kgsl_transport_ops = {
    .query_caps     = kgsl_query_caps,
    .bo_alloc       = kgsl_bo_alloc,
    .bo_vma_map     = NULL,
    .bo_vma_unmap   = NULL,
    .bo_import_host = NULL,
    .bo_cpu_map     = kgsl_bo_cpu_map,
    .bo_cpu_unmap   = kgsl_bo_cpu_unmap,
    .bo_sync_cache  = kgsl_bo_sync_cache,
    .bo_free        = kgsl_bo_free,
    .queue_create   = kgsl_queue_create,
    .queue_destroy  = kgsl_queue_destroy,
    .submit         = kgsl_submit,
    .wait_fence     = kgsl_wait_fence,
    .read_timestamp = kgsl_read_timestamp,
    .set_priority   = kgsl_set_priority,
    .send_note      = kgsl_send_note,
};

static void init_profiling_pool(struct m2a_kgsl_ctx *ctx) {
    if (!ctx->cfg.enable_profiling) {
        return;
    }
    for (uint32_t i = 0u; i < KGSL_PROF_SLOTS; i++) {
        struct m2a_bo bo;
        if (kgsl_bo_alloc(ctx, sizeof(struct m2a_kgsl_cmdbatch_profiling_buffer),
                          M2A_BO_CPU_WC | M2A_BO_GPU_READ_WRITE, &bo) != M2A_OK) {
            return;
        }
        void *ptr = kgsl_bo_cpu_map(ctx, &bo);
        if (!ptr) {
            kgsl_bo_free(ctx, &bo);
            return;
        }
        ctx->prof[i].id = (uint32_t)bo.handle;
        ctx->prof[i].gpuaddr = bo.iova;
        ctx->prof[i].size = bo.alloc_size;
        ctx->prof[i].cpu_ptr = (struct m2a_kgsl_cmdbatch_profiling_buffer *)ptr;
    }
    ctx->profiling_supported = true;
}

static void destroy_profiling_pool(struct m2a_kgsl_ctx *ctx) {
    for (uint32_t i = 0u; i < KGSL_PROF_SLOTS; i++) {
        if (ctx->prof[i].cpu_ptr && ctx->prof[i].size > 0u) {
            (void)munmap(ctx->prof[i].cpu_ptr, (size_t)ctx->prof[i].size);
            ctx->prof[i].cpu_ptr = NULL;
        }
        if (ctx->prof[i].id != 0u) {
            kgsl_untrack_bo(ctx, ctx->prof[i].id);
            struct m2a_kgsl_gpuobj_free req;
            memset(&req, 0, sizeof(req));
            req.id = ctx->prof[i].id;
            (void)safe_ioctl(ctx->fd, M2A_IOCTL_KGSL_GPUOBJ_FREE, &req);
            ctx->prof[i].id = 0u;
        }
    }
}

m2a_status_t m2a_android_kgsl_create(const struct m2a_android_kgsl_config *cfg,
                                     const struct m2a_transport_ops **out_ops,
                                     void **out_ctx) {
    if (!out_ops || !out_ctx) {
        return M2A_ERR_INVALID_ARG;
    }

    struct m2a_kgsl_ctx *ctx = (struct m2a_kgsl_ctx *)calloc(1u, sizeof(*ctx));
    if (!ctx) {
        return M2A_ERR_NO_MEM;
    }
    ctx->fd = -1;
    if (cfg) {
        ctx->cfg = *cfg;
    } else {
        ctx->cfg.enable_profiling = true;
    }
    atomic_init(&ctx->last_gpu_time_ns, 0u);

    if (pthread_mutex_init(&ctx->lock, NULL) != 0) {
        free(ctx);
        return M2A_ERR_NO_MEM;
    }

    const char *path = (ctx->cfg.device_path && ctx->cfg.device_path[0] != '\0')
                           ? ctx->cfg.device_path
                           : KGSL_DEFAULT_DEVICE_PATH;
    ctx->fd = open(path, O_RDWR | O_CLOEXEC);
    if (ctx->fd < 0) {
        pthread_mutex_destroy(&ctx->lock);
        free(ctx);
        return M2A_ERR_IO;
    }

    m2a_status_t st = kgsl_probe_caps(ctx);
    if (st != M2A_OK) {
        close(ctx->fd);
        pthread_mutex_destroy(&ctx->lock);
        free(ctx);
        return st;
    }

    init_profiling_pool(ctx);

    *out_ops = &g_kgsl_transport_ops;
    *out_ctx = ctx;
    return M2A_OK;
}

void m2a_android_kgsl_destroy(void *vctx) {
    struct m2a_kgsl_ctx *ctx = (struct m2a_kgsl_ctx *)vctx;
    if (!ctx) {
        return;
    }
    destroy_profiling_pool(ctx);
    if (ctx->fd >= 0) {
        close(ctx->fd);
        ctx->fd = -1;
    }
    pthread_mutex_destroy(&ctx->lock);
    free(ctx);
}

uint64_t m2a_android_kgsl_last_gpu_time_ns(void *vctx) {
    struct m2a_kgsl_ctx *ctx = (struct m2a_kgsl_ctx *)vctx;
    if (!ctx) {
        return 0u;
    }
    return atomic_load_explicit(&ctx->last_gpu_time_ns, memory_order_acquire);
}
