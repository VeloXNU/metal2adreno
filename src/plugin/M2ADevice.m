#include "M2APlugin.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/vm_map.h>
#endif

#define M2A_SIDE_TABLE_MAX 64u

struct m2a_side_table_entry {
    uintptr_t                       obj_key;
    struct m2a_plugin_device_state *state;
};

static pthread_mutex_t             g_side_lock = PTHREAD_MUTEX_INITIALIZER;
static struct m2a_side_table_entry g_side_entries[M2A_SIDE_TABLE_MAX];
static atomic_uint_fast64_t        g_trace_id_gen = 1u;
static atomic_uint_fast64_t        g_m2a_diag_mask = 0u;
static atomic_uintptr_t            g_m2a_last_core_dev = 0u;
static atomic_uintptr_t            g_fast_dev_key = 0u;
static atomic_uintptr_t            g_fast_dev_state = 0u;
static pthread_once_t              g_single_sample_once = PTHREAD_ONCE_INIT;
static BOOL                        g_single_sample_enabled = YES;
static pthread_once_t              g_reg_once = PTHREAD_ONCE_INIT;
static Class                       g_m2a_device_class = Nil;

#define M2A_DIAG_DEDUP_SLOTS 128u
#define M2A_DIAG_MAX_LOGS    64u
static atomic_uint_fast64_t        g_diag_seen_keys[M2A_DIAG_DEDUP_SLOTS];
static atomic_uint_fast32_t        g_diag_emitted = 0u;
static _Thread_local int           g_in_diag_log = 0;

uint64_t m2a_plugin_next_trace_id(void) {
    return (uint64_t)atomic_fetch_add_explicit(&g_trace_id_gen, 1u, memory_order_relaxed);
}

static uint64_t m2a_fnv1a_step(uint64_t h, const char *s) {
    if (!s) {
        return h;
    }
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        h ^= (uint64_t)(*p);
        h *= 1099511628211ULL;
    }
    return h;
}

static int m2a_plugin_claim_diag_slot(const char *kind, const char *a, const char *b) {
    uint64_t h = 14695981039346656037ULL;
    h = m2a_fnv1a_step(h, kind);
    h = m2a_fnv1a_step(h, ":");
    h = m2a_fnv1a_step(h, a);
    h = m2a_fnv1a_step(h, ":");
    h = m2a_fnv1a_step(h, b);
    if (h == 0ULL) {
        h = 1ULL;
    }
    for (uint32_t probe = 0u; probe < M2A_DIAG_DEDUP_SLOTS; probe++) {
        uint32_t idx = (uint32_t)((h + probe) & (M2A_DIAG_DEDUP_SLOTS - 1u));
        uint64_t expected = 0ULL;
        uint64_t cur = atomic_load_explicit(&g_diag_seen_keys[idx], memory_order_acquire);
        if (cur == h) {
            return 0;
        }
        if (cur == 0ULL) {
            if (atomic_load_explicit(&g_diag_emitted, memory_order_relaxed) >= M2A_DIAG_MAX_LOGS) {
                return 0;
            }
            if (atomic_compare_exchange_strong_explicit(
                    &g_diag_seen_keys[idx], &expected, h,
                    memory_order_acq_rel, memory_order_acquire)) {
                uint32_t seq = atomic_fetch_add_explicit(&g_diag_emitted, 1u, memory_order_relaxed);
                return (seq < M2A_DIAG_MAX_LOGS) ? 1 : 0;
            }
            if (expected == h) {
                return 0;
            }
        }
    }
    return 0;
}

static void m2a_plugin_emit_diag_line(id obj, const char *line) {
    if (!line || g_in_diag_log) {
        return;
    }
    g_in_diag_log = 1;
    struct m2a_device *core = NULL;
    if (obj) {
        struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(obj);
        core = st ? st->core_dev : NULL;
    }
    if (!core) {
        core = (struct m2a_device *)atomic_load_explicit(&g_m2a_last_core_dev, memory_order_relaxed);
    }
    if (core) {
        m2a_device_send_log_note(core, line);
    } else {
        fprintf(stderr, "%s\n", line);
    }
    g_in_diag_log = 0;
}

static void m2a_plugin_log_missing_sel(id obj, SEL sel) {
    if (g_in_diag_log) {
        return;
    }
    Class cls = obj ? object_getClass(obj) : Nil;
    const char *cname = cls ? class_getName(cls) : "nil";
    const char *sname = sel ? sel_getName(sel) : "nil";
    if (!m2a_plugin_claim_diag_slot("MISS", cname, sname)) {
        return;
    }
    char line[192];
    snprintf(line, sizeof(line), "M2A_MISS pid=%d cls=%.48s sel=%.96s",
             (int)getpid(), cname, sname);
    m2a_plugin_emit_diag_line(obj, line);
}

static void m2a_plugin_log_api_fail(id obj, const char *api, long code) {
    if (g_in_diag_log) {
        return;
    }
    const char *tag = api ? api : "unknown";
    char code_buf[32];
    snprintf(code_buf, sizeof(code_buf), "%ld", code);
    if (!m2a_plugin_claim_diag_slot("FAIL", tag, code_buf)) {
        return;
    }
    char line[192];
    snprintf(line, sizeof(line), "M2A_FAIL pid=%d api=%.48s code=%ld",
             (int)getpid(), tag, code);
    m2a_plugin_emit_diag_line(obj, line);
}

void m2a_plugin_diag_hit(id<MTLDevice> dev, uint32_t bit, const char *tag, uint64_t a, uint64_t b) {
    if (bit >= 64u) {
        return;
    }
    uint64_t mask = 1ULL << bit;
    uint64_t prev = (uint64_t)atomic_fetch_or_explicit(&g_m2a_diag_mask, mask, memory_order_relaxed);
    if ((prev & mask) != 0ULL) {
        return;
    }
    char line[192];
    snprintf(line, sizeof(line), "M2A_DIAG_HIT pid=%d tag=%s a=0x%llx b=0x%llx",
             (int)getpid(), tag ? tag : "unknown",
             (unsigned long long)a, (unsigned long long)b);
    m2a_plugin_emit_diag_line((id)dev, line);
}

void m2a_plugin_diag_compile_fail(id<MTLDevice> dev, const char *fn_name, int64_t code, uint64_t lib_bytes) {
    const char *tag = (fn_name && fn_name[0] != '\0') ? fn_name : "COMPILE_FAILED";
    char code_buf[32];
    snprintf(code_buf, sizeof(code_buf), "%lld", (long long)code);
    if (!m2a_plugin_claim_diag_slot("CF", tag, code_buf)) {
        return;
    }
    char line[192];
    snprintf(line, sizeof(line), "M2A_DIAG_HIT pid=%d tag=%.48s a=0x%llx b=0x%llx",
             (int)getpid(), tag,
             (unsigned long long)(uint64_t)code, (unsigned long long)lib_bytes);
    m2a_plugin_emit_diag_line((id)dev, line);
}

void m2a_plugin_diag_note(id<MTLDevice> dev, const char *kind, const char *key_a,
                          const char *key_b, const char *line) {
    if (!line || g_in_diag_log) {
        return;
    }
    if (!m2a_plugin_claim_diag_slot(kind ? kind : "NT", key_a ? key_a : "", key_b ? key_b : "")) {
        return;
    }
    m2a_plugin_emit_diag_line((id)dev, line);
}

bool m2a_plugin_copy_mirror_range(struct m2a_bo *bo, const void *extPtr, uint64_t totalLen,
                                  uint64_t offset, uint64_t bytes) {
    if (!bo || !extPtr || totalLen == 0ULL || offset >= totalLen || bytes == 0ULL) {
        return false;
    }
    uint64_t avail = totalLen - offset;
    uint64_t len = (bytes < avail) ? bytes : avail;
    if (offset >= bo->logical_size) {
        return false;
    }
    uint64_t boAvail = bo->logical_size - offset;
    if (len > boAvail) {
        len = boAvail;
    }
    if (len == 0ULL) {
        return false;
    }
    void *dst = m2a_bo_cpu_map(bo);
    if (!dst) {
        return false;
    }
#ifdef __APPLE__
    vm_size_t outSize = 0u;
    kern_return_t kr = vm_read_overwrite(mach_task_self(),
                                         (vm_address_t)((uintptr_t)extPtr + (uintptr_t)offset),
                                         (vm_size_t)len,
                                         (vm_address_t)((uintptr_t)dst + (uintptr_t)offset),
                                         &outSize);
    if (kr != KERN_SUCCESS || outSize == 0u) {
        return false;
    }
    m2a_bo_sync_cache(bo, offset, (uint64_t)outSize, M2A_CACHE_CLEAN);
#else
    memcpy((uint8_t *)dst + offset, (const uint8_t *)extPtr + offset, (size_t)len);
    m2a_bo_sync_cache(bo, offset, len, M2A_CACHE_CLEAN);
#endif
    return true;
}

void m2a_plugin_register_mirrored_buffer(id<MTLDevice> dev, M2ABuffer *buf,
                                         void *extPtr, struct m2a_bo *bo, uint64_t bytes) {
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(dev);
    if (!st || !buf || !extPtr || !bo || bytes == 0ULL) {
        return;
    }
    uintptr_t key = (uintptr_t)buf;
    pthread_mutex_lock(&st->mirror_lock);
    for (uint32_t i = 0u; i < st->mirrored_count; i++) {
        if (st->mirrored_bufs[i].buf_key == key) {
            st->mirrored_bufs[i].ext_ptr = extPtr;
            st->mirrored_bufs[i].bo = bo;
            st->mirrored_bufs[i].bytes = bytes;
            pthread_mutex_unlock(&st->mirror_lock);
            return;
        }
    }
    if (st->mirrored_count == st->mirrored_cap) {
        uint32_t newCap = (st->mirrored_cap > 0u) ? (st->mirrored_cap * 2u) : 32u;
        struct m2a_mirrored_buf_entry *grown =
            (struct m2a_mirrored_buf_entry *)realloc(st->mirrored_bufs,
                                                     (size_t)newCap * sizeof(*grown));
        if (!grown) {
            pthread_mutex_unlock(&st->mirror_lock);
            return;
        }
        st->mirrored_bufs = grown;
        st->mirrored_cap = newCap;
    }
    st->mirrored_bufs[st->mirrored_count++] = (struct m2a_mirrored_buf_entry){
        .buf_key = key,
        .ext_ptr = extPtr,
        .bo = bo,
        .bytes = bytes,
    };
    atomic_store_explicit(&st->mirrored_count_atomic, st->mirrored_count, memory_order_release);
    pthread_mutex_unlock(&st->mirror_lock);
    atomic_fetch_add_explicit(&st->mirrored_created, 1u, memory_order_relaxed);
}

