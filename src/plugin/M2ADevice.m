#include "M2APlugin.h"

_Atomic bool g_m2a_icon_post_stitch = false;

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <dirent.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <libkern/OSCacheControl.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/vm_map.h>
#include <sys/sysctl.h>
#if __has_include(<ptrauth.h>)
#include <ptrauth.h>
#endif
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

static bool m2a_mkdir_p(const char *dir, mode_t leaf_mode) {
    if (!dir || dir[0] == '\0') {
        return false;
    }
    char buf[512];
    size_t len = strnlen(dir, sizeof(buf));
    if (len == 0u || len >= sizeof(buf)) {
        return false;
    }
    memcpy(buf, dir, len + 1u);
    while (len > 1u && buf[len - 1u] == '/') {
        buf[--len] = '\0';
    }
    for (char *p = buf + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            struct stat pst;
            if (stat(buf, &pst) == 0) {
                if (!S_ISDIR(pst.st_mode)) {
                    return false;
                }
            } else if (mkdir(buf, 0755) != 0 && errno != EEXIST) {
                return false;
            }
            *p = '/';
        }
    }
    struct stat lst;
    if (stat(buf, &lst) == 0) {
        return S_ISDIR(lst.st_mode);
    }
    if (mkdir(buf, leaf_mode) != 0 && errno != EEXIST) {
        return false;
    }
    return true;
}

static bool m2a_probe_cache_dir(const char *dir) {
    if (!m2a_mkdir_p(dir, 0700)) {
        return false;
    }
    struct stat st;
    if (lstat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return false;
    }
    if (st.st_uid != geteuid() || (st.st_mode & 0022u) != 0u) {
        return false;
    }
    char probe[560];
    int n = snprintf(probe, sizeof(probe), "%s/.m2a_probe.%d", dir, (int)getpid());
    if (n <= 0 || (size_t)n >= sizeof(probe)) {
        return false;
    }
    int fd = open(probe, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        return false;
    }
    close(fd);
    (void)unlink(probe);
    return true;
}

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

void m2a_plugin_note_gpu_write_bo(id<MTLDevice> dev, const struct m2a_bo *bo) {
    if (bo && (bo->flags & M2A_BO_GPU_READ_ONLY) != 0u) {
        m2a_plugin_diag_hit(dev, M2A_DIAG_WRITE_RO_BO, "WRITE_RO_BO",
                            bo->iova, bo->logical_size);
    }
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

atomic_int g_m2a_bb_cached = -1;
static pthread_once_t g_m2a_bb_once = PTHREAD_ONCE_INIT;
static bool           g_m2a_is_bb = false;
static void m2a_init_backboardd_flag(void) {
#ifdef __APPLE__
    const char *p = getprogname();
    g_m2a_is_bb = (p && strcmp(p, "backboardd") == 0);
#endif
    atomic_store_explicit(&g_m2a_bb_cached, g_m2a_is_bb ? 1 : 0, memory_order_relaxed);
}

bool m2a_plugin_is_backboardd_slow(void) {
    (void)pthread_once(&g_m2a_bb_once, m2a_init_backboardd_flag);
    return g_m2a_is_bb;
}

atomic_int g_m2a_bb_prof_cached = -1;
static pthread_once_t g_m2a_bb_prof_once = PTHREAD_ONCE_INIT;
static bool           g_m2a_bb_prof_enabled = false;
static void m2a_init_bb_prof_flag(void) {
#ifdef __APPLE__
    const char *env = getenv("M2A_BB_PROF");
    bool enabled = (env != NULL && env[0] != '\0' && env[0] != '0');
    if (!enabled) {
        char args[4096];
        memset(args, 0, sizeof(args));
        size_t sz = sizeof(args) - 1u;
        if (sysctlbyname("kern.bootargs", args, &sz, NULL, 0u) == 0) {
            static const char kKey[] = "m2a-bb-prof=";
            const size_t kLen = sizeof(kKey) - 1u;
            for (const char *at = args; (at = strstr(at, kKey)) != NULL; at += kLen) {
                if (at == args || at[-1] == ' ') {
                    enabled = (at[kLen] != '\0' && at[kLen] != '0' && at[kLen] != ' ');
                    break;
                }
            }
        }
    }
    g_m2a_bb_prof_enabled = enabled;
#endif
    atomic_store_explicit(&g_m2a_bb_prof_cached, g_m2a_bb_prof_enabled ? 1 : 0, memory_order_relaxed);
}

bool m2a_plugin_bb_prof_enabled_slow(void) {
    (void)pthread_once(&g_m2a_bb_prof_once, m2a_init_bb_prof_flag);
    return g_m2a_bb_prof_enabled;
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

bool m2a_plugin_copy_mirror_range_fast(struct m2a_bo *bo, const void *extPtr, uint64_t totalLen,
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
    memcpy((uint8_t *)dst + offset, (const uint8_t *)extPtr + offset, (size_t)len);
    m2a_bo_sync_cache(bo, offset, len, M2A_CACHE_CLEAN);
    return true;
}

bool m2a_plugin_copy_mirror_readback(struct m2a_bo *bo, void *extPtr, uint64_t totalLen) {
    if (!bo || !extPtr || totalLen == 0ULL || bo->logical_size == 0ULL) {
        return false;
    }
    uint64_t len = (totalLen < bo->logical_size) ? totalLen : bo->logical_size;
    void *src = m2a_bo_cpu_map(bo);
    if (!src) {
        return false;
    }
    m2a_bo_sync_cache(bo, 0ULL, len, M2A_CACHE_INVALIDATE);
    memcpy(extPtr, src, (size_t)len);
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

static dispatch_queue_t m2a_diag_log_queue(void) {
#ifdef __APPLE__
    static dispatch_once_t s_once;
    static dispatch_queue_t s_q = NULL;
    dispatch_once(&s_once, ^{
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
            DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
        s_q = dispatch_queue_create("com.m2a.diag.log", attr);
    });
    return s_q;
#else
    return NULL;
#endif
}

void m2a_plugin_send_log_notes_async(id<MTLDevice> dev, NSArray<NSString *> *lines) {
    if (!dev || !lines || [lines count] == 0u) {
        return;
    }
#ifdef __APPLE__
    dispatch_queue_t q = m2a_diag_log_queue();
    if (q) {
        id<MTLDevice> refDev = [(id)dev retain];
        NSArray<NSString *> *refLines = [lines copy];
        dispatch_async(q, ^{
            struct m2a_plugin_device_state *lst = m2a_plugin_device_state_for(refDev);
            if (lst && lst->core_dev) {
                for (NSString *s in refLines) {
                    const char *cstr = [s UTF8String];
                    if (cstr && cstr[0]) {
                        m2a_device_send_log_note(lst->core_dev, cstr);
                    }
                }
            }
            [refLines release];
            [(id)refDev release];
        });
        return;
    }
#endif
    struct m2a_plugin_device_state *lst = m2a_plugin_device_state_for(dev);
    if (lst && lst->core_dev) {
        for (NSString *s in lines) {
            const char *cstr = [s UTF8String];
            if (cstr && cstr[0]) {
                m2a_device_send_log_note(lst->core_dev, cstr);
            }
        }
    }
}

void m2a_plugin_send_log_note_async(id<MTLDevice> dev, const char *line) {
    if (!dev || !line || !line[0]) {
        return;
    }
#ifdef __APPLE__
    dispatch_queue_t q = m2a_diag_log_queue();
    if (q) {
        char *copy = strdup(line);
        if (copy) {
            id<MTLDevice> refDev = [(id)dev retain];
            dispatch_async(q, ^{
                struct m2a_plugin_device_state *lst = m2a_plugin_device_state_for(refDev);
                if (lst && lst->core_dev) {
                    m2a_device_send_log_note(lst->core_dev, copy);
                }
                free(copy);
                [(id)refDev release];
            });
            return;
        }
    }
#endif
    struct m2a_plugin_device_state *lst = m2a_plugin_device_state_for(dev);
    if (lst && lst->core_dev) {
        m2a_device_send_log_note(lst->core_dev, line);
    }
}

static dispatch_queue_t m2a_iosurf_trim_queue(void) {
#ifdef __APPLE__
    static dispatch_once_t s_once;
    static dispatch_queue_t s_q = NULL;
    dispatch_once(&s_once, ^{
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
            DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
        s_q = dispatch_queue_create("com.m2a.iosurf.trim", attr);
    });
    return s_q;
#else
    return NULL;
#endif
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

static uint64_t m2a_dev_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static atomic_uint g_m2a_bb_stall_logs = 0u;
static __thread uint64_t g_m2a_tls_res_ns = 0ULL;
static __thread const char *g_m2a_tls_top_op = "-";
static __thread uint64_t g_m2a_tls_top_ns = 0ULL;
static __thread uint32_t g_m2a_tls_res_cnt = 0u;

uint64_t m2a_plugin_tls_res_ns_get(void) {
    return g_m2a_tls_res_ns;
}

void m2a_plugin_tls_res_reset_cb(void) {
    g_m2a_tls_top_op = "-";
    g_m2a_tls_top_ns = 0ULL;
    g_m2a_tls_res_cnt = 0u;
}

void m2a_plugin_tls_res_top(const char **outOp, uint64_t *outMaxUs, uint32_t *outCnt) {
    if (outOp) {
        *outOp = g_m2a_tls_top_op ? g_m2a_tls_top_op : "-";
    }
    if (outMaxUs) {
        *outMaxUs = g_m2a_tls_top_ns / 1000ULL;
    }
    if (outCnt) {
        *outCnt = g_m2a_tls_res_cnt;
    }
}

static inline void m2a_tls_note_res(const char *op, uint64_t dtNs) {
    g_m2a_tls_res_ns += dtNs;
    g_m2a_tls_res_cnt++;
    if (dtNs > g_m2a_tls_top_ns) {
        g_m2a_tls_top_ns = dtNs;
        g_m2a_tls_top_op = op ? op : "?";
    }
}

void m2a_plugin_log_bb_stall(id<MTLDevice> dev, const char *op, uint64_t t0Ns, uint64_t sz, uint64_t threshUs) {
    if (!m2a_plugin_bb_prof_enabled()) {
        return;
    }
    struct m2a_plugin_device_state *st = dev ? m2a_plugin_device_state_for(dev) : NULL;
    if (!st || !st->core_dev || t0Ns == 0ULL || st->bo_pool_max_bytes < (512ULL * 1024ULL * 1024ULL)) {
        return;
    }
    uint64_t nowNs = m2a_dev_now_ns();
    if (nowNs < 75ULL * 1000000000ULL || nowNs <= t0Ns) {
        return;
    }
    uint64_t dtNs = nowNs - t0Ns;
    m2a_tls_note_res(op, dtNs);
    uint64_t us = dtNs / 1000ULL;
    if (us >= threshUs &&
        atomic_fetch_add_explicit(&g_m2a_bb_stall_logs, 1u, memory_order_relaxed) < 128u) {
        char line[96];
        const char *pname = getprogname();
        snprintf(line, sizeof(line), "M2A_BB_STALL prog=%.12s op=%s us=%llu sz=%llu",
                 pname ? pname : "?", op ? op : "?", (unsigned long long)us, (unsigned long long)sz);
        m2a_plugin_send_log_note_async(dev, line);
    }
}

static void m2a_maybe_log_bb_stall_sid(struct m2a_plugin_device_state *st,
                                       const char *op, uint64_t t0Ns, uint64_t sz, uint32_t sid) {
    if (!m2a_plugin_bb_prof_enabled() || !st || !st->core_dev || t0Ns == 0ULL) {
        return;
    }
    uint64_t nowNs = m2a_dev_now_ns();
    if (nowNs < 75ULL * 1000000000ULL || nowNs <= t0Ns) {
        return;
    }
    uint64_t dtNs = nowNs - t0Ns;
    m2a_tls_note_res(op, dtNs);
    uint64_t us = dtNs / 1000ULL;
    if (us >= 2000ULL &&
        atomic_fetch_add_explicit(&g_m2a_bb_stall_logs, 1u, memory_order_relaxed) < 128u) {
        char line[112];
        const char *pname = getprogname();
        snprintf(line, sizeof(line), "M2A_BB_STALL prog=%.12s op=%s us=%llu sz=%llu sid=%u",
                 pname ? pname : "?", op, (unsigned long long)us, (unsigned long long)sz, (unsigned)sid);
        m2a_device_send_log_note(st->core_dev, line);
    }
}

static void m2a_maybe_log_bb_stall(struct m2a_plugin_device_state *st,
                                   const char *op, uint64_t t0Ns, uint64_t sz) {
    m2a_maybe_log_bb_stall_sid(st, op, t0Ns, sz, 0u);
}

static void m2a_iosurf_release_entries_async(struct m2a_iosurface_cache_entry *entries, uint32_t count) {
    if (!entries || count == 0u) {
        if (entries) {
            free(entries);
        }
        return;
    }
#ifdef __APPLE__
    dispatch_queue_t q = m2a_iosurf_trim_queue();
    if (q) {
        dispatch_async(q, ^{
            m2a_iosurf_release_entries(entries, count);
        });
        return;
    }
#endif
    m2a_iosurf_release_entries(entries, count);
}

static void m2a_iosurf_trim_state_ex(struct m2a_plugin_device_state *st, bool dropAll, bool ignoreAge) {
    if (!st) {
        return;
    }
    const bool isBigPool = (st->bo_pool_max_bytes >= (512ULL * 1024ULL * 1024ULL));
    const bool trackStall = isBigPool && m2a_plugin_bb_prof_enabled();
    uint64_t trimT0 = trackStall ? m2a_dev_now_ns() : 0ULL;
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
        uint64_t cacheLimitBytes = st->surface_cache_max_bytes
                                       ? st->surface_cache_max_bytes
                                       : M2A_IOSURF_CACHE_MAX_BYTES;
        uint32_t cacheLimitEntries = st->surface_cache_max_entries
                                         ? st->surface_cache_max_entries
                                         : M2A_IOSURF_CACHE_MAX_ENTRIES;
        bool underHalf = (!ignoreAge &&
                          st->surface_cache_bytes <= (cacheLimitBytes >> 1) &&
                          st->surface_cache_count <= (cacheLimitEntries >> 1));
        uint64_t idleAgeNs = isBigPool ? 60000000000ULL : 4000000000ULL;
        uint64_t nowNs = underHalf ? m2a_dev_now_ns() : 0ULL;
        uint32_t i = 0u;
        while (i < st->surface_cache_count) {
            if (m2a_iosurf_entry_is_dead(&st->surface_cache[i]) &&
                (!underHalf ||
                 (nowNs > st->surface_cache[i].last_used_ns &&
                  (nowNs - st->surface_cache[i].last_used_ns) >= idleAgeNs)) &&
                m2a_iosurf_append_evicted(&evicted, &evCount, &evCap, &st->surface_cache[i])) {
                st->surface_cache_bytes -= st->surface_cache[i].alloc_bytes;
                st->surface_cache[i] = st->surface_cache[--st->surface_cache_count];
                continue;
            }
            i++;
        }
    }
    pthread_mutex_unlock(&st->surface_cache_lock);

    if (evCount > 0u) {
        atomic_fetch_add_explicit(&st->surface_cache_evicts, (uint64_t)evCount, memory_order_relaxed);
    }
    if (!dropAll && trackStall && evCount > 0u) {
        m2a_iosurf_release_entries_async(evicted, evCount);
    } else {
        m2a_iosurf_release_entries(evicted, evCount);
    }
    if (trackStall) {
        m2a_maybe_log_bb_stall(st, "trim", trimT0, (uint64_t)evCount);
    }
}

static void m2a_iosurf_trim_state(struct m2a_plugin_device_state *st, bool dropAll) {
    m2a_iosurf_trim_state_ex(st, dropAll, false);
}

void m2a_plugin_trim_iosurface_cache(id<MTLDevice> dev, bool dropAll) {
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(dev);
    m2a_iosurf_trim_state(st, dropAll);
}

void m2a_plugin_note_daemon_activity(id<MTLDevice> dev) {
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(dev);
    if (!st || !st->idle_trim_timer) {
        return;
    }
#ifdef __APPLE__
    atomic_store_explicit(&st->idle_trim_last_ns, m2a_dev_now_ns(), memory_order_release);
    if (!atomic_exchange_explicit(&st->idle_trim_armed, true, memory_order_acq_rel)) {
        dispatch_source_set_timer((dispatch_source_t)st->idle_trim_timer,
                                  dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1500ULL * NSEC_PER_MSEC)),
                                  DISPATCH_TIME_FOREVER, 200ULL * NSEC_PER_MSEC);
    }
#endif
}

#define M2A_PSO_SLAB_BYTES 65536ULL

static bool alloc_pso_state_locked(struct m2a_plugin_device_state *st,
                                   const uint32_t *words, uint32_t dwords,
                                   struct m2a_bo **outBO, uint64_t *outIOVA) {
    if (!st || !st->core_dev || !words || dwords == 0u || !outBO || !outIOVA) {
        return false;
    }
    uint64_t rawBytes = (uint64_t)dwords * 4ULL;
    uint64_t alignedBytes = (rawBytes + 63ULL) & ~63ULL;
    if (alignedBytes > M2A_PSO_SLAB_BYTES) {
        return false;
    }

    struct m2a_bo *slab =
        (st->pso_slab_count > 0u) ? st->pso_slabs[st->pso_slab_count - 1u] : NULL;
    if (!slab || st->pso_slab_used + alignedBytes > slab->logical_size) {
        struct m2a_bo *newSlab = NULL;
        if (m2a_bo_alloc(st->core_dev, M2A_PSO_SLAB_BYTES,
                         M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC,
                         true, &newSlab) != M2A_OK || !newSlab) {
            return false;
        }
        if (st->pso_slab_count == st->pso_slab_cap) {
            uint32_t nextCap = st->pso_slab_cap ? (st->pso_slab_cap * 2u) : 8u;
            struct m2a_bo **grown =
                (struct m2a_bo **)realloc(st->pso_slabs, (size_t)nextCap * sizeof(*grown));
            if (!grown) {
                m2a_bo_release(newSlab);
                return false;
            }
            st->pso_slabs = grown;
            st->pso_slab_cap = nextCap;
        }
        st->pso_slabs[st->pso_slab_count++] = newSlab;
        st->pso_slab_used = 0ULL;
        slab = newSlab;
    }

    uint64_t off = st->pso_slab_used;
    void *mapped = m2a_bo_cpu_map(slab);
    if (!mapped) {
        return false;
    }
    memcpy((uint8_t *)mapped + off, words, (size_t)rawBytes);
    st->pso_slab_used = off + alignedBytes;

    m2a_bo_sync_cache(slab, off, alignedBytes, M2A_CACHE_CLEAN);
    *outBO = slab;
    *outIOVA = slab->iova + off;
    return true;
}

bool m2a_plugin_alloc_pso_state(id<MTLDevice> dev, const uint32_t *words, uint32_t dwords,
                                struct m2a_bo **outBO, uint64_t *outIOVA) {
    if (outBO) {
        *outBO = NULL;
    }
    if (outIOVA) {
        *outIOVA = 0ULL;
    }
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(dev);
    if (!st) {
        return false;
    }
    pthread_mutex_lock(&st->pso_slab_lock);
    bool ok = alloc_pso_state_locked(st, words, dwords, outBO, outIOVA);
    pthread_mutex_unlock(&st->pso_slab_lock);
    return ok;
}

static bool alloc_cso_state_locked(struct m2a_plugin_device_state *st,
                                   const uint32_t *words, uint32_t dwords,
                                   struct m2a_bo **outBO, uint64_t *outIOVA,
                                   uint32_t *outDwords) {
    if (outDwords) {
        *outDwords = 0u;
    }
    if (!st || !st->core_dev || !words || dwords == 0u) {
        return false;
    }
    uint32_t xlat[1024];
    const struct m2a_chip_info *chip = m2a_device_chip_info(st->core_dev);
    uint32_t nwords = adreno_translate_cso_blob(
        chip, words, dwords, xlat, (uint32_t)(sizeof(xlat) / sizeof(xlat[0])));
    if (nwords == 0u) {
        return false;
    }
    if (!alloc_pso_state_locked(st, xlat, nwords, outBO, outIOVA)) {
        return false;
    }
    if (outDwords) {
        *outDwords = nwords;
    }
    return true;
}

bool m2a_plugin_alloc_cso_state(id<MTLDevice> dev, const uint32_t *words, uint32_t dwords,
                                struct m2a_bo **outBO, uint64_t *outIOVA, uint32_t *outDwords) {
    if (outBO) {
        *outBO = NULL;
    }
    if (outIOVA) {
        *outIOVA = 0ULL;
    }
    if (outDwords) {
        *outDwords = 0u;
    }
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(dev);
    if (!st) {
        return false;
    }
    pthread_mutex_lock(&st->pso_slab_lock);
    bool ok = alloc_cso_state_locked(st, words, dwords, outBO, outIOVA, outDwords);
    pthread_mutex_unlock(&st->pso_slab_lock);
    return ok;
}

void m2a_plugin_ensure_default_csos(id<MTLDevice> dev, struct m2a_plugin_device_state *st) {
    if (!st) {
        st = m2a_plugin_device_state_for(dev);
    }
    if (!st || atomic_load_explicit(&st->default_csos_ready, memory_order_acquire)) {
        return;
    }

    struct a7xx_depth_stencil_cso dsCSO;
    struct a7xx_depth_stencil_desc dsd;
    memset(&dsd, 0, sizeof(dsd));
    dsd.depth_compare_op = A7XX_CMP_ALWAYS;
    (void)a7xx_depth_stencil_cso_bake(&dsCSO, &dsd);

    struct a7xx_blend_cso blendCSO;
    struct a7xx_blend_desc bd;
    memset(&bd, 0, sizeof(bd));
    bd.mrt_count = 1u;
    bd.sample_mask = 0xffffu;
    bd.attachments[0].write_mask = 0xfu;
    (void)a7xx_blend_cso_bake(&blendCSO, &bd);

    struct a7xx_vertex_input_cso viCSO;
    struct a7xx_vertex_input_desc vid;
    memset(&vid, 0, sizeof(vid));
    (void)a7xx_vertex_input_cso_bake(&viCSO, &vid);

    struct a7xx_rasterizer_cso rastCSO;
    struct a7xx_rasterizer_desc rd;
    memset(&rd, 0, sizeof(rd));
    rd.front_cw = true; /* Metal default frontFacingWinding is MTLWindingClockwise. */
    rd.cull_mode = A7XX_CULL_NONE;
    rd.polygon_mode = A7XX_POLY_FILL;
    rd.depth_clip_enable = true;
    rd.line_width = 1.0f;
    (void)a7xx_rasterizer_cso_bake(&rastCSO, &rd);

    pthread_mutex_lock(&st->pso_slab_lock);
    if (!atomic_load_explicit(&st->default_csos_ready, memory_order_relaxed)) {
        st->default_ds_cso = dsCSO;
        if (st->default_ds_cso.pm4_dwords > 0u) {
            (void)alloc_cso_state_locked(st, st->default_ds_cso.pm4_blob,
                                         st->default_ds_cso.pm4_dwords,
                                         &st->default_ds_cso.state_bo,
                                         &st->default_ds_cso.state_iova,
                                         &st->default_ds_cso.state_dwords);
        }
        st->default_blend_cso = blendCSO;
        if (st->default_blend_cso.pm4_dwords > 0u) {
            (void)alloc_cso_state_locked(st, st->default_blend_cso.pm4_blob,
                                         st->default_blend_cso.pm4_dwords,
                                         &st->default_blend_cso.state_bo,
                                         &st->default_blend_cso.state_iova,
                                         &st->default_blend_cso.state_dwords);
        }
        st->default_vi_cso = viCSO;
        if (st->default_vi_cso.pm4_dwords > 0u) {
            (void)alloc_cso_state_locked(st, st->default_vi_cso.pm4_blob,
                                         st->default_vi_cso.pm4_dwords,
                                         &st->default_vi_cso.state_bo,
                                         &st->default_vi_cso.state_iova,
                                         &st->default_vi_cso.state_dwords);
        }
        st->default_rast_cso = rastCSO;
        if (st->default_rast_cso.pm4_dwords > 0u) {
            (void)alloc_cso_state_locked(st, st->default_rast_cso.pm4_blob,
                                         st->default_rast_cso.pm4_dwords,
                                         &st->default_rast_cso.state_bo,
                                         &st->default_rast_cso.state_iova,
                                         &st->default_rast_cso.state_dwords);
        }
        atomic_store_explicit(&st->default_csos_ready, true, memory_order_release);
    }
    pthread_mutex_unlock(&st->pso_slab_lock);
}

m2a_status_t m2a_plugin_import_iosurface_cached(id<MTLDevice> dev, IOSurfaceRef surf,
                                                BOOL needsWrite, struct m2a_bo **outBO) {
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(dev);
    if (!st || !st->core_dev || !surf || !outBO) {
        return M2A_ERR_INVALID_ARG;
    }
    *outBO = NULL;

    uint32_t sid = IOSurfaceGetID(surf);
    if (sid == 0u) {
        atomic_fetch_add_explicit(&st->surface_cache_sid0, 1u, memory_order_relaxed);
    }
    uint64_t allocBytes = (uint64_t)IOSurfaceGetAllocSize(surf);
    void *base = m2a_iosurf_read_base(surf);
    uintptr_t baseAddr = (uintptr_t)base;
    bool reqWrite = (needsWrite != NO);
    const bool trackStall = m2a_plugin_bb_prof_enabled() && (st->bo_pool_max_bytes >= (512ULL * 1024ULL * 1024ULL));
    uint64_t impT0 = trackStall ? m2a_dev_now_ns() : 0ULL;
    bool cacheable = (base != NULL && allocBytes > 0ULL &&
                      allocBytes <= (st->surface_cache_max_bytes
                                         ? st->surface_cache_max_bytes
                                         : M2A_IOSURF_CACHE_MAX_BYTES));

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
                    e->last_used_ns = m2a_dev_now_ns();
                    struct m2a_bo *hitBo = m2a_bo_retain(e->bo);
                    bool needSync = (e->writable || reqWrite) && (allocBytes <= (12ULL * 1024ULL * 1024ULL));
                    atomic_fetch_add_explicit(&st->surface_cache_hits, 1u, memory_order_relaxed);
                    pthread_mutex_unlock(&st->surface_cache_lock);
                    if (needSync && hitBo && hitBo->alloc_size > 0ULL) {
                        m2a_bo_sync_cache(hitBo, 0ULL, hitBo->alloc_size, M2A_CACHE_CLEAN);
                    }
                    *outBO = hitBo;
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

    if (evCount > 0u) {
        atomic_fetch_add_explicit(&st->surface_cache_evicts, (uint64_t)evCount, memory_order_relaxed);
        m2a_iosurf_release_entries(evicted, evCount);
        evicted = NULL;
        evCount = 0u;
        evCap = 0u;
    }

    atomic_fetch_add_explicit(&st->surface_cache_misses, 1u, memory_order_relaxed);

    /* Always try RW import first: Metal allows blit/view writes to ShaderRead IOSurfaces,
     * and RO SMMU mapping triggers PF (fsr=0x80000408) if the GPU writes to it later. */
    bool actualWritable = true;
    uint32_t iosFlags = M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED;
    uint64_t impBytes = allocBytes;
    struct m2a_bo *bo = NULL;
    m2a_status_t impSt = m2a_ios_import_iosurface(st->core_dev, sid, (void *)surf,
                                                  0u, impBytes, iosFlags, &bo);
    if (impSt == M2A_ERR_IO) {
        uint64_t retryT0 = trackStall ? m2a_dev_now_ns() : 0ULL;
        /* Fallback when an existing aliasClass or unretired RO mapping collides in NativeAdrenoVm. */
        (void)m2a_bo_pool_drain_deferred(st->core_dev, true);
        actualWritable = true;
        bo = NULL;
        impSt = m2a_ios_import_iosurface(st->core_dev, sid, (void *)surf,
                                         0u, impBytes,
                                         M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, &bo);
        if (trackStall && retryT0 > 0ULL) {
            uint64_t rNow = m2a_dev_now_ns();
            uint64_t rUs = (rNow > retryT0) ? ((rNow - retryT0) / 1000ULL) : 0ULL;
            if (rUs >= 1000ULL &&
                atomic_fetch_add_explicit(&g_m2a_bb_stall_logs, 1u, memory_order_relaxed) < 48u) {
                char rline[96];
                const char *pname = getprogname();
                snprintf(rline, sizeof(rline), "M2A_BB_STALL prog=%.12s op=imp_retry us=%llu sz=%llu",
                         pname ? pname : "?", (unsigned long long)rUs, (unsigned long long)allocBytes);
                m2a_plugin_send_log_note_async(dev, rline);
            }
        }
    }
    if ((impSt != M2A_OK || !bo) && !reqWrite) {
        actualWritable = false;
        bo = NULL;
        impSt = m2a_ios_import_iosurface(st->core_dev, sid, (void *)surf,
                                         0u, impBytes,
                                         M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, &bo);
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
                .last_used_ns = m2a_dev_now_ns(),
            };
            st->surface_cache_bytes += allocBytes;

            uint64_t cacheLimitBytes = st->surface_cache_max_bytes
                                           ? st->surface_cache_max_bytes
                                           : M2A_IOSURF_CACHE_MAX_BYTES;
            uint32_t cacheLimitEntries = st->surface_cache_max_entries
                                             ? st->surface_cache_max_entries
                                             : M2A_IOSURF_CACHE_MAX_ENTRIES;
            if (st->surface_cache_count > cacheLimitEntries ||
                st->surface_cache_bytes > cacheLimitBytes) {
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
            while ((st->surface_cache_count > cacheLimitEntries ||
                    st->surface_cache_bytes > cacheLimitBytes) &&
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

        if (evCount > 0u) {
            atomic_fetch_add_explicit(&st->surface_cache_evicts, (uint64_t)evCount, memory_order_relaxed);
        }
        if (trackStall && evCount > 0u) {
            m2a_iosurf_release_entries_async(evicted, evCount);
        } else {
            m2a_iosurf_release_entries(evicted, evCount);
        }
    }

    if (trackStall) {
        m2a_maybe_log_bb_stall_sid(st, "imp", impT0, allocBytes, sid);
    }
    *outBO = bo;
    return M2A_OK;
}

m2a_status_t m2a_plugin_acquire_unaligned_ios_shadow(id<MTLDevice> dev,
                                                     IOSurfaceRef iosurface,
                                                     uint32_t plane,
                                                     uint32_t aligned_pitch,
                                                     uint64_t total_bytes,
                                                     struct m2a_unaligned_ios_shadow_entry **out_entry) {
    if (!out_entry) {
        return M2A_ERR_INVALID_ARG;
    }
    *out_entry = NULL;
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(dev);
    if (!st || !st->core_dev || !iosurface || total_bytes == 0ULL) {
        return M2A_ERR_INVALID_ARG;
    }

    uint32_t sid = (uint32_t)IOSurfaceGetID(iosurface);
    bool is_ptr = (sid == 0u);
    uintptr_t key = is_ptr ? (uintptr_t)iosurface : (uintptr_t)sid;

    pthread_mutex_lock(&st->unaligned_shadow_lock);
    for (uint32_t i = 0u; i < st->unaligned_shadow_count; i++) {
        struct m2a_unaligned_ios_shadow_entry *e = st->unaligned_shadows[i];
        if (e && e->key == key && e->is_ptr_key == is_ptr &&
            e->plane == plane && e->aligned_pitch == aligned_pitch &&
            total_bytes <= e->total_bytes) {
            e->refcnt++;
            *out_entry = e;
            pthread_mutex_unlock(&st->unaligned_shadow_lock);
            return M2A_OK;
        }
    }
    pthread_mutex_unlock(&st->unaligned_shadow_lock);

    struct m2a_bo *bo = NULL;
    m2a_status_t stAlloc = m2a_bo_alloc(st->core_dev, total_bytes,
                                        M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED,
                                        true, &bo);
    if (stAlloc != M2A_OK || !bo) {
        return stAlloc != M2A_OK ? stAlloc : M2A_ERR_NO_MEM;
    }

    pthread_mutex_lock(&st->unaligned_shadow_lock);
    for (uint32_t i = 0u; i < st->unaligned_shadow_count; i++) {
        struct m2a_unaligned_ios_shadow_entry *e = st->unaligned_shadows[i];
        if (e && e->key == key && e->is_ptr_key == is_ptr &&
            e->plane == plane && e->aligned_pitch == aligned_pitch &&
            total_bytes <= e->total_bytes) {
            e->refcnt++;
            *out_entry = e;
            pthread_mutex_unlock(&st->unaligned_shadow_lock);
            m2a_bo_release(bo);
            return M2A_OK;
        }
    }

    if (st->unaligned_shadow_count >= st->unaligned_shadow_cap) {
        uint32_t next_cap = st->unaligned_shadow_cap ? st->unaligned_shadow_cap * 2u : 32u;
        struct m2a_unaligned_ios_shadow_entry **grown =
            (struct m2a_unaligned_ios_shadow_entry **)realloc(
                st->unaligned_shadows,
                (size_t)next_cap * sizeof(struct m2a_unaligned_ios_shadow_entry *));
        if (!grown) {
            pthread_mutex_unlock(&st->unaligned_shadow_lock);
            m2a_bo_release(bo);
            return M2A_ERR_NO_MEM;
        }
        st->unaligned_shadows = grown;
        st->unaligned_shadow_cap = next_cap;
    }

    struct m2a_unaligned_ios_shadow_entry *entry =
        (struct m2a_unaligned_ios_shadow_entry *)calloc(1u, sizeof(*entry));
    if (!entry) {
        pthread_mutex_unlock(&st->unaligned_shadow_lock);
        m2a_bo_release(bo);
        return M2A_ERR_NO_MEM;
    }
    entry->key = key;
    entry->is_ptr_key = is_ptr;
    entry->plane = plane;
    entry->aligned_pitch = aligned_pitch;
    entry->total_bytes = total_bytes;
    entry->bo = bo;
    pthread_mutex_init(&entry->io_lock, NULL);
    entry->refcnt = 1u;
    st->unaligned_shadows[st->unaligned_shadow_count++] = entry;
    *out_entry = entry;
    pthread_mutex_unlock(&st->unaligned_shadow_lock);
    return M2A_OK;
}

void m2a_plugin_release_unaligned_ios_shadow(id<MTLDevice> dev,
                                             struct m2a_unaligned_ios_shadow_entry *entry) {
    if (!entry) {
        return;
    }
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(dev);
    if (!st) {
        return;
    }
    bool destroy = false;
    pthread_mutex_lock(&st->unaligned_shadow_lock);
    if (entry->refcnt > 0u) {
        entry->refcnt--;
    }
    if (entry->refcnt == 0u) {
        for (uint32_t i = 0u; i < st->unaligned_shadow_count; i++) {
            if (st->unaligned_shadows[i] == entry) {
                st->unaligned_shadows[i] = st->unaligned_shadows[--st->unaligned_shadow_count];
                break;
            }
        }
        destroy = true;
    }
    pthread_mutex_unlock(&st->unaligned_shadow_lock);
    if (destroy) {
        pthread_mutex_destroy(&entry->io_lock);
        if (entry->bo) {
            m2a_bo_release(entry->bo);
        }
        free(entry);
    }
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
            m2a_plugin_send_log_note_async(dev, line);
            break;
        }
        cur = (uint32_t)expected;
    }
}