void m2a_plugin_unregister_mirrored_buffer(id<MTLDevice> dev, M2ABuffer *buf) {
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(dev);
    if (!st || !buf) {
        return;
    }
    uintptr_t key = (uintptr_t)buf;
    pthread_mutex_lock(&st->mirror_lock);
    for (uint32_t i = 0u; i < st->mirrored_count; i++) {
        if (st->mirrored_bufs[i].buf_key == key) {
            st->mirrored_bufs[i] = st->mirrored_bufs[--st->mirrored_count];
            break;
        }
    }
    atomic_store_explicit(&st->mirrored_count_atomic, st->mirrored_count, memory_order_release);
    pthread_mutex_unlock(&st->mirror_lock);
}

void m2a_plugin_sync_mirrored_buffers(id<MTLDevice> dev) {
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(dev);
    if (!st || atomic_load_explicit(&st->mirrored_count_atomic, memory_order_acquire) == 0u) {
        return;
    }
    pthread_mutex_lock(&st->mirror_lock);
    uint32_t i = 0u;
    while (i < st->mirrored_count) {
        const struct m2a_mirrored_buf_entry *e = &st->mirrored_bufs[i];
        if (!m2a_plugin_copy_mirror_range(e->bo, e->ext_ptr, e->bytes, 0ULL, e->bytes)) {
            st->mirrored_bufs[i] = st->mirrored_bufs[--st->mirrored_count];
            continue;
        }
        i++;
    }
    atomic_store_explicit(&st->mirrored_count_atomic, st->mirrored_count, memory_order_release);
    pthread_mutex_unlock(&st->mirror_lock);
}

#define M2A_IOSURF_CACHE_MAX_ENTRIES 128u
#define M2A_IOSURF_CACHE_MAX_BYTES   (256ULL * 1024ULL * 1024ULL)

static void *m2a_iosurf_read_base(IOSurfaceRef surf) {
    if (!surf) {
        return NULL;
    }
    void *base = IOSurfaceGetBaseAddress(surf);
    if (!base) {
        (void)IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
        base = IOSurfaceGetBaseAddress(surf);
        (void)IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
    }
    return base;
}

static void m2a_iosurf_release_entries(struct m2a_iosurface_cache_entry *entries, uint32_t count) {
    if (!entries) {
        return;
    }
    for (uint32_t i = 0u; i < count; i++) {
        if (entries[i].bo) {
            m2a_bo_release(entries[i].bo);
            entries[i].bo = NULL;
        }
        if (entries[i].retained_surface) {
            CFRelease((CFTypeRef)entries[i].retained_surface);
            entries[i].retained_surface = NULL;
        }
    }
    free(entries);
}

static bool m2a_iosurf_append_evicted(struct m2a_iosurface_cache_entry **list,
                                      uint32_t *count,
                                      uint32_t *cap,
                                      const struct m2a_iosurface_cache_entry *entry) {
    if (*count == *cap) {
        uint32_t nextCap = (*cap > 0u) ? (*cap * 2u) : 16u;
        struct m2a_iosurface_cache_entry *grown =
            (struct m2a_iosurface_cache_entry *)realloc(*list, (size_t)nextCap * sizeof(*grown));
        if (!grown) {
            return false;
        }
        *list = grown;
        *cap = nextCap;
    }
    (*list)[(*count)++] = *entry;
    return true;
}

static bool m2a_iosurf_entry_is_dead(const struct m2a_iosurface_cache_entry *e) {
    if (!e || !e->retained_surface) {
        return true;
    }
#ifdef __APPLE__
    /* Cache holds 1 retain + ios_tracked_bo holds 1 retain; <= 2 means caller/CA dropped it. */
    return CFGetRetainCount((CFTypeRef)e->retained_surface) <= 2;
#else
    return false;
#endif
}

static void m2a_iosurf_trim_state(struct m2a_plugin_device_state *st, bool dropAll) {
    if (!st) {
        return;
    }
    struct m2a_iosurface_cache_entry *evicted = NULL;
    uint32_t evCount = 0u;
    uint32_t evCap = 0u;

    pthread_mutex_lock(&st->surface_cache_lock);
    if (dropAll) {
        evicted = st->surface_cache;
        evCount = st->surface_cache_count;
        st->surface_cache = NULL;
        st->surface_cache_count = 0u;
        st->surface_cache_cap = 0u;
        st->surface_cache_bytes = 0ULL;
    } else {
        uint32_t i = 0u;
        while (i < st->surface_cache_count) {
            if (m2a_iosurf_entry_is_dead(&st->surface_cache[i]) &&
                m2a_iosurf_append_evicted(&evicted, &evCount, &evCap, &st->surface_cache[i])) {
                st->surface_cache_bytes -= st->surface_cache[i].alloc_bytes;
                st->surface_cache[i] = st->surface_cache[--st->surface_cache_count];
                continue;
            }
            i++;
        }
    }
    pthread_mutex_unlock(&st->surface_cache_lock);

    m2a_iosurf_release_entries(evicted, evCount);
}

void m2a_plugin_trim_iosurface_cache(id<MTLDevice> dev, bool dropAll) {
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(dev);
    m2a_iosurf_trim_state(st, dropAll);
}

m2a_status_t m2a_plugin_import_iosurface_cached(id<MTLDevice> dev, IOSurfaceRef surf,
                                                BOOL needsWrite, struct m2a_bo **outBO) {
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(dev);
    if (!st || !st->core_dev || !surf || !outBO) {
        return M2A_ERR_INVALID_ARG;
    }
    *outBO = NULL;

    uint32_t sid = IOSurfaceGetID(surf);
    uint64_t allocBytes = (uint64_t)IOSurfaceGetAllocSize(surf);
    void *base = m2a_iosurf_read_base(surf);
    uintptr_t baseAddr = (uintptr_t)base;
    bool reqWrite = (needsWrite != NO);
    bool cacheable = (sid != 0u && base != NULL && allocBytes > 0ULL &&
                      allocBytes <= M2A_IOSURF_CACHE_MAX_BYTES);

    struct m2a_iosurface_cache_entry *evicted = NULL;
    uint32_t evCount = 0u;
    uint32_t evCap = 0u;

    if (cacheable) {
        pthread_mutex_lock(&st->surface_cache_lock);
        for (uint32_t i = 0u; i < st->surface_cache_count; i++) {
            struct m2a_iosurface_cache_entry *e = &st->surface_cache[i];
            if (e->surface_id == sid && e->base_addr == baseAddr && e->alloc_bytes == allocBytes) {
                if (e->writable || !reqWrite) {
                    e->last_used = ++st->surface_cache_tick;
                    *outBO = m2a_bo_retain(e->bo);
                    atomic_fetch_add_explicit(&st->surface_cache_hits, 1u, memory_order_relaxed);
                    pthread_mutex_unlock(&st->surface_cache_lock);
                    return M2A_OK;
                }
                /* Existing RO import needs RW upgrade: unlink and release outside lock first. */
                if (m2a_iosurf_append_evicted(&evicted, &evCount, &evCap, e)) {
                    st->surface_cache_bytes -= e->alloc_bytes;
                    st->surface_cache[i] = st->surface_cache[--st->surface_cache_count];
                }
                break;
            }
        }
        pthread_mutex_unlock(&st->surface_cache_lock);
    }

    bool upgradedFromRO = (evCount > 0u);
    if (upgradedFromRO) {
        m2a_iosurf_release_entries(evicted, evCount);
        evicted = NULL;
        evCount = 0u;
        evCap = 0u;
        (void)m2a_bo_pool_drain_deferred(st->core_dev, true);
    }

    atomic_fetch_add_explicit(&st->surface_cache_misses, 1u, memory_order_relaxed);

    bool actualWritable = reqWrite;
    uint32_t iosFlags =
        (reqWrite ? M2A_BO_GPU_READ_WRITE : M2A_BO_GPU_READ_ONLY) | M2A_BO_CPU_CACHED;
    uint64_t impBytes = allocBytes;
    struct m2a_bo *bo = NULL;
    m2a_status_t impSt = m2a_ios_import_iosurface(st->core_dev, sid, (void *)surf,
                                                  0u, impBytes, iosFlags, &bo);
    if (impSt == M2A_ERR_IO) {
        /* Fallback when an existing aliasClass or unretired RO mapping collides in NativeAdrenoVm. */
        (void)m2a_bo_pool_drain_deferred(st->core_dev, reqWrite);
        actualWritable = true;
        bo = NULL;
        impSt = m2a_ios_import_iosurface(st->core_dev, sid, (void *)surf,
                                         0u, impBytes,
                                         M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, &bo);
    }
    if (impSt != M2A_OK || !bo) {
        if (bo) {
            m2a_bo_release(bo);
        }
        return (impSt != M2A_OK) ? impSt : M2A_ERR_NO_MEM;
    }

    if (cacheable) {
        struct m2a_bo *retainedBO = m2a_bo_retain(bo);
        void *retainedSurf = (void *)CFRetain(surf);

        pthread_mutex_lock(&st->surface_cache_lock);
        bool inserted = true;
        /* Avoid duplicate entry if another thread raced on the same key while unlocked. */
        for (uint32_t i = 0u; i < st->surface_cache_count; i++) {
            struct m2a_iosurface_cache_entry *e = &st->surface_cache[i];
            if (e->surface_id == sid && e->base_addr == baseAddr && e->alloc_bytes == allocBytes) {
                if (e->writable || !actualWritable) {
                    inserted = false;
                } else if (m2a_iosurf_append_evicted(&evicted, &evCount, &evCap, e)) {
                    st->surface_cache_bytes -= e->alloc_bytes;
                    st->surface_cache[i] = st->surface_cache[--st->surface_cache_count];
                }
                break;
            }
        }
        if (inserted) {
            if (st->surface_cache_count == st->surface_cache_cap) {
                uint32_t newCap = (st->surface_cache_cap > 0u) ? (st->surface_cache_cap * 2u) : 64u;
                struct m2a_iosurface_cache_entry *grown =
                    (struct m2a_iosurface_cache_entry *)realloc(st->surface_cache,
                                                                 (size_t)newCap * sizeof(*grown));
                if (grown) {
                    st->surface_cache = grown;
                    st->surface_cache_cap = newCap;
                } else {
                    inserted = false;
                }
            }
        }
        if (inserted) {
            st->surface_cache[st->surface_cache_count++] = (struct m2a_iosurface_cache_entry){
                .surface_id = sid,
                .base_addr = baseAddr,
                .alloc_bytes = allocBytes,
                .writable = actualWritable,
                .bo = retainedBO,
                .retained_surface = retainedSurf,
                .last_used = ++st->surface_cache_tick,
            };
            st->surface_cache_bytes += allocBytes;

            if (st->surface_cache_count > M2A_IOSURF_CACHE_MAX_ENTRIES ||
                st->surface_cache_bytes > M2A_IOSURF_CACHE_MAX_BYTES) {
                uint32_t idx = 0u;
                while (idx < st->surface_cache_count) {
                    if (m2a_iosurf_entry_is_dead(&st->surface_cache[idx]) &&
                        m2a_iosurf_append_evicted(&evicted, &evCount, &evCap,
                                                  &st->surface_cache[idx])) {
                        st->surface_cache_bytes -= st->surface_cache[idx].alloc_bytes;
                        st->surface_cache[idx] = st->surface_cache[--st->surface_cache_count];
                        continue;
                    }
                    idx++;
                }
            }
            while ((st->surface_cache_count > M2A_IOSURF_CACHE_MAX_ENTRIES ||
                    st->surface_cache_bytes > M2A_IOSURF_CACHE_MAX_BYTES) &&
                   st->surface_cache_count > 1u) {
                uint32_t lruIdx = 0u;
                uint64_t minTick = st->surface_cache[0].last_used;
                for (uint32_t k = 1u; k < st->surface_cache_count; k++) {
                    if (st->surface_cache[k].last_used < minTick) {
                        minTick = st->surface_cache[k].last_used;
                        lruIdx = k;
                    }
                }
                if (m2a_iosurf_append_evicted(&evicted, &evCount, &evCap,
                                              &st->surface_cache[lruIdx])) {
                    st->surface_cache_bytes -= st->surface_cache[lruIdx].alloc_bytes;
                    st->surface_cache[lruIdx] = st->surface_cache[--st->surface_cache_count];
                } else {
                    break;
                }
            }
        } else {
            struct m2a_iosurface_cache_entry dup = {
                .bo = retainedBO,
                .retained_surface = retainedSurf,
            };
            if (!m2a_iosurf_append_evicted(&evicted, &evCount, &evCap, &dup)) {
                m2a_bo_release(retainedBO);
                CFRelease((CFTypeRef)retainedSurf);
            }
        }
        pthread_mutex_unlock(&st->surface_cache_lock);

        m2a_iosurf_release_entries(evicted, evCount);
    }

    *outBO = bo;
    return M2A_OK;
}

void m2a_plugin_maybe_log_perf(id<MTLDevice> dev) {
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(dev);
    if (!st) {
        return;
    }
#ifdef M2A_ENABLE_COMPILER
    uint32_t comp = (uint32_t)atomic_load_explicit(&st->compile_calls, memory_order_relaxed);
    uint32_t hits = (uint32_t)atomic_load_explicit(&st->compile_hits, memory_order_relaxed);
    uint64_t total_us = (uint64_t)atomic_load_explicit(&st->compile_total_us, memory_order_relaxed);
    uint64_t fc_us = (uint64_t)atomic_load_explicit(&st->fc_extract_us, memory_order_relaxed);
    uint64_t max_us = (uint64_t)atomic_load_explicit(&st->compile_max_us, memory_order_relaxed);
#else
    uint32_t comp = 0u;
    uint32_t hits = 0u;
    uint64_t total_us = 0ULL;
    uint64_t fc_us = 0ULL;
    uint64_t max_us = 0ULL;
#endif
    uint32_t mir = (uint32_t)atomic_load_explicit(&st->mirrored_created, memory_order_relaxed);
    if (comp == 0u && hits == 0u && mir == 0u) {
        return;
    }
    uint64_t ms = total_us / 1000ULL;
    uint64_t fc_ms = fc_us / 1000ULL;
    uint64_t max_ms = max_us / 1000ULL;
    uint32_t target = 1u;
    static const uint64_t thresholds_ms[7] = { 100ULL, 500ULL, 2000ULL, 5000ULL, 15000ULL, 30000ULL, 60000ULL };
    for (uint32_t i = 0u; i < 7u; i++) {
        if (ms >= thresholds_ms[i]) {
            target = i + 2u;
        }
    }
    uint32_t cur = (uint32_t)atomic_load_explicit(&st->perf_log_stage, memory_order_relaxed);
    while (target > cur) {
        uint_fast32_t expected = (uint_fast32_t)cur;
        if (atomic_compare_exchange_weak_explicit(&st->perf_log_stage, &expected,
                                                  (uint_fast32_t)target,
                                                  memory_order_acq_rel, memory_order_relaxed)) {
            char max_fn[48];
            max_fn[0] = '-';
            max_fn[1] = '\0';
#ifdef M2A_ENABLE_COMPILER
            pthread_mutex_lock(&st->perf_lock);
            if (st->compile_max_name[0] != '\0') {
                snprintf(max_fn, sizeof(max_fn), "%s", st->compile_max_name);
            }
            max_us = (uint64_t)atomic_load_explicit(&st->compile_max_us, memory_order_relaxed);
            pthread_mutex_unlock(&st->perf_lock);
            max_ms = max_us / 1000ULL;
#endif
            char line[256];
            snprintf(line, sizeof(line),
                     "M2A_PERF pid=%d comp=%u hits=%u ms=%llu fc_ms=%llu max_ms=%llu max_fn=%s mir=%u",
                     (int)getpid(), comp, hits, (unsigned long long)ms,
                     (unsigned long long)fc_ms, (unsigned long long)max_ms,
                     max_fn, mir);
            m2a_plugin_emit_diag_line((id)dev, line);
            break;
        }
        cur = (uint32_t)expected;
    }
}

static void init_single_sample_once(void) {
    const char *v = getenv("M2A_SINGLE_SAMPLE");
    g_single_sample_enabled = (v && strcmp(v, "0") == 0) ? NO : YES;
}

BOOL m2a_plugin_single_sample_enabled(void) {
    (void)pthread_once(&g_single_sample_once, init_single_sample_once);
    return g_single_sample_enabled;
}

BOOL m2a_plugin_is_force_disabled(void) {
    const char *v = getenv(M2A_PLUGIN_ENV_FORCE_DISABLE);
    if (!v || v[0] == '\0') {
        return NO;
    }
    return (strcmp(v, "1") == 0 || strcmp(v, "true") == 0 || strcmp(v, "yes") == 0);
}

static BOOL side_table_insert(id obj, struct m2a_plugin_device_state *state) {
    if (!obj || !state) {
        return NO;
    }
    uintptr_t key = (uintptr_t)obj;
    pthread_mutex_lock(&g_side_lock);
    for (uint32_t i = 0u; i < M2A_SIDE_TABLE_MAX; i++) {
        if (g_side_entries[i].obj_key == 0u || g_side_entries[i].obj_key == key) {
            g_side_entries[i].obj_key = key;
            g_side_entries[i].state = state;
            if (state->core_dev) {
                atomic_store_explicit(&g_m2a_last_core_dev, (uintptr_t)state->core_dev,
                                      memory_order_relaxed);
            }
            atomic_store_explicit(&g_fast_dev_state, (uintptr_t)state, memory_order_release);
            atomic_store_explicit(&g_fast_dev_key, key, memory_order_release);
            pthread_mutex_unlock(&g_side_lock);
            return YES;
        }
    }
    pthread_mutex_unlock(&g_side_lock);
    return NO;
}