void m2a_plugin_maybe_log_bo_stat(id<MTLDevice> dev) {
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(dev);
    if (!st || !st->core_dev) {
        return;
    }
    uint64_t nowNs = m2a_dev_now_ns();
    uint64_t prev = (uint64_t)atomic_load_explicit(&st->bo_stat_last_ns, memory_order_relaxed);
    if (prev == 0ULL) {
        uint_fast64_t expected = 0u;
        (void)atomic_compare_exchange_strong_explicit(&st->bo_stat_last_ns, &expected,
                                                      (uint_fast64_t)nowNs,
                                                      memory_order_acq_rel, memory_order_relaxed);
        return;
    }
    if (nowNs <= prev || (nowNs - prev) < 8000000000ULL) {
        return;
    }
    uint_fast64_t expected = (uint_fast64_t)prev;
    if (!atomic_compare_exchange_strong_explicit(&st->bo_stat_last_ns, &expected,
                                                 (uint_fast64_t)nowNs,
                                                 memory_order_acq_rel, memory_order_relaxed)) {
        return;
    }

    uint64_t cur_ic_hit = (uint64_t)atomic_load_explicit(&st->surface_cache_hits, memory_order_relaxed);
    uint64_t cur_ic_miss = (uint64_t)atomic_load_explicit(&st->surface_cache_misses, memory_order_relaxed);
    uint64_t cur_evict = (uint64_t)atomic_load_explicit(&st->surface_cache_evicts, memory_order_relaxed);
    uint64_t cur_nc_cnt = (uint64_t)atomic_load_explicit(&st->nocopy_import_cnt, memory_order_relaxed);
    uint64_t cur_nc_kib = (uint64_t)atomic_load_explicit(&st->nocopy_import_kib, memory_order_relaxed);
    uint64_t cur_nm_cnt = (uint64_t)atomic_load_explicit(&st->nocopy_mirror_cnt, memory_order_relaxed);
    uint64_t cur_nm_kib = (uint64_t)atomic_load_explicit(&st->nocopy_mirror_kib, memory_order_relaxed);
    uint64_t cur_fb_cnt = (uint64_t)atomic_load_explicit(&st->iosurf_fallback_cnt, memory_order_relaxed);
    uint64_t cur_ms_cnt = (uint64_t)atomic_load_explicit(&st->mirror_sync_cnt, memory_order_relaxed);
    uint64_t cur_ms_kib = (uint64_t)atomic_load_explicit(&st->mirror_sync_kib, memory_order_relaxed);
    uint64_t cur_ms_rs_cnt = (uint64_t)atomic_load_explicit(&st->mirror_sync_rs_cnt, memory_order_relaxed);
    uint64_t cur_mp_cnt = (uint64_t)atomic_load_explicit(&st->mirror_promote_cnt, memory_order_relaxed);
    uint64_t cur_mp_kib = (uint64_t)atomic_load_explicit(&st->mirror_promote_kib, memory_order_relaxed);
    struct m2a_bo_pool_stats bps;
    memset(&bps, 0, sizeof(bps));
    m2a_bo_pool_get_stats(st->core_dev, &bps);

    struct m2a_ios_transport_stats iosStats;
    memset(&iosStats, 0, sizeof(iosStats));
    bool hasIosStats = (st->transport_ctx != NULL &&
                        m2a_ios_adreno_get_stats(st->transport_ctx, &iosStats) == M2A_OK);

    uint64_t prev_ic_hit = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_ic_hit, (uint_fast64_t)cur_ic_hit, memory_order_relaxed);
    uint64_t prev_ic_miss = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_ic_miss, (uint_fast64_t)cur_ic_miss, memory_order_relaxed);
    uint64_t prev_evict = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_evict, (uint_fast64_t)cur_evict, memory_order_relaxed);
    uint64_t prev_nc_cnt = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_nc_cnt, (uint_fast64_t)cur_nc_cnt, memory_order_relaxed);
    uint64_t prev_nc_kib = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_nc_kib, (uint_fast64_t)cur_nc_kib, memory_order_relaxed);
    uint64_t prev_nm_cnt = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_nm_cnt, (uint_fast64_t)cur_nm_cnt, memory_order_relaxed);
    uint64_t prev_nm_kib = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_nm_kib, (uint_fast64_t)cur_nm_kib, memory_order_relaxed);
    uint64_t prev_fb_cnt = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_fb_cnt, (uint_fast64_t)cur_fb_cnt, memory_order_relaxed);
    uint64_t prev_ms_cnt = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_ms_cnt, (uint_fast64_t)cur_ms_cnt, memory_order_relaxed);
    uint64_t prev_ms_kib = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_ms_kib, (uint_fast64_t)cur_ms_kib, memory_order_relaxed);
    uint64_t prev_ms_rs_cnt = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_ms_rs_cnt, (uint_fast64_t)cur_ms_rs_cnt, memory_order_relaxed);
    uint64_t prev_mp_cnt = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_mp_cnt, (uint_fast64_t)cur_mp_cnt, memory_order_relaxed);
    uint64_t prev_mp_kib = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_mp_kib, (uint_fast64_t)cur_mp_kib, memory_order_relaxed);
    uint64_t prev_bp_hit = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_bp_hit, (uint_fast64_t)bps.hit_count, memory_order_relaxed);
    uint64_t prev_bp_miss = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_bp_miss, (uint_fast64_t)bps.miss_count, memory_order_relaxed);

    uint64_t d_ic_hit = (cur_ic_hit >= prev_ic_hit) ? (cur_ic_hit - prev_ic_hit) : 0ULL;
    uint64_t d_ic_miss = (cur_ic_miss >= prev_ic_miss) ? (cur_ic_miss - prev_ic_miss) : 0ULL;
    uint64_t d_evict = (cur_evict >= prev_evict) ? (cur_evict - prev_evict) : 0ULL;
    uint64_t d_nc_cnt = (cur_nc_cnt >= prev_nc_cnt) ? (cur_nc_cnt - prev_nc_cnt) : 0ULL;
    uint64_t d_nc_kib = (cur_nc_kib >= prev_nc_kib) ? (cur_nc_kib - prev_nc_kib) : 0ULL;
    uint64_t d_nm_cnt = (cur_nm_cnt >= prev_nm_cnt) ? (cur_nm_cnt - prev_nm_cnt) : 0ULL;
    uint64_t d_nm_kib = (cur_nm_kib >= prev_nm_kib) ? (cur_nm_kib - prev_nm_kib) : 0ULL;
    uint64_t d_fb_cnt = (cur_fb_cnt >= prev_fb_cnt) ? (cur_fb_cnt - prev_fb_cnt) : 0ULL;
    uint64_t d_ms_cnt = (cur_ms_cnt >= prev_ms_cnt) ? (cur_ms_cnt - prev_ms_cnt) : 0ULL;
    uint64_t d_ms_kib = (cur_ms_kib >= prev_ms_kib) ? (cur_ms_kib - prev_ms_kib) : 0ULL;
    uint64_t d_ms_rs_cnt = (cur_ms_rs_cnt >= prev_ms_rs_cnt) ? (cur_ms_rs_cnt - prev_ms_rs_cnt) : 0ULL;
    uint64_t d_mp_cnt = (cur_mp_cnt >= prev_mp_cnt) ? (cur_mp_cnt - prev_mp_cnt) : 0ULL;
    uint64_t d_mp_kib = (cur_mp_kib >= prev_mp_kib) ? (cur_mp_kib - prev_mp_kib) : 0ULL;
    uint64_t d_bp_hit = (bps.hit_count >= prev_bp_hit) ? (bps.hit_count - prev_bp_hit) : 0ULL;
    uint64_t d_bp_miss = (bps.miss_count >= prev_bp_miss) ? (bps.miss_count - prev_bp_miss) : 0ULL;
    uint64_t prev_cs_skip = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_cs_skip, (uint_fast64_t)iosStats.iosurf_clean_skip_count, memory_order_relaxed);
    uint64_t prev_cs_run = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_cs_run, (uint_fast64_t)iosStats.iosurf_clean_run_count, memory_order_relaxed);
    uint64_t prev_cs_kib = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_cs_kib, (uint_fast64_t)iosStats.iosurf_clean_kib, memory_order_relaxed);
    uint64_t prev_nc_run = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_nc_run, (uint_fast64_t)iosStats.nocopy_clean_run_count, memory_order_relaxed);
    uint64_t prev_nc_cs_kib = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_nc_cs_kib, (uint_fast64_t)iosStats.nocopy_clean_kib, memory_order_relaxed);
    uint64_t prev_ro_skip = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_ro_skip, (uint_fast64_t)iosStats.nocopy_ro_skip_count, memory_order_relaxed);
    uint64_t prev_ro_skip_kib = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_ro_skip_kib, (uint_fast64_t)iosStats.nocopy_ro_skip_kib, memory_order_relaxed);
    uint64_t prev_sro_cnt = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_sro_cnt, (uint_fast64_t)iosStats.nocopy_sro_clean_count, memory_order_relaxed);
    uint64_t prev_sro_kib = (uint64_t)atomic_exchange_explicit(&st->bo_stat_prev_sro_kib, (uint_fast64_t)iosStats.nocopy_sro_clean_kib, memory_order_relaxed);
    uint64_t d_cs_skip = hasIosStats && (iosStats.iosurf_clean_skip_count >= prev_cs_skip) ? (iosStats.iosurf_clean_skip_count - prev_cs_skip) : 0ULL;
    uint64_t d_cs_run = hasIosStats && (iosStats.iosurf_clean_run_count >= prev_cs_run) ? (iosStats.iosurf_clean_run_count - prev_cs_run) : 0ULL;
    uint64_t d_cs_kib = hasIosStats && (iosStats.iosurf_clean_kib >= prev_cs_kib) ? (iosStats.iosurf_clean_kib - prev_cs_kib) : 0ULL;
    uint64_t d_nc_run = hasIosStats && (iosStats.nocopy_clean_run_count >= prev_nc_run) ? (iosStats.nocopy_clean_run_count - prev_nc_run) : 0ULL;
    uint64_t d_nc_cs_kib = hasIosStats && (iosStats.nocopy_clean_kib >= prev_nc_cs_kib) ? (iosStats.nocopy_clean_kib - prev_nc_cs_kib) : 0ULL;
    uint64_t d_ro_skip = hasIosStats && (iosStats.nocopy_ro_skip_count >= prev_ro_skip) ? (iosStats.nocopy_ro_skip_count - prev_ro_skip) : 0ULL;
    uint64_t d_ro_skip_kib = hasIosStats && (iosStats.nocopy_ro_skip_kib >= prev_ro_skip_kib) ? (iosStats.nocopy_ro_skip_kib - prev_ro_skip_kib) : 0ULL;
    uint64_t d_sro_cnt = hasIosStats && (iosStats.nocopy_sro_clean_count >= prev_sro_cnt) ? (iosStats.nocopy_sro_clean_count - prev_sro_cnt) : 0ULL;
    uint64_t d_sro_kib = hasIosStats && (iosStats.nocopy_sro_clean_kib >= prev_sro_kib) ? (iosStats.nocopy_sro_clean_kib - prev_sro_kib) : 0ULL;
    (void)d_cs_run;
    (void)d_cs_kib;

    if ((d_ic_miss + d_nc_cnt + d_nm_cnt + d_fb_cnt + d_ms_cnt + d_mp_cnt + d_bp_miss) >= 20ULL) {
#ifdef __APPLE__
        const char *pname = getprogname();
#else
        const char *pname = "linux";
#endif
        char line[256];
        snprintf(line, sizeof(line),
                 "M2A_BO_STAT prog=%.16s ic=%llu/%llu ev=%llu nc=%llu/%lluK nm=%llu/%lluK ms=%llu/%lluK mp=%llu/%lluK rs=%llu bp=%llu/%llu pc=%u",
                 pname ? pname : "?",
                 (unsigned long long)d_ic_hit, (unsigned long long)d_ic_miss,
                 (unsigned long long)d_evict,
                 (unsigned long long)d_nc_cnt, (unsigned long long)d_nc_kib,
                 (unsigned long long)d_nm_cnt, (unsigned long long)d_nm_kib,
                 (unsigned long long)d_ms_cnt, (unsigned long long)d_ms_kib,
                 (unsigned long long)d_mp_cnt, (unsigned long long)d_mp_kib,
                 (unsigned long long)d_ms_rs_cnt,
                 (unsigned long long)d_bp_hit, (unsigned long long)d_bp_miss,
                 (unsigned)bps.pooled_count);
        m2a_plugin_send_log_note_async(dev, line);
    }
    if (hasIosStats && (d_cs_skip + d_cs_run + d_nc_run + d_ro_skip) >= 20ULL) {
#ifdef __APPLE__
        const char *pname = getprogname();
#else
        const char *pname = "linux";
#endif
        char csLine[116];
        snprintf(csLine, sizeof(csLine),
                 "M2A_CS_STAT prog=%.14s is=%llu ro=%llu/%lluK sr=%llu/%lluK nc=%llu/%lluK",
                 pname ? pname : "?",
                 (unsigned long long)d_cs_skip,
                 (unsigned long long)d_ro_skip, (unsigned long long)d_ro_skip_kib,
                 (unsigned long long)d_sro_cnt, (unsigned long long)d_sro_kib,
                 (unsigned long long)d_nc_run, (unsigned long long)d_nc_cs_kib);
        m2a_plugin_send_log_note_async(dev, csLine);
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
#ifdef __APPLE__
    if (st->idle_trim_timer) {
        dispatch_source_t tmr = (dispatch_source_t)st->idle_trim_timer;
        dispatch_source_cancel(tmr);
        dispatch_release(tmr);
        st->idle_trim_timer = NULL;
    }
    if (st->mem_pressure_src) {
        dispatch_source_t src = (dispatch_source_t)st->mem_pressure_src;
        dispatch_source_cancel(src);
        dispatch_release(src);
        st->mem_pressure_src = NULL;
    }
    if (st->mem_pressure_queue) {
        dispatch_queue_t pq = (dispatch_queue_t)st->mem_pressure_queue;
        dispatch_sync(pq, ^{});
        dispatch_release(pq);
        st->mem_pressure_queue = NULL;
    }
#endif
    if (st->core_dev) {
        (void)m2a_device_wait_idle(st->core_dev);
    }
    pthread_mutex_lock(&st->pso_slab_lock);
    if (st->pso_slabs) {
        for (uint32_t i = 0u; i < st->pso_slab_count; i++) {
            if (st->pso_slabs[i]) {
                m2a_bo_release(st->pso_slabs[i]);
            }
        }
        free(st->pso_slabs);
        st->pso_slabs = NULL;
        st->pso_slab_count = 0u;
        st->pso_slab_cap = 0u;
        st->pso_slab_used = 0ULL;
    }
    pthread_mutex_unlock(&st->pso_slab_lock);
    pthread_mutex_destroy(&st->pso_slab_lock);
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
    if (st->shader_pack) {
        m2a_shader_pack_close(st->shader_pack);
        st->shader_pack = NULL;
    }
#endif
    if (st->blit_queue) {
        m2a_queue_destroy(st->blit_queue);
        st->blit_queue = NULL;
    }
    pthread_mutex_destroy(&st->blit_lock);
    pthread_mutex_lock(&st->mirror_lock);
    free(st->mirrored_bufs);
    st->mirrored_bufs = NULL;
    st->mirrored_count = 0u;
    st->mirrored_cap = 0u;
    pthread_mutex_unlock(&st->mirror_lock);
    pthread_mutex_destroy(&st->mirror_lock);
    m2a_iosurf_trim_state(st, true);
    pthread_mutex_destroy(&st->surface_cache_lock);
    uint64_t unregVas[M2A_BB_SHADOW_MAX];
    uint32_t unregCnt = 0u;
    uint64_t xprocUnregVas[M2A_BB_SHADOW_MAX];
    uint32_t xprocUnregCnt = 0u;
    pthread_mutex_lock(&st->bb_shadow_lock);
    for (uint32_t bi = 0u; bi < M2A_BB_SHADOW_MAX; bi++) {
        if (st->bb_shadows[bi].dpu_ubwc_registered && st->bb_shadows[bi].linear_va != 0ULL) {
            unregVas[unregCnt++] = st->bb_shadows[bi].linear_va;
        }
        if (st->bb_shadows[bi].xproc_ubwc_registered && st->bb_shadows[bi].linear_va != 0ULL) {
            xprocUnregVas[xprocUnregCnt++] = st->bb_shadows[bi].linear_va;
        }
        if (st->bb_shadows[bi].shadow_bo) {
            m2a_bo_release(st->bb_shadows[bi].shadow_bo);
        }
        if (st->bb_shadows[bi].linear_bo) {
            m2a_bo_release(st->bb_shadows[bi].linear_bo);
        }
    }
    memset(st->bb_shadows, 0, sizeof(st->bb_shadows));
    atomic_store_explicit(&st->bb_shadow_count, 0u, memory_order_release);
    pthread_mutex_unlock(&st->bb_shadow_lock);
    pthread_mutex_lock(&st->xproc_shadow_lock);
    for (uint32_t xi = 0u; xi < M2A_XPROC_SHADOW_MAX; xi++) {
        if (st->xproc_shadows[xi].shadow_bo) {
            m2a_bo_release(st->xproc_shadows[xi].shadow_bo);
        }
    }
    memset(st->xproc_shadows, 0, sizeof(st->xproc_shadows));
    pthread_mutex_unlock(&st->xproc_shadow_lock);
    pthread_mutex_destroy(&st->xproc_shadow_lock);
    if (st->core_dev) {
        for (uint32_t ui = 0u; ui < unregCnt; ui++) {
            (void)m2a_device_register_ubwc_shadow(st->core_dev, unregVas[ui],
                                                  0ULL, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
        }
        for (uint32_t ui = 0u; ui < xprocUnregCnt; ui++) {
            (void)m2a_device_xproc_ubwc_unregister(st->core_dev, xprocUnregVas[ui]);
        }
    }
    pthread_mutex_destroy(&st->bb_shadow_lock);
    pthread_mutex_lock(&st->unaligned_shadow_lock);
    for (uint32_t i = 0u; i < st->unaligned_shadow_count; i++) {
        struct m2a_unaligned_ios_shadow_entry *e = st->unaligned_shadows[i];
        if (e) {
            pthread_mutex_destroy(&e->io_lock);
            if (e->bo) {
                m2a_bo_release(e->bo);
            }
            free(e);
        }
    }
    free(st->unaligned_shadows);
    st->unaligned_shadows = NULL;
    st->unaligned_shadow_count = 0u;
    st->unaligned_shadow_cap = 0u;
    pthread_mutex_unlock(&st->unaligned_shadow_lock);
    pthread_mutex_destroy(&st->unaligned_shadow_lock);
    if (st->null_tex_bo) {
        m2a_bo_release(st->null_tex_bo);
        st->null_tex_bo = NULL;
    }
    if (st->border_color_bo) {
        if (st->core_dev) {
            m2a_device_set_border_color_bo(st->core_dev, NULL);
        }
        m2a_bo_release(st->border_color_bo);
        st->border_color_bo = NULL;
    }
    if (st->clear3d) {
        if (st->core_dev) {
            m2a_device_set_clear3d(st->core_dev, NULL);
        }
        a7xx_sysmem_clear3d_destroy(st->clear3d);
        st->clear3d = NULL;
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

#ifdef __APPLE__
static const char *m2a_boot_arg_token(const char *args, const char *prefix) {
    size_t len = strlen(prefix);
    for (const char *at = args; (at = strstr(at, prefix)) != NULL; at += len) {
        if (at == args || at[-1] == ' ') {
            return at;
        }
    }
    return NULL;
}

static BOOL m2a_boot_arg_set(const char *key) {
    char args[4096];
    memset(args, 0, sizeof(args));
    size_t size = sizeof(args) - 1u;
    if (sysctlbyname("kern.bootargs", args, &size, NULL, 0u) != 0) {
        return NO;
    }
    const char *at = m2a_boot_arg_token(args, key);
    size_t len = strlen(key);
    return (at && (at[len] == '\0' || at[len] == ' ')) ? YES : NO;
}

static unsigned m2a_patch_qc_fb_branch(uintptr_t site) {
    uint32_t word = 0u;
    vm_size_t got = 0u;
    if (vm_read_overwrite(mach_task_self(), site, sizeof(word), (vm_address_t)&word, &got) != KERN_SUCCESS ||
        got != sizeof(word)) {
        return 0x6E40u;
    }
    if (word == 0xd503201fu) {
        return 0x6E42u;
    }
    if (word != 0x37000608u) {
        return 0x6E41u;
    }
    vm_address_t page = site & ~(uintptr_t)(vm_page_size - 1u);
    if (vm_protect(mach_task_self(), page, vm_page_size, FALSE,
                   VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
        return 0x6E51u;
    }
    uint32_t nop = 0xd503201fu;
    BOOL wrote = (vm_write(mach_task_self(), site, (vm_offset_t)&nop, sizeof(nop)) == KERN_SUCCESS);
    BOOL restored = (vm_protect(mach_task_self(), page, vm_page_size, FALSE,
                                VM_PROT_READ | VM_PROT_EXECUTE) == KERN_SUCCESS);
    sys_icache_invalidate((void *)site, sizeof(nop));
    if (!wrote) {
        return 0x6E52u;
    }
    if (!restored) {
        return 0x6E53u;
    }
    return 0x6E42u;
}

static char g_m2a_ca_opt_info[112];
static int g_m2a_ca_opt_set = 0;
static unsigned g_m2a_ca_opt_idx = 0u;
static atomic_bool g_m2a_ca_opt_applied = false;
static atomic_bool g_m2a_ca_opt_logged = false;

static void m2a_apply_ca_triple_buffer(void) {
    if (atomic_load_explicit(&g_m2a_ca_opt_applied, memory_order_acquire)) {
        return;
    }
    const char *prog = getprogname();
    if (!prog || (strcmp(prog, "backboardd") != 0 && strcmp(prog, "WindowServer") != 0)) {
        return;
    }
    if (!m2a_boot_arg_set("ca-triple-buffer=1")) {
        return;
    }
    setenv("CA_FORCE_TRIPLE_BUFFERED_LATENCY", "1", 1);
    setenv("CA_FORCE_TRIPLE_BUFFERING", "1", 1);
    setenv("CA_FORCE_120HZ", "1", 1);
    typedef void (*m2a_ca_set_opt_fn)(unsigned, bool);
    typedef const char *(*m2a_ca_opt_name_fn)(unsigned);
    m2a_ca_set_opt_fn setOption = (m2a_ca_set_opt_fn)dlsym(RTLD_DEFAULT, "CASetDebugOption");
    m2a_ca_opt_name_fn optionName =
        (m2a_ca_opt_name_fn)dlsym(RTLD_DEFAULT, "CAGetDebugOptionEnvVariableName");
    unsigned idx0 = ~0u;
    unsigned idx1 = ~0u;
    unsigned matched = 0u;
    unsigned match_mask = 0u;
    unsigned count = 0u;
    for (unsigned i = 0u; optionName && i < 1024u; i++) {
        const char *name = optionName(i);
        if (!name) {
            break;
        }
        count++;
        unsigned bit = 0u;
        if (strcmp(name, "CA_FORCE_TRIPLE_BUFFERED_LATENCY") == 0) {
            bit = 1u;
        } else if (strcmp(name, "CA_FORCE_TRIPLE_BUFFERING") == 0) {
            bit = 2u;
        } else if (strcmp(name, "CA_FORCE_120HZ") == 0) {
            bit = 4u;
        }
        if (bit != 0u) {
            match_mask |= bit;
            if (setOption) {
                setOption(i, true);
            }
            if (idx0 == ~0u) {
                idx0 = i;
            } else if (idx1 == ~0u) {
                idx1 = i;
            }
            matched++;
        }
    }
    int set = (setOption && matched > 0u) ? 1 : 0;
    g_m2a_ca_opt_set = set;
    g_m2a_ca_opt_idx = idx0;
    if (set) {
        atomic_store_explicit(&g_m2a_ca_opt_applied, true, memory_order_release);
    }
    snprintf(g_m2a_ca_opt_info, sizeof(g_m2a_ca_opt_info),
             "M2A_CA_OPT set=%d n=%u mask=0x%x idx=%u/%u total=%u fn=%d/%d prog=%s",
             set, matched, match_mask, idx0, idx1, count,
             setOption != NULL ? 1 : 0, optionName != NULL ? 1 : 0, prog);
}

__attribute__((constructor)) static void m2a_ca_triple_buffer_ctor(void) {
    m2a_apply_ca_triple_buffer();
}

static void m2a_apply_compositor_bgra_quirks(struct m2a_device *core_dev) {
    setenv("CA_DISABLE_FRAMEBUFFER_COMPRESSION", "1", 1);
    setenv("CA_DISPLAY_EDR_HEADROOM", "1", 1);
    setenv("CA_FP16_MIN_HEADROOM", "1e30", 1);
    setenv("CA_ALLOW_EDR_MIRRORING", "0", 1);
    CFPreferencesSetAppValue(CFSTR("CAEnableFramebufferCompression"),
                             kCFBooleanFalse, kCFPreferencesCurrentApplication);
    CFPreferencesSetAppValue(CFSTR("CAEnableIOSurfaceCompression"),
                             kCFBooleanFalse, kCFPreferencesCurrentApplication);

    unsigned pstat = 0u;
    uint32_t wbits = 0u;
    void *start = NULL;
    if ([[NSProcessInfo processInfo] operatingSystemVersion].majorVersion >= 26) {
        start = dlsym(RTLD_DEFAULT, "CARenderServerStart");
    }
    const char *qc_prof = "none";
    if (start) {
#if __has_include(<ptrauth.h>)
        uintptr_t stripped = (uintptr_t)ptrauth_strip(start, ptrauth_key_function_pointer);
#else
        uintptr_t stripped = (uintptr_t)start;
#endif
        NSOperatingSystemVersion osver = [[NSProcessInfo processInfo] operatingSystemVersion];
        char buildver[32] = {0};
        size_t buildlen = sizeof(buildver);
        if (sysctlbyname("kern.osversion", buildver, &buildlen, NULL, 0u) != 0) {
            buildver[0] = '\0';
        }
        /* A port may pair an older kernel build string with newer user space.
         * Only apply a QuartzCore address profile when both versions agree. */
        const BOOL is_24b156 = strcmp(buildver, "24B156") == 0 &&
                               osver.majorVersion == 27 && osver.minorVersion == 2 &&
                               osver.patchVersion == 1;
        const BOOL is_24a446 = strcmp(buildver, "24A446") == 0 &&
                               osver.majorVersion == 27 && osver.minorVersion == 0 &&
                               osver.patchVersion == 1;
        if (!is_24b156 && !is_24a446) {
            qc_prof = "unsupported";
        } else {
            uintptr_t qc_start_va = is_24b156 ? (uintptr_t)0x1845ce544ULL : (uintptr_t)0x1846dce88ULL;
            uintptr_t qc_edr_headroom_va = is_24b156 ? (uintptr_t)0x1edf3a474ULL : (uintptr_t)0x1e7021014ULL;
            uintptr_t qc_fp16_min_va = is_24b156 ? (uintptr_t)0x1edf3a564ULL : (uintptr_t)0x1e7021104ULL;
            uintptr_t qc_edr_mirror_va = is_24b156 ? (uintptr_t)0x1edf3a66bULL : (uintptr_t)(0x1e702116cULL + 156ULL);
            uintptr_t qc_fb_branch_va = is_24b156 ? (uintptr_t)0x18434d0e4ULL : (uintptr_t)0x184461928ULL;
            qc_prof = is_24b156 ? "24B156" : "24A446";

            uintptr_t slide = stripped - qc_start_va;
            float one = 1.0f;
            float never = 1e30f;
            uint8_t off = 0u;
            if (vm_write(mach_task_self(), (vm_address_t)(qc_edr_headroom_va + slide),
                         (vm_offset_t)&one, sizeof(one)) == KERN_SUCCESS) {
                wbits |= 1u;
            }
            if (vm_write(mach_task_self(), (vm_address_t)(qc_fp16_min_va + slide),
                         (vm_offset_t)&never, sizeof(never)) == KERN_SUCCESS) {
                wbits |= 2u;
            }
            if (vm_write(mach_task_self(), (vm_address_t)(qc_edr_mirror_va + slide),
                         (vm_offset_t)&off, sizeof(off)) == KERN_SUCCESS) {
                wbits |= 4u;
            }
            if (m2a_boot_arg_set("fb-bgra=1")) {
                pstat = m2a_patch_qc_fb_branch(qc_fb_branch_va + slide);
            }
        }
    }
    m2a_apply_ca_triple_buffer();
    if (core_dev) {
        char line[128];
        snprintf(line, sizeof(line), "M2A_BB_QUIRK prof=%s start=%p w=0x%x patch=0x%x ca=%d/%u",
                 qc_prof, start, wbits, pstat, g_m2a_ca_opt_set, g_m2a_ca_opt_idx);
        m2a_device_send_log_note(core_dev, line);
        if (g_m2a_ca_opt_info[0] != '\0' &&
            !atomic_exchange_explicit(&g_m2a_ca_opt_logged, true, memory_order_acq_rel)) {
            m2a_device_send_log_note(core_dev, g_m2a_ca_opt_info);
        }
    }
}

static void m2a_log_layout_diag_once(struct m2a_device *core_dev) {
    static dispatch_once_t once;
    if (!core_dev) {
        return;
    }
    dispatch_once(&once, ^{
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(5ULL * NSEC_PER_SEC)),
                       dispatch_get_main_queue(), ^{
            typedef CFTypeRef (*mg_copy_fn)(CFStringRef);
            mg_copy_fn mgCopy = (mg_copy_fn)dlsym(RTLD_DEFAULT, "MGCopyAnswer");
            long sub = -1;
            double mgScale = 0.0, mgCR = -1.0, mgPitch = -1.0;
            char prod[32] = "-";
            char mdl[32] = "-";
            if (mgCopy) {
                CFTypeRef traits = mgCopy(CFSTR("ArtworkTraits"));
                if (traits && CFGetTypeID(traits) == CFDictionaryGetTypeID()) {
                    NSDictionary *td = (__bridge NSDictionary *)traits;
                    id vSub = td[@"ArtworkDeviceSubType"];
                    id vSc = td[@"ArtworkDeviceScaleFactor"];
                    if (vSub) sub = [vSub longValue];
                    if (vSc) mgScale = [vSc doubleValue];
                }
                if (traits) CFRelease(traits);
                CFTypeRef cr = mgCopy(CFSTR("DeviceCornerRadius"));
                if (cr && [(__bridge id)cr respondsToSelector:@selector(doubleValue)]) {
                    mgCR = [(__bridge id)cr doubleValue];
                }
                if (cr) CFRelease(cr);
                CFTypeRef pt = mgCopy(CFSTR("MainScreenPitch"));
                if (pt && [(__bridge id)pt respondsToSelector:@selector(doubleValue)]) {
                    mgPitch = [(__bridge id)pt doubleValue];
                }
                if (pt) CFRelease(pt);
                CFTypeRef pr = mgCopy(CFSTR("ProductType"));
                if (pr && [(__bridge id)pr isKindOfClass:[NSString class]]) {
                    snprintf(prod, sizeof(prod), "%s", [(__bridge NSString *)pr UTF8String]);
                }
                if (pr) CFRelease(pr);
                CFTypeRef md = mgCopy(CFSTR("HWModelStr"));
                if (md && [(__bridge id)md isKindOfClass:[NSString class]]) {
                    snprintf(mdl, sizeof(mdl), "%s", [(__bridge NSString *)md UTF8String]);
                }
                if (md) CFRelease(md);
            }

            char line1[116];
            snprintf(line1, sizeof(line1),
                     "M2A_LAYOUT_MG sub=%ld scale=%.2f cr=%.2f pitch=%.2f",
                     sub, mgScale, mgCR, mgPitch);
            m2a_device_send_log_note(core_dev, line1);

            struct m2a_cg_rect { double x, y, w, h; };
            struct m2a_ui_insets { double top, left, bottom, right; };
            Class uiScrCls = NSClassFromString(@"UIScreen");
            if (uiScrCls) {
                SEL mSel = sel_registerName("mainScreen");
                if ([uiScrCls respondsToSelector:mSel]) {
                    id scr = [uiScrCls valueForKey:@"mainScreen"];
                    if (!scr) {
                        scr = ((id (*)(id, SEL))objc_msgSend)(uiScrCls, mSel);
                    }
                    if (scr) {
                        struct m2a_cg_rect b = {0}, nb = {0};
                        double sc = 0.0;
                        id vb = [scr valueForKey:@"bounds"];
                        if ([vb isKindOfClass:[NSValue class]]) {
                            [(NSValue *)vb getValue:&b size:sizeof(b)];
                        }
                        id vnb = [scr valueForKey:@"nativeBounds"];
                        if ([vnb isKindOfClass:[NSValue class]]) {
                            [(NSValue *)vnb getValue:&nb size:sizeof(nb)];
                        }
                        id vsc = [scr valueForKey:@"scale"];
                        if ([vsc respondsToSelector:@selector(doubleValue)]) {
                            sc = [vsc doubleValue];
                        }
                        double scrCR = -1.0;
                        if ([scr respondsToSelector:sel_registerName("_displayCornerRadius")]) {
                            id vcr = [scr valueForKey:@"_displayCornerRadius"];
                            if ([vcr respondsToSelector:@selector(doubleValue)]) {
                                scrCR = [vcr doubleValue];
                            }
                        }
                        char line2[116];
                        snprintf(line2, sizeof(line2),
                                 "M2A_LAYOUT_SCR b=%.0fx%.0f nb=%.0fx%.0f sc=%.2f cr=%.1f",
                                 b.w, b.h, nb.w, nb.h, sc, scrCR);
                        m2a_device_send_log_note(core_dev, line2);

                        struct m2a_cg_rect er = {0};
                        if ([scr respondsToSelector:sel_registerName("_exclusionArea")]) {
                            id excl = [scr valueForKey:@"_exclusionArea"];
                            id vr = excl ? [excl valueForKey:@"rect"] : nil;
                            if ([vr isKindOfClass:[NSValue class]]) {
                                [(NSValue *)vr getValue:&er size:sizeof(er)];
                            }
                        }
                        const char *vpName = "-";
                        Class splitCls = NSClassFromString(@"STUIStatusBarVisualProvider_Split");
                        SEL vpSel = sel_registerName("visualProviderSubclassForScreen:visualProviderInfo:");
                        if (splitCls && [splitCls respondsToSelector:vpSel]) {
                            Class subCls = ((Class (*)(id, SEL, id, id))objc_msgSend)(splitCls, vpSel, scr, nil);
                            if (subCls) {
                                vpName = class_getName(subCls);
                            }
                        }
                        char lineEx[116];
                        snprintf(lineEx, sizeof(lineEx),
                                 "M2A_LAYOUT_EXCL r=(%.1f,%.1f,%.1f,%.1f) vp=%.48s",
                                 er.x, er.y, er.w, er.h, vpName ? vpName : "-");
                        m2a_device_send_log_note(core_dev, lineEx);
                    }
                }
            }

            double ha = -1.0;
            Class edgeCls = NSClassFromString(@"UISApplicationSupportDisplayEdgeInfo");
            if (edgeCls) {
                SEL defSel = sel_registerName("defaultDisplayEdgeInfo");
                if ([edgeCls respondsToSelector:defSel]) {
                    id info = ((id (*)(id, SEL))objc_msgSend)(edgeCls, defSel);
                    if (info) {
                        void (^readEdge)(id, struct m2a_ui_insets *) =
                            ^(id obj, struct m2a_ui_insets *out) {
                            if (!obj || !out) return;
                            if ([obj isKindOfClass:[NSValue class]]) {
                                [(NSValue *)obj getValue:out size:sizeof(*out)];
                                return;
                            }
                            id vt = [obj valueForKey:@"topInset"];
                            id vl = [obj valueForKey:@"leftInset"];
                            id vb = [obj valueForKey:@"bottomInset"];
                            id vr = [obj valueForKey:@"rightInset"];
                            if ([vt respondsToSelector:@selector(doubleValue)]) out->top = [vt doubleValue];
                            if ([vl respondsToSelector:@selector(doubleValue)]) out->left = [vl doubleValue];
                            if ([vb respondsToSelector:@selector(doubleValue)]) out->bottom = [vb doubleValue];
                            if ([vr respondsToSelector:@selector(doubleValue)]) out->right = [vr doubleValue];
                        };
                        struct m2a_ui_insets perim = {0}, safe = {0};
                        readEdge([info valueForKey:@"peripheryInsets"], &perim);
                        readEdge([info valueForKey:@"safeAreaInsetsPortrait"], &safe);
                        id vha = [info valueForKey:@"homeAffordanceOverlayAllowance"];
                        if ([vha respondsToSelector:@selector(doubleValue)]) {
                            ha = [vha doubleValue];
                        }
                        double minM = -1.0;
                        id vmin = [info valueForKey:@"systemMinimumMargin"];
                        if ([vmin respondsToSelector:@selector(doubleValue)]) {
                            minM = [vmin doubleValue];
                        }
                        char line3[116];
                        snprintf(line3, sizeof(line3),
                                 "M2A_LAYOUT_EDGE p=(%.1f,%.1f,%.1f,%.1f) s=(%.1f,%.1f,%.1f,%.1f) m=%.1f",
                                 perim.top, perim.left, perim.bottom, perim.right,
                                 safe.top, safe.left, safe.bottom, safe.right, minM);
                        m2a_device_send_log_note(core_dev, line3);
                    }
                }
            }

            char line4[116];
            snprintf(line4, sizeof(line4),
                     "M2A_LAYOUT_DEV prod=%.20s mdl=%.20s ha=%.1f",
                     prod, mdl, ha);
            m2a_device_send_log_note(core_dev, line4);
        });
    });
}
#endif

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
    pthread_mutex_init(&st->blit_lock, NULL);
    pthread_mutex_init(&st->surface_cache_lock, NULL);
    pthread_mutex_init(&st->unaligned_shadow_lock, NULL);
    pthread_mutex_init(&st->pso_slab_lock, NULL);
    pthread_mutex_init(&st->bb_shadow_lock, NULL);
    pthread_mutex_init(&st->xproc_shadow_lock, NULL);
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
    {
        bool is_compositor = false;
        bool is_snapshot_svc = false;
        bool is_icon_agent = false;
        bool is_tiny_daemon = false;
        bool is_extension = false;
#ifdef __APPLE__
        const char *prog = getprogname();
        is_compositor = (prog && (strcmp(prog, "backboardd") == 0 ||
                                  strcmp(prog, "SpringBoard") == 0 ||
                                  strcmp(prog, "WindowServer") == 0));
        is_snapshot_svc = (!is_compositor && prog && strstr(prog, "SnapshotService") != NULL);
        is_icon_agent = (!is_compositor && !is_snapshot_svc && prog &&
                         strcmp(prog, "iconservicesagent") == 0);
        is_tiny_daemon = (!is_compositor && !is_snapshot_svc && !is_icon_agent && prog &&
                          (strstr(prog, "agent") != NULL ||
                           strstr(prog, "Agent") != NULL));
        is_extension = (!is_compositor && !is_snapshot_svc && !is_icon_agent &&
                        !is_tiny_daemon && prog &&
                        (strstr(prog, "Extension") != NULL ||
                         strstr(prog, "Widget") != NULL ||
                         strstr(prog, "Service") != NULL ||
                         strstr(prog, "Today") != NULL));
#endif
        if (is_compositor) {
            dev_cfg.bo_pool_max_bytes = 768ULL * 1024ULL * 1024ULL;
            st->surface_cache_max_bytes = 640ULL * 1024ULL * 1024ULL;
            st->surface_cache_max_entries = 512u;
            st->nocopy_mirror_max_bytes = 4ULL * 1024ULL * 1024ULL;
        } else if (is_snapshot_svc) {
            dev_cfg.bo_pool_max_bytes = 2ULL * 1024ULL * 1024ULL;
            st->surface_cache_max_bytes = 2ULL * 1024ULL * 1024ULL;
            st->surface_cache_max_entries = 8u;
            st->nocopy_mirror_max_bytes = 64ULL * 1024ULL;
        } else if (is_icon_agent) {
            dev_cfg.bo_pool_max_bytes = 32ULL * 1024ULL * 1024ULL;
            st->surface_cache_max_bytes = 24ULL * 1024ULL * 1024ULL;
            st->surface_cache_max_entries = 128u;
            st->nocopy_mirror_max_bytes = 256ULL * 1024ULL;
        } else if (is_tiny_daemon) {
            dev_cfg.bo_pool_max_bytes = 12ULL * 1024ULL * 1024ULL;
            st->surface_cache_max_bytes = 4ULL * 1024ULL * 1024ULL;
            st->surface_cache_max_entries = 16u;
            st->nocopy_mirror_max_bytes = 64ULL * 1024ULL;
        } else if (is_extension) {
            dev_cfg.bo_pool_max_bytes = 4ULL * 1024ULL * 1024ULL;
            st->surface_cache_max_bytes = 2ULL * 1024ULL * 1024ULL;
            st->surface_cache_max_entries = 16u;
            st->nocopy_mirror_max_bytes = 64ULL * 1024ULL;
        } else {
            dev_cfg.bo_pool_max_bytes = 256ULL * 1024ULL * 1024ULL;
            st->surface_cache_max_bytes = 128ULL * 1024ULL * 1024ULL;
            st->surface_cache_max_entries = 256u;
            st->nocopy_mirror_max_bytes = 1ULL * 1024ULL * 1024ULL;
        }
        st->bo_pool_max_bytes = dev_cfg.bo_pool_max_bytes;
    }
    if (m2a_device_create(tr_ops, st->transport_ctx, &dev_cfg, &st->core_dev) != M2A_OK) {
        destroy_device_state(st);
        [self release];
        return nil;
    }
    if (m2a_plugin_is_backboardd()) {
        struct { uint64_t sz; uint32_t fl; } warmSpec[20] = {
            {262144ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC},
            {262144ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC},
            {262144ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC},
            {262144ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC},
            {65536ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED},
            {65536ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED},
            {65536ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED},
            {65536ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED},
            {16384ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED},
            {16384ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED},
            {16384ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED},
            {16384ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED},
            {4096ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED},
            {4096ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED},
            {4096ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED},
            {4096ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED},
            {4096ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED},
            {4096ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED},
            {4096ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED},
            {4096ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED},
        };
        struct m2a_bo *warmBO[20] = {NULL};
        for (uint32_t wi = 0u; wi < 20u; wi++) {
            if (m2a_bo_alloc(st->core_dev, warmSpec[wi].sz, warmSpec[wi].fl, true, &warmBO[wi]) == M2A_OK && warmBO[wi]) {
                (void)m2a_bo_cpu_map(warmBO[wi]);
            }
        }
        for (uint32_t wi = 0u; wi < 20u; wi++) {
            if (warmBO[wi]) {
                m2a_bo_release(warmBO[wi]);
            }
        }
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
        struct m2a_shader_bin *c3_vs = NULL;
        struct m2a_shader_bin *c3_fs = NULL;
        if (m2a_ir3_compile_clear3d_shaders(st->compiler_ctx, &c3_vs, &c3_fs,
                                            NULL, 0u) == M2A_OK) {
            if (a7xx_sysmem_clear3d_create(st->core_dev, c3_vs, c3_fs, 0u,
                                           &st->clear3d) == M2A_OK &&
                st->clear3d) {
                m2a_device_set_clear3d(st->core_dev, st->clear3d);
            }
            m2a_shader_bin_free(c3_vs);
            m2a_shader_bin_free(c3_fs);
        }
    }
    const char *env_cache = getenv("M2A_SHADER_CACHE_DIR");
    if (env_cache && env_cache[0] != '\0') {
        (void)snprintf(st->shader_cache_dir, sizeof(st->shader_cache_dir), "%s", env_cache);
        if (!m2a_probe_cache_dir(st->shader_cache_dir)) {
            st->shader_cache_dir[0] = '\0';
        }
    } else {
        char candidates[8][512];
        uint32_t candCount = 0u;
        uid_t euid = geteuid();
#ifdef __APPLE__
        const char *pname = getprogname();
        if (pname && strcmp(pname, "backboardd") == 0) {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "/private/var/mobile/Library/Caches/com.apple.backboardd/m2a_shader_cache");
        } else if (pname && strcmp(pname, "iconservicesagent") == 0) {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "/private/var/mobile/Library/Caches/com.apple.iconservicesagent/m2a_shader_cache");
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "/private/var/mobile/Library/Caches/m2a_shader_cache");
        } else if (pname && strcmp(pname, "SpringBoard") == 0) {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "/private/var/mobile/Library/Caches/com.apple.springboard/m2a_shader_cache");
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "/private/var/mobile/Library/Caches/m2a_shader_cache");
        } else if (pname && pname[0] != '\0') {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "/private/var/mobile/Library/Caches/com.apple.%.64s/m2a_shader_cache",
                           pname);
        }
        (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                       "/private/var/mobile/Library/Caches/m2a_shader_cache_u%u",
                       (unsigned)euid);
        (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                       "/private/var/db/m2a_shader_cache_u%u",
                       (unsigned)euid);
#endif
        const char *homeDir = getenv("HOME");
        if (homeDir && homeDir[0] != '\0' && candCount < 8u) {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "%s/Library/Caches/m2a_shader_cache", homeDir);
        }
        if (candCount < 8u) {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "/private/var/tmp/m2a_sc_%u", (unsigned)euid);
        }
        const char *tmp = getenv("TMPDIR");
        if (tmp && tmp[0] != '\0' && candCount < 8u) {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "%s/m2a_shader_cache", tmp);
        }
        if (candCount < 8u) {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]), "/tmp/m2a_shader_cache");
        }
        for (uint32_t ci = 0u; ci < candCount; ci++) {
            if (m2a_probe_cache_dir(candidates[ci])) {
                (void)snprintf(st->shader_cache_dir, sizeof(st->shader_cache_dir),
                               "%s", candidates[ci]);
                break;
            }
        }
    }
    const char *env_pack = getenv("M2A_SHADER_PACK_PATH");
    if (env_pack && env_pack[0] != '\0') {
        (void)m2a_shader_pack_open(env_pack, gpu_id, chip_id,
                                   M2A_SHADER_CACHE_ABI_VER, &st->shader_pack);
    } else {
#ifdef __APPLE__
        Dl_info dli;
        if (dladdr((const void *)&m2a_plugin_device_state_for, &dli) != 0 && dli.dli_fname) {
            const char *slash = strrchr(dli.dli_fname, '/');
            if (slash && slash > dli.dli_fname) {
                char pack_path[512];
                int n = snprintf(pack_path, sizeof(pack_path), "%.*s/m2a_prewarm.pack",
                                 (int)(slash - dli.dli_fname), dli.dli_fname);
                if (n > 0 && (size_t)n < sizeof(pack_path)) {
                    (void)m2a_shader_pack_open(pack_path, gpu_id, chip_id,
                                               M2A_SHADER_CACHE_ABI_VER, &st->shader_pack);
                }
            }
        }
#endif
    }