static struct m2a_plugin_device_state *side_table_remove(id obj) {
    if (!obj) {
        return NULL;
    }
    uintptr_t key = (uintptr_t)obj;
    struct m2a_plugin_device_state *removed = NULL;
    pthread_mutex_lock(&g_side_lock);
    if (atomic_load_explicit(&g_fast_dev_key, memory_order_relaxed) == key) {
        atomic_store_explicit(&g_fast_dev_key, 0u, memory_order_release);
        atomic_store_explicit(&g_fast_dev_state, 0u, memory_order_release);
    }
    for (uint32_t i = 0u; i < M2A_SIDE_TABLE_MAX; i++) {
        if (g_side_entries[i].obj_key == key) {
            removed = g_side_entries[i].state;
            g_side_entries[i].obj_key = 0u;
            g_side_entries[i].state = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&g_side_lock);
    return removed;
}

struct m2a_plugin_device_state *m2a_plugin_device_state_for(id device_obj) {
    if (!device_obj) {
        return NULL;
    }
    uintptr_t key = (uintptr_t)device_obj;
    if (atomic_load_explicit(&g_fast_dev_key, memory_order_acquire) == key) {
        struct m2a_plugin_device_state *fast =
            (struct m2a_plugin_device_state *)atomic_load_explicit(&g_fast_dev_state,
                                                                   memory_order_acquire);
        if (fast) {
            return fast;
        }
    }
    struct m2a_plugin_device_state *res = NULL;
    pthread_mutex_lock(&g_side_lock);
    for (uint32_t i = 0u; i < M2A_SIDE_TABLE_MAX; i++) {
        if (g_side_entries[i].obj_key == key) {
            res = g_side_entries[i].state;
            break;
        }
    }
    pthread_mutex_unlock(&g_side_lock);
    return res;
}

static void destroy_device_state(struct m2a_plugin_device_state *st) {
    if (!st) {
        return;
    }
    if (st->core_dev) {
        (void)m2a_device_wait_idle(st->core_dev);
    }
#ifdef M2A_ENABLE_COMPILER
    pthread_mutex_lock(&st->compiler_lock);
    if (st->mem_shader_cache) {
        for (uint32_t i = 0u; i < st->mem_shader_count; i++) {
            if (st->mem_shader_cache[i].shader_bo) {
                m2a_bo_release(st->mem_shader_cache[i].shader_bo);
            }
            if (st->mem_shader_cache[i].bin) {
                m2a_shader_bin_free(st->mem_shader_cache[i].bin);
            }
        }
        free(st->mem_shader_cache);
        st->mem_shader_cache = NULL;
        st->mem_shader_count = 0u;
        st->mem_shader_cap = 0u;
    }
    pthread_mutex_unlock(&st->compiler_lock);
    pthread_mutex_destroy(&st->compiler_lock);
    pthread_mutex_destroy(&st->perf_lock);
    if (st->compiler_ctx) {
        m2a_compiler_destroy(st->compiler_ctx);
        st->compiler_ctx = NULL;
    }
#endif
    pthread_mutex_lock(&st->mirror_lock);
    free(st->mirrored_bufs);
    st->mirrored_bufs = NULL;
    st->mirrored_count = 0u;
    st->mirrored_cap = 0u;
    pthread_mutex_unlock(&st->mirror_lock);
    pthread_mutex_destroy(&st->mirror_lock);
    m2a_iosurf_trim_state(st, true);
    pthread_mutex_destroy(&st->surface_cache_lock);
    if (st->null_tex_bo) {
        m2a_bo_release(st->null_tex_bo);
        st->null_tex_bo = NULL;
    }
    if (st->border_color_bo) {
        m2a_bo_release(st->border_color_bo);
        st->border_color_bo = NULL;
    }
    if (st->tex_heap) {
        m2a_desc_heap_destroy(st->tex_heap);
        st->tex_heap = NULL;
    }
    if (st->samp_heap) {
        m2a_desc_heap_destroy(st->samp_heap);
        st->samp_heap = NULL;
    }
    if (st->core_dev) {
        m2a_device_destroy(st->core_dev);
        st->core_dev = NULL;
    }
    if (st->transport_ctx) {
        m2a_ios_adreno_destroy(st->transport_ctx);
        st->transport_ctx = NULL;
    }
    if (st->name_str) {
        [st->name_str release];
        st->name_str = nil;
    }
    free(st);
}

static NSMethodSignature *m2a_missing_method_signature(id obj, SEL aSelector) {
    Class cls = obj ? object_getClass(obj) : Nil;
    while (cls && cls != [NSObject class]) {
        unsigned int pcount = 0u;
        Protocol * __unsafe_unretained *plist = class_copyProtocolList(cls, &pcount);
        if (plist) {
            for (unsigned int i = 0u; i < pcount; i++) {
                Protocol *proto = plist[i];
                struct objc_method_description desc =
                    protocol_getMethodDescription(proto, aSelector, YES, YES);
                if (!desc.types) {
                    desc = protocol_getMethodDescription(proto, aSelector, NO, YES);
                }
                if (desc.types) {
                    free(plist);
                    return [NSMethodSignature signatureWithObjCTypes:desc.types];
                }
            }
            free(plist);
        }
        cls = class_getSuperclass(cls);
    }
    return [NSMethodSignature signatureWithObjCTypes:"@@:"];
}

/* --------------------------------------------------------------------------
 * M2AObject Base Class (Non-ARC)
 * -------------------------------------------------------------------------- */

@implementation M2AObject

- (instancetype)initWithDevice:(id<MTLDevice>)device {
    self = [super init];
    if (self) {
        _device = [device retain];
        _traceObjectID = m2a_plugin_next_trace_id();
    }
    return self;
}

- (void)dealloc {
    [_label release];
    _label = nil;
    [_device release];
    _device = nil;
    [super dealloc];
}

- (id<MTLDevice>)device {
    return _device;
}

- (NSString *)label {
    return _label;
}

- (void)setLabel:(NSString *)label {
    if (_label != label) {
        [_label release];
        _label = [label copy];
    }
}

- (uint64_t)globalTraceObjectID {
    return _traceObjectID;
}

- (void)setResponsibleProcess:(int)pid {
    (void)pid;
}

- (id)methodSignatureForSelector:(SEL)aSelector {
    id sig = [super methodSignatureForSelector:aSelector];
    if (sig) {
        return sig;
    }
    return m2a_missing_method_signature(self, aSelector);
}

- (void)forwardInvocation:(id)anInvocation {
    NSMethodSignature *sig = [anInvocation methodSignature];
    SEL sel = [anInvocation selector];
    m2a_plugin_log_missing_sel(self, sel);
    NSUInteger retLen = sig ? [sig methodReturnLength] : 0u;
    if (retLen > 0u && retLen <= 256u) {
        uint8_t zeros[256];
        memset(zeros, 0, sizeof(zeros));
        [anInvocation setReturnValue:zeros];
    }
}

@end

/* --------------------------------------------------------------------------
 * Dynamic _MTLDevice Subclass Registration (0 Added Ivars)
 * -------------------------------------------------------------------------- */

static void register_device_class_once(void) {
    if (m2a_plugin_is_force_disabled()) {
        return;
    }
    Class existing = objc_getClass("M2ADevice");
    if (existing) {
        g_m2a_device_class = existing;
        return;
    }

    Class base = objc_getClass("_MTLDevice");
    if (!base) {
        base = objc_getClass("NSObject");
    }
    if (!base) {
        return;
    }

    /* CRITICAL Gate 0.2 invariant: 0 extra bytes (0 added ivars) on _MTLDevice subclass! */
    Class cls = objc_allocateClassPair(base, "M2ADevice", 0u);
    if (!cls) {
        return;
    }

    Class methodsTemplate = objc_getClass("M2ADeviceMethods");
    if (methodsTemplate) {
        unsigned int mcount = 0u;
        Method *mlist = class_copyMethodList(methodsTemplate, &mcount);
        if (mlist) {
            for (unsigned int i = 0u; i < mcount; i++) {
                SEL sel = method_getName(mlist[i]);
                IMP imp = method_getImplementation(mlist[i]);
                const char *types = method_getTypeEncoding(mlist[i]);
                (void)class_addMethod(cls, sel, imp, types);
            }
            free(mlist);
        }
    }

    Protocol *mtlDeviceProto = objc_getProtocol("MTLDevice");
    if (mtlDeviceProto) {
        (void)class_addProtocol(cls, mtlDeviceProto);
    }
    Protocol *mtlDeviceSPIProto = objc_getProtocol("MTLDeviceSPI");
    if (mtlDeviceSPIProto) {
        (void)class_addProtocol(cls, mtlDeviceSPIProto);
    }

    objc_registerClassPair(cls);
    g_m2a_device_class = cls;
}

Class m2a_plugin_register_device_class(void) {
    (void)pthread_once(&g_reg_once, register_device_class_once);
    return g_m2a_device_class;
}

id m2a_plugin_create_system_default_device(void) {
    if (m2a_plugin_is_force_disabled()) {
        return nil;
    }
    Class cls = m2a_plugin_register_device_class();
    if (!cls) {
        return nil;
    }
    id dev = [cls alloc];
    typedef id (*init_port_fn)(id, SEL, unsigned int);
    SEL initSel = @selector(initWithAcceleratorPort:);
    Method m = class_getInstanceMethod(cls, initSel);
    if (!m) {
        [dev release];
        return nil;
    }
    init_port_fn fn = (init_port_fn)method_getImplementation(m);
    return fn(dev, initSel, 0u);
}

@implementation M2APluginLoader

+ (void)load {
    (void)m2a_plugin_register_device_class();
}

@end

/* --------------------------------------------------------------------------
 * M2ADeviceMethods (Grafted onto M2ADevice with 0 Added Ivars)
 * -------------------------------------------------------------------------- */

@implementation M2ADeviceMethods

- (instancetype)initWithAcceleratorPort:(unsigned int)port {
    if (m2a_plugin_is_force_disabled()) {
        [self release];
        return nil;
    }

    /* Gate 0.2 SPI rule: call [_MTLDevice init] via objc_msgSendSuper, NOT initWithAcceleratorPort: */
    struct objc_super sup;
    sup.receiver = self;
    sup.super_class = class_getSuperclass(object_getClass(self));
    typedef id (*super_init_fn)(struct objc_super *, SEL);
    self = ((super_init_fn)objc_msgSendSuper)(&sup, @selector(init));
    if (!self) {
        return nil;
    }

    struct m2a_plugin_device_state *st =
        (struct m2a_plugin_device_state *)calloc(1u, sizeof(*st));
    if (!st) {
        [self release];
        return nil;
    }
    pthread_mutex_init(&st->mirror_lock, NULL);
    pthread_mutex_init(&st->surface_cache_lock, NULL);
#ifdef M2A_ENABLE_COMPILER
    pthread_mutex_init(&st->compiler_lock, NULL);
    pthread_mutex_init(&st->perf_lock, NULL);
#endif
    st->accelerator_port = port;
    uint64_t reg_id = 0x4d324130ULL ^ (uint64_t)(uintptr_t)self;
#ifdef __APPLE__
    if (port != 0u) {
        uint64_t io_reg_id = 0ULL;
        if (IORegistryEntryGetRegistryEntryID((io_registry_entry_t)port, &io_reg_id) == KERN_SUCCESS &&
            io_reg_id != 0ULL) {
            reg_id = io_reg_id;
        }
    }
#endif
    st->registry_id = reg_id;

    struct m2a_ios_transport_cfg tr_cfg;
    m2a_ios_default_config(&tr_cfg);
    tr_cfg.cap_flags_mask = M2A_TRACE_ENABLED()
                                ? 0u
                                : (uint32_t)~((uint32_t)M2A_CAP_POST_SUBMIT_NOTE);
    const struct m2a_transport_ops *tr_ops = NULL;
    if (m2a_ios_adreno_create(&tr_cfg, &tr_ops, &st->transport_ctx) != M2A_OK) {
        destroy_device_state(st);
        [self release];
        return nil;
    }

    struct m2a_device_config dev_cfg;
    memset(&dev_cfg, 0, sizeof(dev_cfg));
    dev_cfg.bo_pool_max_bytes = 256ULL * 1024ULL * 1024ULL;
    if (m2a_device_create(tr_ops, st->transport_ctx, &dev_cfg, &st->core_dev) != M2A_OK) {
        destroy_device_state(st);
        [self release];
        return nil;
    }

    struct m2a_desc_heap_config tex_cfg;
    tex_cfg.kind = M2A_DESC_HEAP_TEXTURE;
    tex_cfg.max_slots = 4096u;
    tex_cfg.chunk_slots = 256u;
    (void)m2a_desc_heap_create(st->core_dev, &tex_cfg, &st->tex_heap);

    struct m2a_desc_heap_config samp_cfg;
    samp_cfg.kind = M2A_DESC_HEAP_SAMPLER;
    samp_cfg.max_slots = 1024u;
    samp_cfg.chunk_slots = 128u;
    (void)m2a_desc_heap_create(st->core_dev, &samp_cfg, &st->samp_heap);

    const struct m2a_gpu_caps *caps = m2a_device_caps(st->core_dev);
    uint32_t gpu_id = caps ? caps->gpu_id : 750u;
    uint32_t chip_id = caps ? caps->chip_id : 0x43051401u;
    st->name_str = [[NSString stringWithFormat:@"Adreno %u (Metal2Adreno)", gpu_id] retain];

#ifdef M2A_ENABLE_COMPILER
    if (m2a_compiler_create(gpu_id, chip_id, NULL, &st->compiler_ctx) == M2A_OK &&
        st->compiler_ctx) {
        (void)m2a_compiler_get_hw_limits(st->compiler_ctx, &st->hw_limits);
    }
    const char *env_cache = getenv("M2A_SHADER_CACHE_DIR");
    if (env_cache && env_cache[0] != '\0') {
        (void)snprintf(st->shader_cache_dir, sizeof(st->shader_cache_dir), "%s", env_cache);
        if (mkdir(st->shader_cache_dir, 0700) != 0) {
            int err = errno;
            if (err != EEXIST || access(st->shader_cache_dir, R_OK | W_OK | X_OK) != 0) {
                st->shader_cache_dir[0] = '\0';
            }
        }
    } else {
        char candidates[4][512];
        uint32_t candCount = 0u;
#ifdef __APPLE__
        const char *pname = getprogname();
        if (pname && strcmp(pname, "backboardd") == 0) {
            (void)mkdir("/private/var/mobile/Library/Caches/com.apple.backboardd", 0755);
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "/private/var/mobile/Library/Caches/com.apple.backboardd/m2a_shader_cache");
        }
#endif
        const char *homeDir = getenv("HOME");
        if (homeDir && homeDir[0] != '\0') {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "%s/Library/Caches/m2a_shader_cache", homeDir);
        }
        const char *tmp = getenv("TMPDIR");
        if (tmp && tmp[0] != '\0') {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "%s/m2a_shader_cache", tmp);
        }
        (void)snprintf(candidates[candCount++], sizeof(candidates[0]), "/tmp/m2a_shader_cache");
        for (uint32_t ci = 0u; ci < candCount; ci++) {
            if (mkdir(candidates[ci], 0700) == 0 ||
                (errno == EEXIST && access(candidates[ci], R_OK | W_OK | X_OK) == 0)) {
                (void)snprintf(st->shader_cache_dir, sizeof(st->shader_cache_dir),
                               "%s", candidates[ci]);
                break;
            }
        }
    }
#else
    (void)chip_id;
#endif

    if (!side_table_insert(self, st)) {
        destroy_device_state(st);
        [self release];
        return nil;
    }

    return self;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wobjc-missing-super-calls"
- (void)dealloc {
    struct m2a_plugin_device_state *st = side_table_remove(self);
    destroy_device_state(st);
    struct objc_super sup;
    sup.receiver = self;
    sup.super_class = class_getSuperclass(object_getClass(self));
    typedef void (*super_dealloc_fn)(struct objc_super *, SEL);
    ((super_dealloc_fn)objc_msgSendSuper)(&sup, @selector(dealloc));
}
#pragma clang diagnostic pop

/* Base-class initializers called by _MTLAddDevice */
- (void)initLimits {
    /*
     * Probe _MTLDevice _limits storage dynamically (never hardcode base-class size or offsets).
     * Match each 32-bit/64-bit max/min getter against _MTLDevice's base getter so odd 32-bit
     * limits are populated at their exact offsets rather than zeroed by 64-bit stores.
     */
    Class base = objc_getClass("_MTLDevice");
    SEL limitsSel = sel_registerName("limits");
    if (!base || ![self isKindOfClass:base] || !class_getInstanceMethod(base, limitsSel)) {
        return;
    }
    typedef uint8_t *(*limits_ptr_fn)(id, SEL);
    uint8_t *limits = ((limits_ptr_fn)objc_msgSend)(self, limitsSel);
    ptrdiff_t at = limits - (uint8_t *)self;
    ptrdiff_t inst = (ptrdiff_t)class_getInstanceSize(base);
    if (!limits || at <= 0 || at >= inst) {
        return;
    }
    ptrdiff_t end = inst;
    BOOL found = NO;
    unsigned int ivarCount = 0u;
    Ivar *ivars = class_copyIvarList(base, &ivarCount);
    if (ivars) {
        for (unsigned int idx = 0u; idx < ivarCount; idx++) {
            ptrdiff_t off = ivar_getOffset(ivars[idx]);
            if (off == at) {
                found = YES;
            } else if (off > at && off < end) {
                end = off;
            }
        }
        free(ivars);
    }
    if (!found || end - at < 8) {
        return;
    }
    size_t lsize = (size_t)(end - at);
    Class devCls = object_getClass(self);
    unsigned int mcnt = 0u;
    Method *mlist = class_copyMethodList(devCls, &mcnt);
    if (!mlist) {
        return;
    }
    typedef NSUInteger (*uint_getter_fn)(id, SEL);
    for (unsigned int mi = 0u; mi < mcnt; mi++) {
        SEL sel = method_getName(mlist[mi]);
        const char *sname = sel_getName(sel);
        if (!sname || (strncmp(sname, "max", 3) != 0 && strncmp(sname, "min", 3) != 0)) {
            continue;
        }
        Method orig = class_getInstanceMethod(base, sel);
        const char *enc = method_getTypeEncoding(mlist[mi]);
        if (!orig || !enc || (enc[0] != 'Q' && enc[0] != 'I' && enc[0] != 'L') ||
            method_getNumberOfArguments(orig) != 2u) {
            continue;
        }
        uint_getter_fn baseGetter = (uint_getter_fn)method_getImplementation(orig);
        uint_getter_fn ownGetter = (uint_getter_fn)method_getImplementation(mlist[mi]);
        NSUInteger val = ownGetter(self, sel);
        for (size_t off = 0u; off + 4u <= lsize; off += 4u) {
            uint32_t saved = 0u;
            memcpy(&saved, limits + off, 4u);
            uint32_t marker = 0x5a17c000u | (uint32_t)(off & 0xfffu);
            memcpy(limits + off, &marker, 4u);
            NSUInteger seen = baseGetter(self, sel);
            memcpy(limits + off, &saved, 4u);
            if ((uint32_t)seen != marker || ((uint64_t)seen >> 32) != 0u) {
                continue;
            }
            BOOL wide = NO;
            if (off + 8u <= lsize) {
                uint32_t savedNext = 0u;
                uint32_t one = 1u;
                memcpy(&savedNext, limits + off + 4u, 4u);
                memcpy(limits + off, &marker, 4u);
                memcpy(limits + off + 4u, &one, 4u);
                wide = (((uint64_t)baseGetter(self, sel) >> 32) == 1u);
                memcpy(limits + off, &saved, 4u);
                memcpy(limits + off + 4u, &savedNext, 4u);
            }
            if (wide) {
                uint64_t v64 = (uint64_t)val;
                memcpy(limits + off, &v64, 8u);
            } else {
                uint32_t v32 = ((uint64_t)val > UINT32_MAX) ? UINT32_MAX : (uint32_t)val;
                memcpy(limits + off, &v32, 4u);
            }
            break;
        }
    }
    free(mlist);
}

- (void)initFeatureQueries {
}

- (void)initGPUFamilySupport {
}

- (void)initWorkarounds {
}

- (BOOL)respondsToSelector:(SEL)aSelector {
    if (aSelector == @selector(targetDeviceInfo)) {
        return NO;
    }
    return [super respondsToSelector:aSelector];
}

- (id)methodSignatureForSelector:(SEL)aSelector {
    id sig = [super methodSignatureForSelector:aSelector];
    if (sig) {
        return sig;
    }
    return m2a_missing_method_signature(self, aSelector);
}