#else
    (void)chip_id;
#endif

    if (!side_table_insert(self, st)) {
        destroy_device_state(st);
        [self release];
        return nil;
    }

#ifdef __APPLE__
    {
        const char *aprog = getprogname();
        if (aprog && strcmp(aprog, "SpringBoard") == 0) {
            static atomic_flag s_sb_addr_logged = ATOMIC_FLAG_INIT;
            if (!atomic_flag_test_and_set_explicit(&s_sb_addr_logged, memory_order_relaxed)) {
                void *p_objc = dlsym(RTLD_DEFAULT, "objc_msgSend");
                const void *p_main = (const void *)_dyld_get_image_header(0u);
                intptr_t mslide = _dyld_get_image_vmaddr_slide(0u);
                char aline[128];
                snprintf(aline, sizeof(aline),
                         "M2A_SB_ADDR objc=0x%llx main=0x%llx mslide=0x%llx",
                         (unsigned long long)((uintptr_t)p_objc & 0xffffffffffffULL),
                         (unsigned long long)((uintptr_t)p_main & 0xffffffffffffULL),
                         (unsigned long long)(uintptr_t)mslide);
                m2a_plugin_send_log_note_async((id<MTLDevice>)self, aline);
            }
        }
    }
#endif

#ifdef __APPLE__
    {
        dispatch_queue_t pq = dispatch_queue_create("com.metal2adreno.mempressure",
                                                    DISPATCH_QUEUE_SERIAL);
        if (pq) {
            unsigned long mask = DISPATCH_MEMORYPRESSURE_WARN |
                                 DISPATCH_MEMORYPRESSURE_CRITICAL |
                                 0x10UL | 0x20UL; /* PROC_LIMIT_WARN | PROC_LIMIT_CRITICAL */
            dispatch_source_t src =
                dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0u, mask, pq);
            if (!src) {
                src = dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0u,
                                             DISPATCH_MEMORYPRESSURE_WARN |
                                                 DISPATCH_MEMORYPRESSURE_CRITICAL,
                                             pq);
            }
            if (src) {
                struct m2a_plugin_device_state *memSt = st;
                dispatch_source_set_event_handler(src, ^{
                    unsigned long flags = dispatch_source_get_data(src);
                    bool crit = (flags & (DISPATCH_MEMORYPRESSURE_CRITICAL | 0x20UL)) != 0UL;
                    m2a_iosurf_trim_state_ex(memSt, crit, true);
                    if (memSt->core_dev) {
                        if (crit) {
                            (void)m2a_bo_pool_evict_ex(memSt->core_dev, 0ULL, false);
                        } else if (memSt->bo_pool_max_bytes > 0ULL &&
                                   memSt->bo_pool_max_bytes <= (32ULL * 1024ULL * 1024ULL)) {
                            (void)m2a_bo_pool_evict_ex(memSt->core_dev, 0ULL, true);
                        } else {
                            struct m2a_bo_pool_stats bps;
                            m2a_bo_pool_get_stats(memSt->core_dev, &bps);
                            uint64_t keepFloor = (memSt->bo_pool_max_bytes > 0ULL)
                                                     ? (memSt->bo_pool_max_bytes >> 4)
                                                     : (4ULL * 1024ULL * 1024ULL);
                            if (bps.pooled_bytes > keepFloor) {
                                (void)m2a_bo_pool_evict_ex(memSt->core_dev, bps.pooled_bytes >> 1, true);
                            }
                        }
                    }
                });
                st->mem_pressure_queue = (void *)pq;
                st->mem_pressure_src = (void *)src;
                dispatch_resume(src);
                if (st->bo_pool_max_bytes > 0ULL &&
                    st->bo_pool_max_bytes <= (32ULL * 1024ULL * 1024ULL)) {
                    dispatch_source_t tmr =
                        dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0u, 0u, pq);
                    if (tmr) {
                        atomic_init(&st->idle_trim_last_ns, 0ULL);
                        atomic_init(&st->idle_trim_armed, false);
                        dispatch_source_set_timer(tmr, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER,
                                                  200ULL * NSEC_PER_MSEC);
                        dispatch_source_set_event_handler(tmr, ^{
                            uint64_t nowNs = m2a_dev_now_ns();
                            uint64_t lastNs = (uint64_t)atomic_load_explicit(
                                &memSt->idle_trim_last_ns, memory_order_acquire);
                            if (nowNs > lastNs && (nowNs - lastNs) < 1400000000ULL) {
                                uint64_t remNs = 1500000000ULL - (nowNs - lastNs);
                                dispatch_source_set_timer(
                                    tmr, dispatch_time(DISPATCH_TIME_NOW, (int64_t)remNs),
                                    DISPATCH_TIME_FOREVER, 200ULL * NSEC_PER_MSEC);
                                return;
                            }
                            atomic_store_explicit(&memSt->idle_trim_armed, false,
                                                  memory_order_release);
                            m2a_iosurf_trim_state_ex(memSt, false, true);
                            if (memSt->core_dev) {
                                (void)m2a_bo_pool_evict_ex(memSt->core_dev, 0ULL, true);
                            }
                        });
                        st->idle_trim_timer = (void *)tmr;
                        dispatch_resume(tmr);
                    }
                }
            } else {
                dispatch_release(pq);
            }
        }
    }
    {
        static dispatch_once_t s_m2a_open_once;
        dispatch_once(&s_m2a_open_once, ^{
            const char *pname = getprogname();
            if (st->core_dev) {
#ifdef M2A_ENABLE_COMPILER
                uint64_t pkCnt = st->shader_pack ? (uint64_t)m2a_shader_pack_count(st->shader_pack) : 0ULL;
                const char *cdir = (st->shader_cache_dir[0] != '\0') ? st->shader_cache_dir : "-";
#else
                uint64_t pkCnt = 0ULL;
                const char *cdir = "-";
#endif
                char openLine[160];
                snprintf(openLine, sizeof(openLine), "M2A_OPEN prog=%.24s port=%u cache=%.64s pk=%llu",
                         pname ? pname : "?", port, cdir, (unsigned long long)pkCnt);
                m2a_device_send_log_note(st->core_dev, openLine);
                char cacheLine[192];
                snprintf(cacheLine, sizeof(cacheLine),
                         "M2A_CACHE_DIR pid=%d prog=%.24s uid=%u dir=%.96s",
                         (int)getpid(), pname ? pname : "?", (unsigned)geteuid(),
                         st->shader_cache_dir[0] ? st->shader_cache_dir : "NONE");
                m2a_device_send_log_note(st->core_dev, cacheLine);
            }
            if (pname && strcmp(pname, "backboardd") == 0) {
                m2a_apply_compositor_bgra_quirks(st->core_dev);
                m2a_plugin_preload_shader_cache_async((id<MTLDevice>)self);
            } else if (pname && strcmp(pname, "SpringBoard") == 0) {
                m2a_log_layout_diag_once(st->core_dev);
            }
        });
    }