- (void)forwardInvocation:(id)anInvocation {
    NSMethodSignature *sig = [anInvocation methodSignature];
    SEL sel = [anInvocation selector];
    m2a_plugin_log_missing_sel(self, sel);
    NSUInteger retLen = sig ? [sig methodReturnLength] : 0u;
    if (retLen > 0u && retLen <= 256u) {
        uint8_t zeros[256];
        memset(zeros, 0, sizeof(zeros));
        [anInvocation setReturnValue:zeros];
    }
}

/* Core identity & memory properties */
- (NSString *)name {
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(self);
    return (st && st->name_str) ? st->name_str : @"Metal2Adreno";
}

- (NSString *)productName {
    return [self name];
}

- (NSString *)vendorName {
    return @"Qualcomm";
}

- (uint64_t)registryID {
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(self);
    return st ? st->registry_id : 0x4d324130ULL;
}

- (NSUInteger)featureProfile {
    return 0u;
}

- (NSUInteger)gpuCoreCount {
    return 8u;
}

- (uint64_t)dedicatedMemorySize {
    return 0ULL;
}

- (uint64_t)sharedMemorySize {
    return (uint64_t)[[NSProcessInfo processInfo] physicalMemory];
}

- (uint64_t)recommendedMaxWorkingSetSize {
    uint64_t mem = [self sharedMemorySize];
    return mem > 0ULL ? (mem / 2ULL) : (2ULL * 1024ULL * 1024ULL * 1024ULL);
}

- (uint64_t)maxBufferLength {
    return 1024ULL * 1024ULL * 1024ULL;
}

- (NSUInteger)maxThreadgroupMemoryLength {
    return 32768u;
}

- (MTLSize)maxThreadsPerThreadgroup {
    MTLSize sz = { 1024u, 1024u, 1024u };
    return sz;
}

- (BOOL)hasUnifiedMemory {
    return YES;
}

- (BOOL)isLowPower {
    return NO;
}

- (BOOL)isHeadless {
    return NO;
}

- (BOOL)isRemovable {
    return NO;
}

- (BOOL)isDepth24Stencil8PixelFormatSupported {
    return NO;
}

- (MTLReadWriteTextureTier)readWriteTextureSupport {
    return MTLReadWriteTextureTier2;
}

- (MTLArgumentBuffersTier)argumentBuffersSupport {
    return MTLArgumentBuffersTier2;
}

/* TBDR / Tile / Framebuffer Fetch / Metal 3 Capability Matrix */
- (BOOL)supportsTileShaders {
    return NO;
}

- (BOOL)supportsImageBlocks {
    return NO;
}

- (BOOL)supportsNonSquareTileShaders {
    return NO;
}

- (NSUInteger)maxTileBuffers {
    return 0u;
}

- (NSUInteger)maxTileTextures {
    return 0u;
}

- (NSUInteger)maxTileSamplers {
    return 0u;
}

- (BOOL)isFramebufferReadSupported {
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(self);
    const struct m2a_gpu_caps *caps = (st && st->core_dev) ? m2a_device_caps(st->core_dev) : NULL;
    return (!caps || caps->gmem_bytes > 0u) ? YES : NO;
}

- (BOOL)areRasterOrderGroupsSupported {
    return NO;
}

- (BOOL)supportsRasterOrderGroups {
    return NO;
}

- (BOOL)supports32BitFloatFiltering {
    return YES;
}

- (BOOL)supports32BitMSAA {
    return YES;
}

- (BOOL)supportsQueryTextureLOD {
    return YES;
}

- (BOOL)supportsBCTextureCompression {
    return NO;
}

- (BOOL)supportsPullModelInterpolation {
    return YES;
}

- (BOOL)areBarycentricCoordsSupported {
    return NO;
}

- (BOOL)supportsShaderBarycentricCoordinates {
    return NO;
}

- (BOOL)supportsDynamicLibraries {
    return NO;
}

- (BOOL)supportsRenderDynamicLibraries {
    return NO;
}

- (BOOL)supportsPlacementSparse {
    return NO;
}

- (BOOL)supportsRaytracing {
    return NO;
}

- (BOOL)supportsFunctionPointers {
    return NO;
}

- (BOOL)supportsFunctionPointersFromRender {
    return NO;
}

- (BOOL)supportsRaytracingFromRender {
    return NO;
}

- (BOOL)supportsPrimitiveMotionBlur {
    return NO;
}

- (BOOL)supportsNativeHardwareFP16 {
    return YES;
}

- (BOOL)isLargeMRTSupported {
    return YES;
}

- (BOOL)supportsSIMDGroup {
    return NO;
}

- (BOOL)supportsSIMDReduction {
    return NO;
}

- (BOOL)supportsSIMDShuffleAndFill {
    return NO;
}

- (BOOL)supportsExtendedXR10Formats {
    return NO;
}

- (BOOL)isRGB10A2GammaSupported {
    return YES;
}

- (BOOL)supportsMemorylessRenderTargets {
    return [self isFramebufferReadSupported];
}

- (BOOL)supportsTextureSwizzle {
    return YES;
}

- (BOOL)supportsLosslessCompression {
    const char *env = getenv("M2A_ENABLE_FBC");
    return (env && env[0] == '1' && env[1] == '\0') ? YES : NO;
}

- (BOOL)isLosslessCompressionSupported {
    return [self supportsLosslessCompression];
}

- (BOOL)supportsProgrammableSamplePositions {
    return NO;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
- (BOOL)supportsFamily:(MTLGPUFamily)gpuFamily {
    /* Withhold Apple3+ (1003+) so RenderBox and system clients stay on standard Metal 3 passes. */
    switch (gpuFamily) {
    case MTLGPUFamilyApple1:
    case MTLGPUFamilyApple2:
    case MTLGPUFamilyCommon1:
    case MTLGPUFamilyCommon2:
        return YES;
    default:
        return NO;
    }
}

- (BOOL)supportsFeatureSet:(MTLFeatureSet)featureSet {
    /* Deprecated Metal 1/2 feature sets: match Apple Silicon / macOS Metal2Adreno behavior
     * and return NO so callers query modern supportsFamily: / MTLGPUFamilyApple7+. */
    (void)featureSet;
    return NO;
}
#pragma clang diagnostic pop

- (BOOL)supportsTextureSampleCount:(NSUInteger)sampleCount {
    return (sampleCount == 1u || sampleCount == 2u || sampleCount == 4u);
}

- (BOOL)supportsCounterSampling:(MTLCounterSamplingPoint)samplingPoint {
    (void)samplingPoint;
    return NO;
}

- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count {
    return (count == 1u);
}

/* Limits & Alignment SPIs */
- (NSUInteger)maxVertexBuffers { return 31u; }
- (NSUInteger)maxFragmentBuffers { return 31u; }
- (NSUInteger)maxComputeBuffers { return 31u; }
- (NSUInteger)maxVertexTextures { return 128u; }
- (NSUInteger)maxFragmentTextures { return 128u; }
- (NSUInteger)maxComputeTextures { return 128u; }
- (NSUInteger)maxVertexSamplers { return 16u; }
- (NSUInteger)maxFragmentSamplers { return 16u; }
- (NSUInteger)maxComputeSamplers { return 16u; }
- (NSUInteger)maxComputeThreadgroupMemory { return 32768u; }
- (NSUInteger)maxComputeThreadgroupMemoryAlignmentBytes { return 16u; }
- (NSUInteger)maxTotalComputeThreadsPerThreadgroup { return 1024u; }
- (NSUInteger)maxTextureWidth2D { return 16384u; }
- (NSUInteger)maxTextureHeight2D { return 16384u; }
- (NSUInteger)maxTextureLayers { return 2048u; }
- (NSUInteger)maxViewportCount { return 16u; }
- (NSUInteger)maxColorAttachments { return 8u; }
- (NSUInteger)minConstantBufferAlignmentBytes { return 64u; }
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes { return 256u; }
- (NSUInteger)iosurfaceTextureAlignmentBytes { return 256u; }
- (NSUInteger)deviceLinearReadOnlyTextureAlignmentBytes { return 256u; }
- (NSUInteger)deviceLinearTextureAlignmentBytes { return 256u; }
- (NSUInteger)linearTextureAlignmentBytes { return 256u; }

- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format {
    (void)format;
    return 256u;
}

- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format {
    (void)format;
    return 256u;
}

- (NSUInteger)requiredLinearTextureBytesPerRowForDescriptor:(MTLTextureDescriptor *)descriptor {
    if (!descriptor) {
        return 256u;
    }
    NSUInteger w = descriptor.width > 0u ? descriptor.width : 1u;
    NSUInteger bpp = 4u;
    switch (descriptor.pixelFormat) {
    case MTLPixelFormatR8Unorm:
    case MTLPixelFormatR8Snorm:
    case MTLPixelFormatR8Uint:
    case MTLPixelFormatStencil8:
        bpp = 1u;
        break;
    case MTLPixelFormatR16Float:
    case MTLPixelFormatRG8Unorm:
    case MTLPixelFormatDepth16Unorm:
        bpp = 2u;
        break;
    case MTLPixelFormatRG32Float:
    case MTLPixelFormatRGBA16Float:
        bpp = 8u;
        break;
    case MTLPixelFormatRGBA32Uint:
    case MTLPixelFormatRGBA32Float:
        bpp = 16u;
        break;
    default:
        bpp = 4u;
        break;
    }
    NSUInteger raw = w * bpp;
    return (raw + 255u) & ~(NSUInteger)255u;
}

- (NSUInteger)currentAllocatedSize {
    return 0u;
}

- (NSArray *)counterSets {
    return [NSArray array];
}

/* Factory Methods */
- (id<MTLCommandQueue>)newCommandQueue {
    return [[M2ACommandQueue alloc] initWithDevice:(id<MTLDevice>)self maxBuffers:64u];
}

- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count {
    return [[M2ACommandQueue alloc] initWithDevice:(id<MTLDevice>)self maxBuffers:count];
}

- (id<MTLCommandQueue>)newCommandQueueWithDescriptor:(id)descriptor {
    (void)descriptor;
    return [self newCommandQueue];
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    return [[M2ABuffer alloc] initWithDevice:(id<MTLDevice>)self
                                      length:length
                                     options:options
                                       bytes:NULL
                                   noCopyPtr:NULL
                                 deallocator:nil
                                        heap:nil
                                  heapOffset:0u];
}

- (id<MTLBuffer>)newBufferWithBytes:(const void *)pointer
                             length:(NSUInteger)length
                            options:(MTLResourceOptions)options {
    return [[M2ABuffer alloc] initWithDevice:(id<MTLDevice>)self
                                      length:length
                                     options:options
                                       bytes:pointer
                                   noCopyPtr:NULL
                                 deallocator:nil
                                        heap:nil
                                  heapOffset:0u];
}

- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void *)pointer
                                   length:(NSUInteger)length
                                  options:(MTLResourceOptions)options
                              deallocator:(void (^)(void *, NSUInteger))deallocator {
    return [[M2ABuffer alloc] initWithDevice:(id<MTLDevice>)self
                                      length:length
                                     options:options
                                       bytes:NULL
                                   noCopyPtr:pointer
                                 deallocator:deallocator
                                        heap:nil
                                  heapOffset:0u];
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor {
    return [[M2ATexture alloc] initWithDevice:(id<MTLDevice>)self
                                   descriptor:descriptor
                                    iosurface:NULL
                                        plane:0u
                                       buffer:nil
                                 bufferOffset:0u
                            bufferBytesPerRow:0u
                                         heap:nil
                                   heapOffset:0u];
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                 iosurface:(IOSurfaceRef)iosurface
                                     plane:(NSUInteger)plane {
    id<MTLTexture> tex = [[M2ATexture alloc] initWithDevice:(id<MTLDevice>)self
                                                 descriptor:descriptor
                                                  iosurface:iosurface
                                                      plane:plane
                                                     buffer:nil
                                               bufferOffset:0u
                                          bufferBytesPerRow:0u
                                                       heap:nil
                                                 heapOffset:0u];
    if (!tex) {
        m2a_plugin_log_api_fail((id<MTLDevice>)self, "tex_iosurface", 0L);
    }
    return tex;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                 iosurface:(IOSurfaceRef)iosurface
                                     plane:(NSUInteger)plane
                                     slice:(NSUInteger)slice {
    if (slice != 0u) {
        m2a_plugin_log_api_fail((id<MTLDevice>)self, "tex_iosurface_slice", (long)slice);
        return nil;
    }
    return [self newTextureWithDescriptor:descriptor iosurface:iosurface plane:plane];
}

- (id<MTLTexture>)newSharedTextureWithDescriptor:(MTLTextureDescriptor *)descriptor {
    return [self newTextureWithDescriptor:descriptor];
}

- (id<MTLTexture>)newSharedTextureWithHandle:(id)sharedHandle {
    (void)sharedHandle;
    return nil;
}

- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)descriptor {
    return [[M2ASamplerState alloc] initWithDevice:(id<MTLDevice>)self descriptor:descriptor];
}

- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)descriptor {
    return [[M2ADepthStencilState alloc] initWithDevice:(id<MTLDevice>)self descriptor:descriptor];
}

- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)descriptor {
    return [[M2AHeap alloc] initWithDevice:(id<MTLDevice>)self descriptor:descriptor];
}

- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length
                                            options:(MTLResourceOptions)options {
    (void)options;
    NSUInteger aligned = (length + 255u) & ~(NSUInteger)255u;
    MTLSizeAndAlign out = { aligned, 256u };
    return out;
}

- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)descriptor {
    NSUInteger w = descriptor ? (descriptor.width > 0u ? descriptor.width : 1u) : 1u;
    NSUInteger h = descriptor ? (descriptor.height > 0u ? descriptor.height : 1u) : 1u;
    NSUInteger raw = w * h * 8u;
    NSUInteger aligned = (raw + 4095u) & ~(NSUInteger)4095u;
    MTLSizeAndAlign out = { aligned, 4096u };
    return out;
}

- (id<MTLEvent>)newEvent {
    return [[M2AEvent alloc] initWithDevice:(id<MTLDevice>)self syncID:m2a_plugin_next_trace_id()];
}

- (id<MTLSharedEvent>)newSharedEvent {
    return [[M2ASharedEvent alloc] initWithDevice:(id<MTLDevice>)self syncID:m2a_plugin_next_trace_id()];
}

- (id<MTLSharedEvent>)newSharedEventWithOptions:(NSUInteger)options {
    (void)options;
    return [self newSharedEvent];
}

- (id<MTLSharedEvent>)newSharedEventWithHandle:(id)sharedEventHandle {
    m2a_plugin_diag_hit((id<MTLDevice>)self, M2A_DIAG_SHARED_EVENT_FROM_HANDLE,
                        "SHARED_EVENT_FROM_HANDLE",
                        (uint64_t)(uintptr_t)sharedEventHandle, 0ULL);
    return [self newSharedEvent];
}

- (id<MTLFence>)newFence {
    return [[M2AFence alloc] initWithDevice:(id<MTLDevice>)self syncID:m2a_plugin_next_trace_id()];
}

- (id<MTLResidencySet>)newResidencySetWithDescriptor:(MTLResidencySetDescriptor *)descriptor
                                               error:(NSError **)error {
    return [[M2AResidencySet alloc] initWithDevice:(id<MTLDevice>)self
                                        descriptor:descriptor
                                             error:error];
}

- (id<MTLLibrary>)newDefaultLibrary {
#ifdef __APPLE__
    NSBundle *mainBundle = [NSBundle mainBundle];
    if (mainBundle) {
        NSURL *url = [mainBundle URLForResource:@"default" withExtension:@"metallib"];
        if (url) {
            id<MTLLibrary> lib = [self newLibraryWithURL:url error:nil];
            if (lib) {
                return lib;
            }
        }
    }
#endif
    return [[M2ALibrary alloc] initWithDevice:(id<MTLDevice>)self
                                         data:nil
                                         type:MTLLibraryTypeExecutable];
}

- (id<MTLLibrary>)newDefaultLibraryWithBundle:(id)bundle error:(NSError **)error {
    BOOL validBundle = (bundle != nil);
#ifdef __APPLE__
    validBundle = validBundle && [bundle isKindOfClass:[NSBundle class]];
#endif
    if (!validBundle) {
        if (error) {
            *error = [NSError errorWithDomain:@"com.metal2adreno.library" code:-5 userInfo:nil];
        }
        return nil;
    }
    NSURL *url = [(NSBundle *)bundle URLForResource:@"default" withExtension:@"metallib"];
    if (!url) {
#ifdef __APPLE__
        NSString *direct = [[(NSBundle *)bundle bundlePath] stringByAppendingPathComponent:@"default.metallib"];
        if (direct && [[NSFileManager defaultManager] isReadableFileAtPath:direct]) {
            return [self newLibraryWithFile:direct error:error];
        }
#endif
        if (error) {
            *error = [NSError errorWithDomain:@"com.metal2adreno.library" code:-5 userInfo:nil];
        }
        return nil;
    }
    return [self newLibraryWithURL:url error:error];
}

- (id<MTLLibrary>)newLibraryWithData:(id)data error:(NSError **)error {
    (void)error;
    return [[M2ALibrary alloc] initWithDevice:(id<MTLDevice>)self
                                         data:(NSData *)data
                                         type:MTLLibraryTypeExecutable];
}

- (id<MTLLibrary>)newLibraryWithFile:(NSString *)filepath error:(NSError **)error {
    if (!filepath) {
        if (error) {
            *error = [NSError errorWithDomain:@"com.metal2adreno.library" code:-1 userInfo:nil];
        }
        return nil;
    }
    const char *cpath = [filepath UTF8String];
    if (!cpath) {
        if (error) {
            *error = [NSError errorWithDomain:@"com.metal2adreno.library" code:-1 userInfo:nil];
        }
        return nil;
    }
    FILE *fp = fopen(cpath, "rb");
    if (!fp) {
        if (error) {
            *error = [NSError errorWithDomain:@"com.metal2adreno.library" code:-2 userInfo:nil];
        }
        return nil;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return nil;
    }
    long fsz = ftell(fp);
    if (fsz <= 0 || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        if (error) {
            *error = [NSError errorWithDomain:@"com.metal2adreno.library" code:-3 userInfo:nil];
        }
        return nil;
    }
    void *buf = malloc((size_t)fsz);
    if (!buf) {
        fclose(fp);
        return nil;
    }
    size_t nr = fread(buf, 1u, (size_t)fsz, fp);
    fclose(fp);
    if (nr != (size_t)fsz) {
        free(buf);
        if (error) {
            *error = [NSError errorWithDomain:@"com.metal2adreno.library" code:-4 userInfo:nil];
        }
        return nil;
    }
    NSData *libData = [NSData dataWithBytes:buf length:(NSUInteger)nr];
    free(buf);
    return [self newLibraryWithData:libData error:error];
}

- (id<MTLLibrary>)newLibraryWithURL:(id)url error:(NSError **)error {
#ifdef __APPLE__
    if ([url isKindOfClass:[NSURL class]] && [(NSURL *)url isFileURL]) {
        return [self newLibraryWithFile:[(NSURL *)url path] error:error];
    }
#else
    if (url && [(NSURL *)url path]) {
        return [self newLibraryWithFile:[(NSURL *)url path] error:error];
    }
#endif
    if (error) {
        *error = [NSError errorWithDomain:@"com.metal2adreno.library" code:-1 userInfo:nil];
    }
    return nil;
}

- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source
                               options:(MTLCompileOptions *)options
                                 error:(NSError **)error {
    (void)source;
    (void)options;
    (void)error;
    return [self newDefaultLibrary];
}

- (void)newLibraryWithSource:(NSString *)source
                     options:(MTLCompileOptions *)options
           completionHandler:(void (^)(id<MTLLibrary>, NSError *))completionHandler {
    NSError *err = nil;
    id<MTLLibrary> lib = [self newLibraryWithSource:source options:options error:&err];
    if (completionHandler) {
        completionHandler(lib, err);
    }
    [lib release];
}

- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor
                                            error:(NSError **)error {
    (void)error;
    NSUInteger ngraphs = 0u;
    NSUInteger nfuncs = 0u;
    const char *gname = "STITCHED_LIBRARY";
    if (descriptor) {
        if ([descriptor respondsToSelector:@selector(functionGraphs)]) {
            NSArray *graphs = ((id (*)(id, SEL))objc_msgSend)(descriptor, @selector(functionGraphs));
            if (graphs) {
                ngraphs = [graphs count];
                if (ngraphs > 0u) {
                    id g0 = [graphs objectAtIndex:0u];
                    if (g0 && [g0 respondsToSelector:@selector(functionName)]) {
                        NSString *nm = ((id (*)(id, SEL))objc_msgSend)(g0, @selector(functionName));
                        if (nm && [nm UTF8String]) {
                            gname = [nm UTF8String];
                        }
                    }
                }
            }
        }
        if ([descriptor respondsToSelector:@selector(functions)]) {
            NSArray *funcs = ((id (*)(id, SEL))objc_msgSend)(descriptor, @selector(functions));
            if (funcs) {
                nfuncs = [funcs count];
            }
        }
    }
    m2a_plugin_diag_hit((id<MTLDevice>)self, M2A_DIAG_STITCHED_LIBRARY,
                        gname, (uint64_t)ngraphs, (uint64_t)nfuncs);
    return [self newDefaultLibrary];
}

- (void)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor
                       completionHandler:(void (^)(id<MTLLibrary>, NSError *))completionHandler {
    NSError *err = nil;
    id<MTLLibrary> lib = [self newLibraryWithStitchedDescriptor:descriptor error:&err];
    if (completionHandler) {
        completionHandler(lib, err);
    }
    [lib release];
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                                             error:(NSError **)error {
    id<MTLRenderPipelineState> pso = [[M2ARenderPipelineState alloc] initWithDevice:(id<MTLDevice>)self
                                                                           descriptor:descriptor
                                                                                error:error];
    if (!pso) {
        long code = (error && *error) ? (long)[*error code] : -1L;
        m2a_plugin_log_api_fail((id<MTLDevice>)self, "rpso", code);
    }
    return pso;
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                                           options:(MTLPipelineOption)options
                                                        reflection:(id *)reflection
                                                             error:(NSError **)error {
    (void)options;
    if (reflection) {
        *reflection = nil;
    }
    return [self newRenderPipelineStateWithDescriptor:descriptor error:error];
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                           completionHandler:(void (^)(id<MTLRenderPipelineState>, NSError *))completionHandler {
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithDescriptor:descriptor error:&err];
    if (completionHandler) {
        completionHandler(pso, err);
    }
    [pso release];
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                     options:(MTLPipelineOption)options
                           completionHandler:(void (^)(id<MTLRenderPipelineState>, id, NSError *))completionHandler {
    NSError *err = nil;
    id refl = nil;
    id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithDescriptor:descriptor
                                                                        options:options
                                                                     reflection:&refl
                                                                          error:&err];
    if (completionHandler) {
        completionHandler(pso, refl, err);
    }
    [pso release];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)computeFunction
                                                             error:(NSError **)error {
    MTLComputePipelineDescriptor *desc = [[MTLComputePipelineDescriptor alloc] init];
    desc.computeFunction = computeFunction;
    id<MTLComputePipelineState> pso =
        [[M2AComputePipelineState alloc] initWithDevice:(id<MTLDevice>)self
                                             descriptor:desc
                                                  error:error];
    [desc release];
    if (!pso) {
        long code = (error && *error) ? (long)[*error code] : -1L;
        m2a_plugin_log_api_fail((id<MTLDevice>)self, "cpso_fn", code);
    }
    return pso;
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)computeFunction
                                                           options:(MTLPipelineOption)options
                                                        reflection:(id *)reflection
                                                             error:(NSError **)error {
    (void)options;
    if (reflection) {
        *reflection = nil;
    }
    return [self newComputePipelineStateWithFunction:computeFunction error:error];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                                             options:(MTLPipelineOption)options
                                                          reflection:(id *)reflection
                                                               error:(NSError **)error {
    (void)options;
    if (reflection) {
        *reflection = nil;
    }
    id<MTLComputePipelineState> pso = [[M2AComputePipelineState alloc] initWithDevice:(id<MTLDevice>)self
                                                                            descriptor:descriptor
                                                                                 error:error];
    if (!pso) {
        long code = (error && *error) ? (long)[*error code] : -1L;
        m2a_plugin_log_api_fail((id<MTLDevice>)self, "cpso_desc", code);
    }
    return pso;
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                                               error:(NSError **)error {
    return [self newComputePipelineStateWithDescriptor:descriptor
                                               options:MTLPipelineOptionNone
                                            reflection:nil
                                                 error:error];
}

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                            completionHandler:(void (^)(id<MTLComputePipelineState>, NSError *))completionHandler {
    NSError *err = nil;
    id<MTLComputePipelineState> pso =
        [self newComputePipelineStateWithDescriptor:descriptor
                                            options:MTLPipelineOptionNone
                                         reflection:nil
                                              error:&err];
    if (completionHandler) {
        completionHandler(pso, err);
    }
    [pso release];
}

- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)computeFunction
                          completionHandler:(void (^)(id<MTLComputePipelineState>, NSError *))completionHandler {
    NSError *err = nil;
    id<MTLComputePipelineState> pso = [self newComputePipelineStateWithFunction:computeFunction error:&err];
    if (completionHandler) {
        completionHandler(pso, err);
    }
    [pso release];
}

- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)computeFunction
                                    options:(MTLPipelineOption)options
                          completionHandler:(void (^)(id<MTLComputePipelineState>, id, NSError *))completionHandler {
    NSError *err = nil;
    id refl = nil;
    id<MTLComputePipelineState> pso = [self newComputePipelineStateWithFunction:computeFunction
                                                                        options:options
                                                                     reflection:&refl
                                                                          error:&err];
    if (completionHandler) {
        completionHandler(pso, refl, err);
    }
    [pso release];
}

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                      options:(MTLPipelineOption)options
                            completionHandler:(void (^)(id<MTLComputePipelineState>, id, NSError *))completionHandler {
    NSError *err = nil;
    id refl = nil;
    id<MTLComputePipelineState> pso = [self newComputePipelineStateWithDescriptor:descriptor
                                                                          options:options
                                                                       reflection:&refl
                                                                            error:&err];
    if (completionHandler) {
        completionHandler(pso, refl, err);
    }
    [pso release];
}

- (id)newPipelineLibraryWithFilePath:(NSString *)filepath error:(NSError **)error {
    (void)filepath;
    if (error) {
        *error = [NSError errorWithDomain:@"com.metal2adreno.plugin" code:-1 userInfo:nil];
    }
    return nil;
}

- (id)newBinaryArchiveWithDescriptor:(id)descriptor error:(NSError **)error {
    (void)descriptor;
    if (error) {
        *error = [NSError errorWithDomain:@"com.metal2adreno.plugin" code:-1 userInfo:nil];
    }
    return nil;
}

- (id)newTextureLayoutWithDescriptor:(MTLTextureDescriptor *)descriptor isHeapOrBufferBacked:(BOOL)backed {
    (void)descriptor;
    (void)backed;
    return nil;
}

- (id)newResourceGroupFromResources:(const id *)resources count:(NSUInteger)count {
    (void)resources;
    (void)count;
    return nil;
}

/* Tile / Mesh shaders explicitly withheld per Gate 0.2 */
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor
                                                                 options:(MTLPipelineOption)options
                                                              reflection:(id *)reflection
                                                                   error:(NSError **)error {
    (void)descriptor;
    (void)options;
    if (reflection) {
        *reflection = nil;
    }
    if (error) {
        *error = [NSError errorWithDomain:@"com.metal2adreno.plugin" code:-2 userInfo:nil];
    }
    return nil;
}

- (void)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor
                                         options:(MTLPipelineOption)options
                               completionHandler:(void (^)(id<MTLRenderPipelineState>, id, NSError *))completionHandler {
    (void)descriptor;
    (void)options;
    if (completionHandler) {
        NSError *err = [NSError errorWithDomain:@"com.metal2adreno.plugin" code:-2 userInfo:nil];
        completionHandler(nil, nil, err);
    }
}

@end

__attribute__((visibility("default")))
bool m2a_plugin_smoke_test(char *out_buf, size_t out_cap);

bool m2a_plugin_smoke_test(char *out_buf, size_t out_cap) {
    NSAutoreleasePool *pool = [[NSAutoreleasePool alloc] init];
    id dev = m2a_plugin_create_system_default_device();
    if (!dev) {
        if (out_buf && out_cap > 0u) {
            (void)snprintf(out_buf, out_cap, "create_device=nil");
        }
        [pool drain];
        return false;
    }
    NSString *dname = [(id<MTLDevice>)dev name];
    id<MTLCommandQueue> q = [(id<MTLDevice>)dev newCommandQueue];
    id<MTLBuffer> buf = [(id<MTLDevice>)dev newBufferWithLength:4096u options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = q ? [q commandBuffer] : nil;
    bool ok = (q != nil && buf != nil && cb != nil && [buf length] == 4096u);
    if (out_buf && out_cap > 0u) {
        (void)snprintf(out_buf, out_cap, "dev=%s q=%d buf=%d cb=%d len=%lu",
                       dname ? [dname UTF8String] : "?",
                       q != nil ? 1 : 0,
                       buf != nil ? 1 : 0,
                       cb != nil ? 1 : 0,
                       (unsigned long)(buf ? [buf length] : 0u));
    }
    if (buf) {
        [buf release];
    }
    if (q) {
        [q release];
    }
    [dev release];
    [pool drain];
    return ok;
}