#endif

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
- (BOOL)supportsYCBCRFormats { return NO; }
- (BOOL)supportsYCBCRFormats12 { return NO; }
- (BOOL)supportsYCBCRFormatsPQ { return NO; }
- (BOOL)supportsYCBCRFormatsXR { return NO; }
- (BOOL)supportsYCBCRPackedFormats12 { return NO; }
- (BOOL)supportsYCBCRPackedFormatsPQ { return NO; }
- (BOOL)supportsYCBCRPackedFormatsXR { return NO; }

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
static NSUInteger m2a_linear_tex_bpp_for_format(MTLPixelFormat format) {
    const struct a7xx_format_hw_info *fi =
        a7xx_get_format_info(m2a_a7xx_format_from_mtl(format));
    if (fi && fi->cpp > 0u) {
        return (NSUInteger)fi->cpp;
    }
    return 4u;
}

static NSUInteger m2a_linear_tex_align_for_format(MTLPixelFormat format) {
    const struct a7xx_format_hw_info *fi =
        a7xx_get_format_info(m2a_a7xx_format_from_mtl(format));
    if (fi && fi->is_compressed) {
        return 64u;
    }
    NSUInteger bpp = m2a_linear_tex_bpp_for_format(format);
    /* A7xx linear pitch granularity is 64B, and GMEM RB_BLIT store writes
     * 16-pixel-aligned rows (16 * bpp bytes). max(64, 16 * bpp) satisfies both
     * while accepting 128B-aligned IOSurfaces (e.g. 1800px BGRA8 stride 7296). */
    NSUInteger gmemRowAlign = 16u * bpp;
    return (gmemRowAlign > 64u) ? gmemRowAlign : 64u;
}

- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes { return 16u; }
- (NSUInteger)iosurfaceTextureAlignmentBytes { return 16u; }
- (NSUInteger)deviceLinearReadOnlyTextureAlignmentBytes { return 64u; }
- (NSUInteger)deviceLinearTextureAlignmentBytes { return 64u; }
- (NSUInteger)linearTextureAlignmentBytes { return 64u; }

- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format {
    return m2a_linear_tex_align_for_format(format);
}

- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format {
    return m2a_linear_tex_align_for_format(format);
}

- (NSUInteger)requiredLinearTextureBytesPerRowForDescriptor:(MTLTextureDescriptor *)descriptor {
    if (!descriptor) {
        return 64u;
    }
    NSUInteger w = descriptor.width > 0u ? descriptor.width : 1u;
    const struct a7xx_format_hw_info *fi =
        a7xx_get_format_info(m2a_a7xx_format_from_mtl(descriptor.pixelFormat));
    if (fi && fi->is_compressed) {
        NSUInteger bw = a7xx_fmt_block_w(fi);
        NSUInteger nblocksx = (w + bw - 1u) / bw;
        NSUInteger raw = nblocksx * 16u;
        return (raw + 63u) & ~(NSUInteger)63u;
    }
    NSUInteger bpp = m2a_linear_tex_bpp_for_format(descriptor.pixelFormat);
    NSUInteger align = m2a_linear_tex_align_for_format(descriptor.pixelFormat);
    NSUInteger raw = w * bpp;
    return (raw + (align - 1u)) & ~(align - 1u);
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
    uint64_t t0 = m2a_plugin_bb_prof_enabled() ? m2a_dev_now_ns() : 0ULL;
    id<MTLBuffer> buf = [[M2ABuffer alloc] initWithDevice:(id<MTLDevice>)self
                                                   length:length
                                                  options:options
                                                    bytes:NULL
                                                noCopyPtr:NULL
                                              deallocator:nil
                                                     heap:nil
                                               heapOffset:0u];
    m2a_plugin_log_bb_stall((id<MTLDevice>)self, "new_buf", t0, (uint64_t)length, 2000ULL);
    return buf;
}

- (id<MTLBuffer>)newBufferWithBytes:(const void *)pointer
                             length:(NSUInteger)length
                            options:(MTLResourceOptions)options {
    uint64_t t0 = m2a_plugin_bb_prof_enabled() ? m2a_dev_now_ns() : 0ULL;
    id<MTLBuffer> buf = [[M2ABuffer alloc] initWithDevice:(id<MTLDevice>)self
                                                   length:length
                                                  options:options
                                                    bytes:pointer
                                                noCopyPtr:NULL
                                              deallocator:nil
                                                     heap:nil
                                               heapOffset:0u];
    m2a_plugin_log_bb_stall((id<MTLDevice>)self, "new_buf", t0, (uint64_t)length, 2000ULL);
    return buf;
}

- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void *)pointer
                                   length:(NSUInteger)length
                                  options:(MTLResourceOptions)options
                              deallocator:(void (^)(void *, NSUInteger))deallocator {
    uint64_t t0 = m2a_plugin_bb_prof_enabled() ? m2a_dev_now_ns() : 0ULL;
    id<MTLBuffer> buf = [[M2ABuffer alloc] initWithDevice:(id<MTLDevice>)self
                                                   length:length
                                                  options:options
                                                    bytes:NULL
                                                noCopyPtr:pointer
                                              deallocator:deallocator
                                                     heap:nil
                                               heapOffset:0u];
    m2a_plugin_log_bb_stall((id<MTLDevice>)self, "new_buf", t0, (uint64_t)length, 2000ULL);
    return buf;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor {
    uint64_t t0 = m2a_plugin_bb_prof_enabled() ? m2a_dev_now_ns() : 0ULL;
    id<MTLTexture> tex = [[M2ATexture alloc] initWithDevice:(id<MTLDevice>)self
                                                 descriptor:descriptor
                                                  iosurface:NULL
                                                      plane:0u
                                                     buffer:nil
                                               bufferOffset:0u
                                          bufferBytesPerRow:0u
                                                       heap:nil
                                                 heapOffset:0u];
    struct m2a_bo *tbo = (tex && [(id)tex isKindOfClass:[M2ATexture class]]) ? [(M2ATexture *)tex coreBO] : NULL;
    uint64_t sz = tbo ? tbo->alloc_size : (descriptor ? (uint64_t)descriptor.width * (uint64_t)descriptor.height : 0ULL);
    m2a_plugin_log_bb_stall((id<MTLDevice>)self, "new_tex_p", t0, sz, 800ULL);
    return tex;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                 iosurface:(IOSurfaceRef)iosurface
                                     plane:(NSUInteger)plane {
    uint64_t t0 = m2a_plugin_bb_prof_enabled() ? m2a_dev_now_ns() : 0ULL;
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
    struct m2a_bo *tbo = (tex && [(id)tex isKindOfClass:[M2ATexture class]]) ? [(M2ATexture *)tex coreBO] : NULL;
    uint64_t sz = tbo ? tbo->alloc_size : (descriptor ? (uint64_t)descriptor.width * (uint64_t)descriptor.height : 0ULL);
    m2a_plugin_log_bb_stall((id<MTLDevice>)self, "new_tex_i", t0, sz, 800ULL);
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

- (id<MTLTexture>)newTextureWithBytesNoCopy:(void *)pointer
                                     length:(NSUInteger)length
                                 descriptor:(MTLTextureDescriptor *)descriptor
                                deallocator:(void (^)(void *, NSUInteger))deallocator {
    if (!pointer || length == 0u || !descriptor) {
        return nil;
    }
    MTLResourceOptions bufOpts = descriptor.resourceOptions;
    if ((bufOpts & MTLResourceStorageModeMask) == MTLResourceStorageModePrivate) {
        bufOpts = (bufOpts & ~MTLResourceStorageModeMask) | MTLResourceStorageModeShared;
    }
    id<MTLBuffer> buf = [self newBufferWithBytesNoCopy:pointer
                                                length:length
                                               options:bufOpts
                                           deallocator:deallocator];
    if (!buf) {
        return nil;
    }
    M2ATexture *tex = [[M2ATexture alloc] initWithDevice:(id<MTLDevice>)self
                                              descriptor:descriptor
                                               iosurface:NULL
                                                   plane:0u
                                                  buffer:(M2ABuffer *)buf
                                            bufferOffset:0u
                                       bufferBytesPerRow:0u
                                                    heap:nil
                                              heapOffset:0u];
    [buf release];
    if (tex && [tex coreBO]) {
        uint64_t syncBytes = (uint64_t)length;
        if ([tex coreBO]->logical_size > 0ULL && syncBytes > [tex coreBO]->logical_size) {
            syncBytes = [tex coreBO]->logical_size;
        }
        if (syncBytes > 0ULL) {
            m2a_bo_sync_cache([tex coreBO], 0ULL, syncBytes, M2A_CACHE_CLEAN);
        }
    }
    return tex;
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
    uint64_t t0 = m2a_plugin_bb_prof_enabled() ? m2a_dev_now_ns() : 0ULL;
    id<MTLHeap> h = [[M2AHeap alloc] initWithDevice:(id<MTLDevice>)self descriptor:descriptor];
    m2a_plugin_log_bb_stall((id<MTLDevice>)self, "heap", t0, descriptor ? (uint64_t)descriptor.size : 0ULL, 2000ULL);
    return h;
}

- (id<MTLArgumentEncoder>)newArgumentEncoderWithArguments:(NSArray *)arguments {
    return [[M2AArgumentEncoder alloc] initWithDevice:(id<MTLDevice>)self arguments:arguments];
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
    uint64_t t0 = m2a_plugin_bb_prof_enabled() ? m2a_dev_now_ns() : 0ULL;
    id<MTLLibrary> lib = [[M2ALibrary alloc] initWithDevice:(id<MTLDevice>)self
                                                     data:(NSData *)data
                                                     type:MTLLibraryTypeExecutable];
    m2a_plugin_log_bb_stall((id<MTLDevice>)self, "lib_d", t0, data ? (uint64_t)[data length] : 0ULL, 2000ULL);
    return lib;
}

- (id<MTLLibrary>)newLibraryWithFile:(NSString *)filepath error:(NSError **)error {
    uint64_t t0 = m2a_plugin_bb_prof_enabled() ? m2a_dev_now_ns() : 0ULL;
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
    m2a_plugin_log_bb_stall((id<MTLDevice>)self, "lib_f", t0, (uint64_t)nr, 2000ULL);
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

#ifdef __APPLE__
typedef void (*m2a_codegen_reply_fn)(int32_t status, const void *reply, size_t length, const char *message);
typedef void *(*m2a_codegen_create_fn)(const char *client_name);
typedef void (*m2a_codegen_build_fn)(void *service, void *unused, uint32_t req_type,
                                     const void *req_bytes, size_t req_len,
                                     void (^reply)(int32_t, const void *, size_t, const char *));

static void *m2a_run_block_thread(void *arg) {
    @autoreleasepool {
        void (^block)(void) = (__bridge void (^)(void))arg;
        block();
    }
    return NULL;
}

static void m2a_run_on_large_stack(void (^body)(void)) {
    pthread_attr_t attr;
    pthread_t thread;
    if (pthread_attr_init(&attr) != 0) {
        body();
        return;
    }
    bool created = (pthread_attr_setstacksize(&attr, 16u << 20) == 0 &&
                    pthread_create(&thread, &attr, m2a_run_block_thread, (__bridge void *)body) == 0);
    pthread_attr_destroy(&attr);
    if (created) {
        pthread_join(thread, NULL);
    } else {
        body();
    }
}

static uint32_t m2a_dev_rd32le(const uint8_t *p) {
    uint32_t v = 0u;
    memcpy(&v, p, sizeof(v));
    return v;
}

static void *m2a_open_mtlcompiler(unsigned char outUuid[16], m2a_codegen_build_fn *outBuild) {
    static dispatch_once_t once;
    static void *s_service = NULL;
    static m2a_codegen_build_fn s_build = NULL;
    static unsigned char s_uuid[16];
    dispatch_once(&once, ^{
        static const char kFramework[] = "/System/Library/PrivateFrameworks/MTLCompiler.framework";
        char pathBuf[512];
        snprintf(pathBuf, sizeof(pathBuf), "%s/MTLCompiler", kFramework);
        void *lib = dlopen(pathBuf, RTLD_NOW);
        if (!lib) {
            static const char kPrefix[] = "/System/Library/PrivateFrameworks/MTLCompiler.framework/Versions/";
            uint32_t imgCount = _dyld_image_count();
            for (uint32_t i = 0u; i < imgCount && !lib; i++) {
                const char *imgName = _dyld_get_image_name(i);
                if (!imgName || !strstr(imgName, "/Metal.framework/")) {
                    continue;
                }
                const char *slash = strrchr(imgName, '/');
                if (!slash || strcmp(slash, "/Metal") != 0) {
                    continue;
                }
                unsigned long secSz = 0ul;
                const char *strs = (const char *)getsectiondata(
                    (const struct mach_header_64 *)_dyld_get_image_header(i),
                    "__TEXT", "__cstring", &secSz);
                for (unsigned long at = 0ul; strs && at + sizeof(kPrefix) < secSz;) {
                    const char *txt = strs + at;
                    size_t slen = strnlen(txt, secSz - at);
                    if (strncmp(txt, kPrefix, sizeof(kPrefix) - 1u) == 0 &&
                        slen > sizeof(kPrefix) &&
                        strcmp(txt + slen - 12u, "/MTLCompiler") == 0 &&
                        slen < sizeof(pathBuf)) {
                        memcpy(pathBuf, txt, slen + 1u);
                        lib = dlopen(pathBuf, RTLD_NOW);
                        if (lib) {
                            break;
                        }
                    }
                    at += slen + 1ul;
                }
            }
        }
        if (!lib) {
            snprintf(pathBuf, sizeof(pathBuf), "%s/Versions/Current/MTLCompiler", kFramework);
            lib = dlopen(pathBuf, RTLD_NOW);
        }
        if (!lib) {
            char versDir[512];
            snprintf(versDir, sizeof(versDir), "%s/Versions", kFramework);
            DIR *dp = opendir(versDir);
            if (dp) {
                unsigned long highest = 0ul;
                struct dirent *de = NULL;
                while ((de = readdir(dp)) != NULL) {
                    char *endp = NULL;
                    unsigned long v = strtoul(de->d_name, &endp, 10);
                    if (endp && *endp == '\0' && de->d_name[0] != '\0' && v > highest) {
                        highest = v;
                    }
                }
                closedir(dp);
                if (highest > 0ul) {
                    snprintf(pathBuf, sizeof(pathBuf), "%s/Versions/%lu/MTLCompiler", kFramework, highest);
                    lib = dlopen(pathBuf, RTLD_NOW);
                }
            }
        }
        if (lib) {
            m2a_codegen_create_fn createFn = (m2a_codegen_create_fn)dlsym(lib, "MTLCodeGenServiceCreate");
            s_build = (m2a_codegen_build_fn)dlsym(lib, "MTLCodeGenServiceBuildRequest");
            s_service = (createFn && s_build) ? createFn("metal2adreno") : NULL;
            Dl_info info;
            if (s_build && dladdr((const void *)s_build, &info) && info.dli_fbase) {
                const struct mach_header_64 *hdr = (const struct mach_header_64 *)info.dli_fbase;
                const uint8_t *cmd = (const uint8_t *)(hdr + 1);
                for (uint32_t i = 0u; i < hdr->ncmds; i++) {
                    const struct load_command *lc = (const struct load_command *)cmd;
                    if (lc->cmd == LC_UUID && lc->cmdsize >= sizeof(struct uuid_command)) {
                        memcpy(s_uuid, ((const struct uuid_command *)cmd)->uuid, 16u);
                        break;
                    }
                    cmd += lc->cmdsize;
                }
            }
        }
    });
    if (outUuid) {
        memcpy(outUuid, s_uuid, 16u);
    }
    if (outBuild) {
        *outBuild = s_build;
    }
    return s_service;
}

static bool m2a_codegen_service_request(uint32_t reqType,
                                        const uint8_t *reqBytes,
                                        size_t reqLen,
                                        const char *cacheDir,
                                        NSData **outMetallibRetained,
                                        bool *outCached,
                                        char *errOut,
                                        size_t errCap) {
    if (outMetallibRetained) {
        *outMetallibRetained = nil;
    }
    if (outCached) {
        *outCached = false;
    }
    if (errOut && errCap > 0u) {
        errOut[0] = '\0';
    }
    unsigned char compUuid[16];
    m2a_codegen_build_fn buildFn = NULL;
    void *service = m2a_open_mtlcompiler(compUuid, &buildFn);
    if (!service || !buildFn) {
        if (errOut && errCap > 0u) {
            snprintf(errOut, errCap, "MTLCompiler unavailable");
        }
        return false;
    }

    char cachePath[600];
    cachePath[0] = '\0';
#ifdef M2A_ENABLE_COMPILER
    if (cacheDir && cacheDir[0] != '\0' && reqBytes && reqLen > 0u) {
        uint8_t metaTag[24];
        memcpy(metaTag, "STCH", 4u);
        memcpy(metaTag + 4u, &reqType, 4u);
        memcpy(metaTag + 8u, compUuid, 16u);
        uint8_t digest[32];
        if (m2a_shader_cache_compute_digest(reqBytes, reqLen,
                                            metaTag, sizeof(metaTag),
                                            0u, 0u, 1u, digest) == M2A_OK) {
            uint64_t hi = 0ULL;
            uint64_t lo = 0ULL;
            memcpy(&hi, digest, 8u);
            memcpy(&lo, digest + 8u, 8u);
            snprintf(cachePath, sizeof(cachePath), "%s/stitch_%016llx%016llx.metallib",
                     cacheDir, (unsigned long long)hi, (unsigned long long)lo);
            int fd = open(cachePath, O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                struct stat st;
                if (fstat(fd, &st) == 0 && st.st_size >= 88 && st.st_size <= (off_t)(16u << 20)) {
                    size_t fsz = (size_t)st.st_size;
                    void *fbuf = malloc(fsz);
                    if (fbuf) {
                        size_t got = 0u;
                        while (got < fsz) {
                            ssize_t n = read(fd, (uint8_t *)fbuf + got, fsz - got);
                            if (n <= 0) {
                                break;
                            }
                            got += (size_t)n;
                        }
                        if (got == fsz && memcmp(fbuf, "MTLB", 4u) == 0) {
                            NSData *cached = [[NSData alloc] initWithBytes:fbuf length:fsz];
                            free(fbuf);
                            close(fd);
                            if (cached) {
                                if (outMetallibRetained) {
                                    *outMetallibRetained = cached;
                                } else {
                                    [cached release];
                                }
                                if (outCached) {
                                    *outCached = true;
                                }
                                return true;
                            }
                        } else {
                            free(fbuf);
                        }
                    }
                }
                close(fd);
            }
        }
    }
#else
    (void)cacheDir;
#endif

    static pthread_mutex_t g_codegen_lock = PTHREAD_MUTEX_INITIALIZER;
    __block NSData *builtData = nil;
    __block bool gotReply = false;
    char msgBuf[128];
    msgBuf[0] = '\0';
    char *msgPtr = msgBuf;
    size_t msgCap = sizeof(msgBuf);

    pthread_mutex_lock(&g_codegen_lock);
    m2a_run_on_large_stack(^{
        buildFn(service, NULL, reqType, reqBytes, reqLen,
                ^(int32_t status, const void *reply, size_t length, const char *why) {
                    gotReply = true;
                    uint32_t hdrLen = 0u;
                    uint32_t warnLen = 0u;
                    const uint8_t *rp = (const uint8_t *)reply;
                    if (rp && length >= 16u) {
                        hdrLen = m2a_dev_rd32le(rp + 8u);
                        warnLen = m2a_dev_rd32le(rp + 12u);
                    }
                    if (status != 0 || !rp || length < 16u ||
                        (uint64_t)hdrLen + (uint64_t)warnLen >= (uint64_t)length) {
                        if (why && why[0] != '\0') {
                            snprintf(msgPtr, msgCap, "%s", why);
                        } else {
                            snprintf(msgPtr, msgCap, "codegen status=%d len=%zu", status, length);
                        }
                        return;
                    }
                    size_t mlbOff = (size_t)hdrLen + (size_t)warnLen;
                    size_t mlbLen = length - mlbOff;
                    builtData = [[NSData alloc] initWithBytes:(rp + mlbOff) length:mlbLen];
                });
    });
    pthread_mutex_unlock(&g_codegen_lock);

    if (!builtData || [builtData length] < 4u) {
        if (!gotReply && msgBuf[0] == '\0') {
            snprintf(msgBuf, sizeof(msgBuf), "no codegen reply");
        }
        if (errOut && errCap > 0u) {
            snprintf(errOut, errCap, "%s", msgBuf[0] != '\0' ? msgBuf : "empty metallib");
        }
        [builtData release];
        return false;
    }

    if (cachePath[0] != '\0' && [builtData length] >= 88u &&
        memcmp([builtData bytes], "MTLB", 4u) == 0) {
        char tmpPath[640];
        snprintf(tmpPath, sizeof(tmpPath), "%s.%d.tmp", cachePath, (int)getpid());
        int wfd = open(tmpPath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (wfd >= 0) {
            const uint8_t *wb = (const uint8_t *)[builtData bytes];
            size_t wlen = (size_t)[builtData length];
            size_t written = 0u;
            while (written < wlen) {
                ssize_t n = write(wfd, wb + written, wlen - written);
                if (n <= 0) {
                    break;
                }
                written += (size_t)n;
            }
            close(wfd);
            if (written != wlen || rename(tmpPath, cachePath) != 0) {
                (void)unlink(tmpPath);
            }
        }
    }

    if (outMetallibRetained) {
        *outMetallibRetained = builtData;
    } else {
        [builtData release];
    }
    return true;
}
#endif

- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor
                                            error:(NSError **)error {
    NSArray *graphs = nil;
    NSArray *funcs = nil;
    const char *gname = "STITCHED_LIBRARY";
    if (descriptor) {
        if ([descriptor respondsToSelector:@selector(functionGraphs)]) {
            graphs = ((id (*)(id, SEL))objc_msgSend)(descriptor, @selector(functionGraphs));
            if (graphs && [graphs count] > 0u) {
                id g0 = [graphs objectAtIndex:0u];
                if (g0 && [g0 respondsToSelector:@selector(functionName)]) {
                    NSString *nm = ((id (*)(id, SEL))objc_msgSend)(g0, @selector(functionName));
                    if (nm && [nm UTF8String]) {
                        gname = [nm UTF8String];
                    }
                }
            }
        }
        if ([descriptor respondsToSelector:@selector(functions)]) {
            funcs = ((id (*)(id, SEL))objc_msgSend)(descriptor, @selector(functions));
        }
    }
#ifdef __APPLE__
    NSUInteger ngraphs = graphs ? [graphs count] : 0u;
    NSUInteger nfuncs = funcs ? [funcs count] : 0u;
    NSString *dag = nil;
    if (ngraphs > 0u && nfuncs > 0u && [self respondsToSelector:@selector(newDagStringWithGraphs:)]) {
        dag = ((id (*)(id, SEL, id))objc_msgSend)(self, @selector(newDagStringWithGraphs:), graphs);
    }
    const char *dagUtf8 = dag ? [dag UTF8String] : NULL;
    if (dagUtf8 && dagUtf8[0] != '\0' && nfuncs > 0u) {
        size_t cap = 4096u;
        size_t len = 0u;
        uint8_t *req = (uint8_t *)malloc(cap);
        bool reqOk = (req != NULL);
        #define M2A_ST_APPEND(ptr, nbytes) do { \
            size_t _nb = (size_t)(nbytes); \
            if (reqOk) { \
                if (len + _nb > cap) { \
                    size_t ncap = cap * 2u; \
                    while (ncap < len + _nb) ncap *= 2u; \
                    uint8_t *nbuf = (uint8_t *)realloc(req, ncap); \
                    if (!nbuf) { reqOk = false; } else { req = nbuf; cap = ncap; } \
                } \
                if (reqOk && _nb > 0u) { memcpy(req + len, (ptr), _nb); len += _nb; } \
            } \
        } while (0)
        #define M2A_ST_U32(val) do { uint32_t _v = (uint32_t)(val); M2A_ST_APPEND(&_v, 4u); } while (0)

        M2A_ST_U32(0x64616720u); /* 'dag ' */
        M2A_ST_APPEND(dagUtf8, strlen(dagUtf8) + 1u);
        M2A_ST_U32(0x6e756d66u); /* 'numf' */
        M2A_ST_U32((uint32_t)nfuncs);
        for (id fn in funcs) {
            NSData *bc = [fn respondsToSelector:@selector(extractRawBitcode)]
                             ? [((M2AFunction *)fn) extractRawBitcode]
                             : nil;
            if (!bc || [bc length] == 0u) {
                reqOk = false;
                break;
            }
            M2A_ST_U32(0x62697463u); /* 'bitc' */
            M2A_ST_U32((uint32_t)[bc length]);
            M2A_ST_APPEND([bc bytes], [bc length]);
        }
        M2A_ST_U32(0x6e756d73u); /* 'nums' */
        M2A_ST_U32(0u);
        M2A_ST_U32(0x7074666du); /* 'ptfm' */
        M2A_ST_U32(0u);
        M2A_ST_U32(0x61726964u); /* 'arid' */
        M2A_ST_U32(0u);
        #undef M2A_ST_U32
        #undef M2A_ST_APPEND

        [dag release];
        if (reqOk) {
            struct m2a_plugin_device_state *st = m2a_plugin_device_state_for((id)self);
            const char *cdir = (st && st->shader_cache_dir[0] != '\0') ? st->shader_cache_dir : NULL;
            NSData *metallibData = nil;
            bool cachedHit = false;
            char errBuf[96];
            bool ok = m2a_codegen_service_request(14u, req, len, cdir,
                                                  &metallibData, &cachedHit,
                                                  errBuf, sizeof(errBuf));
            free(req);
            {
                char sline[160];
                snprintf(sline, sizeof(sline),
                         "M2A_STITCH ok=%d c=%d g=%.36s nfn=%u mlb=%zu err=%.28s",
                         ok ? 1 : 0, cachedHit ? 1 : 0, gname, (unsigned)nfuncs,
                         metallibData ? (size_t)[metallibData length] : 0u,
                         errBuf[0] != '\0' ? errBuf : "-");
                m2a_plugin_diag_note((id<MTLDevice>)self, "STCH", gname, ok ? "1" : "0", sline);
#ifdef __APPLE__
                {
                    const char *pn = getprogname();
                    if (pn && strcmp(pn, "iconservicesagent") == 0) {
                        atomic_store_explicit(&g_m2a_icon_post_stitch, true, memory_order_release);
                    }
                }
#endif
            }
            if (ok && metallibData) {
                id<MTLLibrary> lib = [[M2ALibrary alloc] initWithDevice:(id<MTLDevice>)self
                                                                   data:metallibData
                                                                   type:MTLLibraryTypeExecutable];
                [metallibData release];
                if (lib) {
                    if (error) {
                        *error = nil;
                    }
                    return lib;
                }
            }
            [metallibData release];
        } else {
            free(req);
            char sline[160];
            snprintf(sline, sizeof(sline),
                     "M2A_STITCH ok=0 c=0 g=%.36s nfn=%u mlb=0 err=bitcode",
                     gname, (unsigned)nfuncs);
            m2a_plugin_diag_note((id<MTLDevice>)self, "STCH", gname, "bc", sline);
        }
    } else {
        [dag release];
    }
    if (error) {
        *error = [NSError errorWithDomain:@"com.metal2adreno.library"
                                     code:-1
                                 userInfo:@{NSLocalizedDescriptionKey: @"stitched library compile failed"}];
    }
    return nil;
#else
    (void)error;
    m2a_plugin_diag_hit((id<MTLDevice>)self, M2A_DIAG_STITCHED_LIBRARY,
                        gname, (uint64_t)(graphs ? [graphs count] : 0u),
                        (uint64_t)(funcs ? [funcs count] : 0u));
    return [self newDefaultLibrary];
#endif
}

- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor
                       destinationBinaryArchive:(id)archive
                                          error:(NSError **)error {
    (void)archive;
    return [self newLibraryWithStitchedDescriptor:descriptor error:error];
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
    uint64_t t0 = m2a_plugin_bb_prof_enabled() ? m2a_dev_now_ns() : 0ULL;
    id<MTLRenderPipelineState> pso = [[M2ARenderPipelineState alloc] initWithDevice:(id<MTLDevice>)self
                                                                           descriptor:descriptor
                                                                                error:error];
    if (!pso) {
        long code = (error && *error) ? (long)[*error code] : -1L;
        m2a_plugin_log_api_fail((id<MTLDevice>)self, "rpso", code);
    }
    m2a_plugin_log_bb_stall((id<MTLDevice>)self, "pso", t0, 0ULL, 2000ULL);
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
    uint64_t t0 = m2a_plugin_bb_prof_enabled() ? m2a_dev_now_ns() : 0ULL;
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
    m2a_plugin_log_bb_stall((id<MTLDevice>)self, "cpso", t0, 0ULL, 2000ULL);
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
    uint64_t t0 = m2a_plugin_bb_prof_enabled() ? m2a_dev_now_ns() : 0ULL;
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
    m2a_plugin_log_bb_stall((id<MTLDevice>)self, "cpso", t0, 0ULL, 2000ULL);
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
    return [[M2ATextureLayout alloc] initWithDevice:(id<MTLDevice>)self
                                         descriptor:descriptor
                               isHeapOrBufferBacked:backed];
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
