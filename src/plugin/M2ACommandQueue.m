#include "M2APlugin.h"
#include "m2a/m2a_compiler.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <sys/sysctl.h>
#endif

@interface MTLRenderPassColorAttachmentDescriptorArray (M2APrivateFastLookup)
- (MTLRenderPassColorAttachmentDescriptor *)_descriptorAtIndex:(NSUInteger)index;
@end

static _Atomic(Class) g_m2a_tex_cls = Nil;
static _Atomic(Class) g_m2a_buf_cls = Nil;
static _Atomic(Class) g_m2a_samp_cls = Nil;
static _Atomic(Class) g_m2a_ca_arr_cls = Nil;
static atomic_bool    g_m2a_ca_arr_fast = false;

static inline BOOL m2a_is_m2a_tex(id obj) {
    if (!obj) {
        return NO;
    }
    Class c = atomic_load_explicit(&g_m2a_tex_cls, memory_order_relaxed);
    if (!c) {
        c = [M2ATexture class];
        atomic_store_explicit(&g_m2a_tex_cls, c, memory_order_relaxed);
    }
    return (object_getClass(obj) == c) || [obj isKindOfClass:c];
}

static inline BOOL m2a_is_m2a_buf(id obj) {
    if (!obj) {
        return NO;
    }
    Class c = atomic_load_explicit(&g_m2a_buf_cls, memory_order_relaxed);
    if (!c) {
        c = [M2ABuffer class];
        atomic_store_explicit(&g_m2a_buf_cls, c, memory_order_relaxed);
    }
    return (object_getClass(obj) == c) || [obj isKindOfClass:c];
}

static inline BOOL m2a_is_m2a_samp(id obj) {
    if (!obj) {
        return NO;
    }
    Class c = atomic_load_explicit(&g_m2a_samp_cls, memory_order_relaxed);
    if (!c) {
        c = [M2ASamplerState class];
        atomic_store_explicit(&g_m2a_samp_cls, c, memory_order_relaxed);
    }
    return (object_getClass(obj) == c) || [obj isKindOfClass:c];
}

static inline BOOL m2a_ca_arr_has_fast_lookup(id colorArr) {
    Class arrCls = object_getClass(colorArr);
    Class cached = atomic_load_explicit(&g_m2a_ca_arr_cls, memory_order_acquire);
    if (arrCls == cached && cached != Nil) {
        return atomic_load_explicit(&g_m2a_ca_arr_fast, memory_order_relaxed) ? YES : NO;
    }
    BOOL fast = [colorArr respondsToSelector:@selector(_descriptorAtIndex:)];
    atomic_store_explicit(&g_m2a_ca_arr_fast, fast ? true : false, memory_order_relaxed);
    atomic_store_explicit(&g_m2a_ca_arr_cls, arrCls, memory_order_release);
    return fast;
}

static inline void m2a_cb_retain_resource(M2ACommandBuffer *cb, id resource) {
    if (cb && cb->_retainedReferences && resource) {
        uint32_t h = (uint32_t)((((uintptr_t)resource >> 4) ^
                                 ((uintptr_t)resource >> 12)) & 255u);
        os_unfair_lock_lock(&cb->_retainLock);
        if (cb->_retainedCache[h] == (uintptr_t)resource) {
            os_unfair_lock_unlock(&cb->_retainLock);
            return;
        }
        cb->_retainedCache[h] = (uintptr_t)resource;
        [cb->_retainedObjects addObject:resource];
        os_unfair_lock_unlock(&cb->_retainLock);
    }
}

static inline void m2a_enc_retain_resource(M2ACommandBuffer *cb,
                                           uintptr_t *encCache,
                                           id resource) {
    if (!resource || !cb || !cb->_retainedReferences) {
        return;
    }
    uint32_t h = (uint32_t)((((uintptr_t)resource >> 4) ^
                             ((uintptr_t)resource >> 12)) & 15u);
    if (encCache[h] == (uintptr_t)resource) {
        return;
    }
    m2a_cb_retain_resource(cb, resource);
    encCache[h] = (uintptr_t)resource;
}

static inline void m2a_zero_unbound_buf_slots(uint8_t *map,
                                              uint32_t sectionBase,
                                              uint32_t slots,
                                              uint32_t boundMask) {
    if (slots == 0u) {
        return;
    }
    uint32_t fullMask = (slots >= 32u) ? 0xffffffffu : ((1u << slots) - 1u);
    uint32_t zmask = fullMask & ~boundMask;
    while (zmask != 0u) {
        uint32_t s = (uint32_t)__builtin_ctz(zmask);
        zmask &= (zmask - 1u);
        memset(map + (size_t)(sectionBase + s) * M2A_BINDLESS_BUF_DESC_SIZE,
               0, M2A_BINDLESS_BUF_DESC_SIZE);
    }
}

#ifdef __APPLE__
static pthread_once_t            g_m2a_tb_once = PTHREAD_ONCE_INIT;
static mach_timebase_info_data_t g_m2a_tb = { 0u, 0u };
static void m2a_init_timebase(void) {
    mach_timebase_info(&g_m2a_tb);
}
__attribute__((constructor)) static void m2a_init_timebase_ctor(void) {
    mach_timebase_info(&g_m2a_tb);
}
#endif

static double m2a_media_time_now(void) {
#ifdef __APPLE__
    if (__builtin_expect(g_m2a_tb.denom == 0u, 0)) {
        (void)pthread_once(&g_m2a_tb_once, m2a_init_timebase);
    }
    uint64_t t = mach_absolute_time();
    if (g_m2a_tb.denom == 0u) {
        return (double)t * 1e-9;
    }
    return ((double)t * (double)g_m2a_tb.numer) / ((double)g_m2a_tb.denom * 1e9);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
#endif
}

static uint64_t m2a_now_ns(void) {
#ifdef __APPLE__
    if (__builtin_expect(g_m2a_tb.denom == 0u, 0)) {
        (void)pthread_once(&g_m2a_tb_once, m2a_init_timebase);
    }
    uint64_t t = mach_absolute_time();
    uint64_t num = g_m2a_tb.numer;
    uint64_t den = g_m2a_tb.denom;
    if (den == 0u || num == den) {
        return t;
    }
    return (t / den) * num + ((t % den) * num) / den;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

static inline uint64_t m2a_thread_cpu_ns(void) {
#ifdef __APPLE__
    thread_basic_info_data_t bi;
    mach_msg_type_number_t cnt = THREAD_BASIC_INFO_COUNT;
    if (thread_info(pthread_mach_thread_np(pthread_self()),
                    THREAD_BASIC_INFO,
                    (thread_info_t)&bi,
                    &cnt) == KERN_SUCCESS) {
        uint64_t us = ((uint64_t)bi.user_time.seconds + (uint64_t)bi.system_time.seconds) * 1000000ULL +
                      (uint64_t)bi.user_time.microseconds + (uint64_t)bi.system_time.microseconds;
        return us * 1000ULL;
    }
    return 0ULL;
#else
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

static inline uint64_t m2a_now_ticks(void) {
#ifdef __APPLE__
    return mach_absolute_time();
#else
    return m2a_now_ns();
#endif
}

static inline uint64_t m2a_ticks_to_us(uint64_t ticks) {
#ifdef __APPLE__
    if (__builtin_expect(g_m2a_tb.denom == 0u, 0)) {
        (void)pthread_once(&g_m2a_tb_once, m2a_init_timebase);
    }
    uint64_t num = g_m2a_tb.numer;
    uint64_t den = g_m2a_tb.denom;
    if (den == 0u || num == den) {
        return ticks / 1000ULL;
    }
    return ((ticks / den) * num + ((ticks % den) * num) / den) / 1000ULL;
#else
    return ticks / 1000ULL;
#endif
}

static pthread_once_t g_m2a_bc_once = PTHREAD_ONCE_INIT;
static bool           g_m2a_bc_env = false;

static inline bool m2a_is_backboardd(void) {
    return m2a_plugin_is_backboardd();
}

static inline bool m2a_is_wallpaper(void) {
    static int s_wp = -1;
    if (__builtin_expect(s_wp < 0, 0)) {
        const char *p = getprogname();
        s_wp = (p && strncmp(p, "MercuryPoster", 13) == 0) ? 1 : 0;
    }
    return s_wp != 0;
}
static atomic_uint_fast32_t g_m2a_wp_ts_logged = 0u;
static atomic_uint_fast32_t g_m2a_wp_sched_cnt = 0u;
static atomic_uint_fast32_t g_m2a_wp_pres_cnt = 0u;
static atomic_uint_fast32_t g_m2a_wp_sig_cnt = 0u;
static atomic_uint_fast32_t g_m2a_wp_wus_cnt = 0u;
static atomic_uint_fast32_t g_m2a_wp_xreg_cnt = 0u;
static atomic_uint_fast32_t g_m2a_wp_comp_cnt = 0u;
static atomic_bool          g_m2a_wp_sync_logged = false;

#ifdef __APPLE__
static inline void m2a_scan_bo_dwords(struct m2a_bo *bo, uint64_t bytes,
                                      uint32_t *out_nz, uint32_t *out_tot,
                                      uint32_t *out_px0, uint32_t *out_pxm) {
    uint32_t nz = 0u, px0 = 0u, pxm = 0u;
    uint32_t sampled = 0u;
    uint64_t total_dw = bytes / 4ULL;
    const uint32_t *p = (bo && total_dw > 0ULL) ? (const uint32_t *)m2a_bo_cpu_map(bo) : NULL;
    if (p) {
        uint64_t step = (total_dw > 4096ULL) ? (total_dw / 4096ULL) : 1ULL;
        for (uint64_t idx = 0ULL; idx < total_dw && sampled < 4096u; idx += step, sampled++) {
            uint32_t v = p[idx];
            if (v != 0u) {
                if (nz == 0u) {
                    px0 = v;
                }
                nz++;
            }
        }
        pxm = p[total_dw / 2ULL];
    }
    *out_nz = nz;
    *out_tot = sampled;
    *out_px0 = px0;
    *out_pxm = pxm;
}
#endif

static inline void m2a_prof_record_set_ticks(uint64_t t0);

struct m2a_cb_prof_state {
    atomic_uint_fast64_t last_log_ns;
    atomic_uint_fast64_t last_commit_ns;
    atomic_uint_fast32_t enc_prof_seq;
    atomic_uint_fast32_t cb;
    atomic_uint_fast32_t rp_gm;
    atomic_uint_fast32_t rp_sys;
    atomic_uint_fast32_t rp_bin;
    atomic_uint_fast32_t coal;
    atomic_uint_fast32_t dr_ds;
    atomic_uint_fast32_t dr_fb;
    atomic_uint_fast32_t dr_dc;
    atomic_uint_fast32_t dr_ls;
    atomic_uint_fast32_t dr_mm;
    atomic_uint_fast32_t dr_ot;
    atomic_uint_fast32_t draws;
    atomic_uint_fast32_t fb_draws;
    atomic_uint_fast32_t gm_bins;
    atomic_uint_fast32_t oob_cnt;
    atomic_uint_fast32_t mm_mem;
    atomic_uint_fast32_t mm_res;
    atomic_uint_fast32_t mm_oth;
    atomic_uint_fast32_t noop_cnt;
    atomic_uint_fast32_t pruned_cnt;
    atomic_uint_fast32_t rp_sys_clr;
    atomic_uint_fast32_t rp_sys_clr3d;
    atomic_uint_fast32_t c3_elided;
    atomic_uint_fast32_t fb_raw_bar;
    atomic_uint_fast32_t fb_war_bar;
    atomic_uint_fast32_t fb_raw_fs;
    atomic_uint_fast32_t fb_raw_dm;
    atomic_uint_fast32_t fb_raw_gm;
    atomic_uint_fast32_t hoisted_haz;
    atomic_uint_fast32_t hf_fstex;
    atomic_uint_fast32_t hf_vstex;
    atomic_uint_fast32_t hf_fsbuf;
    atomic_uint_fast32_t hf_vsbuf;
    atomic_uint_fast32_t hf_vb;
    atomic_uint_fast32_t hf_ibo;
    atomic_uint_fast32_t sys_sz[4];
    atomic_uint_fast32_t hw_flushes;
    atomic_uint_fast32_t cb_alloc;
    atomic_uint_fast32_t cb_drop;
    atomic_uint_fast32_t cb_empty;
    atomic_uint_fast64_t enc_us;
    atomic_uint_fast64_t rp_begin_us;
    atomic_uint_fast64_t rp_draw_us;
    atomic_uint_fast64_t rp_end_us;
    atomic_uint_fast64_t rp_set_us;
    atomic_uint_fast64_t wait_us;
    atomic_uint_fast64_t sync_us;
    atomic_uint_fast64_t sub_us;
    atomic_uint_fast64_t sub_ioctl_us;
    atomic_uint_fast64_t gpu_us;
    atomic_uint_fast64_t gap_us;
    atomic_bool          sample_next_hw;
    atomic_uint_fast32_t rp_ts_seq;
};
static struct m2a_cb_prof_state g_m2a_cb_prof;

static inline void m2a_prof_record_set_ticks(uint64_t t0) {
    if (t0 > 0ULL) {
        uint64_t t1 = m2a_now_ticks();
        if (t1 > t0) {
            (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.rp_set_us,
                                            t1 - t0,
                                            memory_order_relaxed);
        }
    }
}

struct m2a_rp_top_snap {
    uint32_t w;
    uint32_t h;
    uint32_t cc;
    uint32_t d;
    uint32_t fbd;
    uint32_t ob;
    uint32_t nb;
    uint8_t  mmask;
    uint8_t  wmask;
    uint8_t  rmask;
    uint8_t  load_op;
    uint8_t  hb;
    uint8_t  cpp[3];
};
struct m2a_g24_prof_snap {
    uint32_t nb;
    uint32_t draws;
    uint32_t fb_draws;
    uint32_t sw;
    uint32_t fr;
    uint32_t hr;
    uint32_t pvt;
    uint32_t pvt_draws;
    uint32_t s64_draws;
    uint32_t ep_draws;
    uint32_t code;
    uint8_t  ti;
    uint8_t  cm;
    uint8_t  ov;
    uint8_t  hb;
    uint8_t  stx_cnt;
    uint8_t  stx_lin;
    uint8_t  stx_ubwc;
    uint8_t  stx_ios;
    uint8_t  ltx_slot;
    uint8_t  ltx_fmt;
    uint8_t  ltx_sm;
    uint8_t  ltx_buf;
    uint16_t ltx_u;
    uint32_t ltx_w;
    uint32_t ltx_h;
    uint32_t ov_draws;
    uint32_t nf_draws;
    uint32_t fb_war;
    uint8_t  d0_l0;
    uint8_t  d0_f1;
    uint8_t  d0_fb;
    uint8_t  d0_bl;
    uint8_t  d0_wm;
    uint8_t  d0_kill;
    uint8_t  d0_sc;
    uint8_t  d0_ios;
    uint8_t  d0_tm;
    uint8_t  d0_ub;
    uint8_t  d0_pt;
    uint8_t  d0_va;
    uint8_t  d0_af;
    uint8_t  d0_as;
    uint8_t  d0_vb_idx;
    uint16_t d0_vb_mask;
    uint32_t d0_pitch;
    uint32_t d0_vb_sz;
    float    d0_floats[8];
    uint8_t  d0_has_floats;
    uint8_t  d0_elided;
    uint8_t  d0_rej;
    uint8_t  d0_indexed;
    uint8_t  d0_stride;
    float    d0_vb2[16];
    uint32_t d0_vb2_sz;
    uint32_t d0_vc;
    char     d0_fn[48];
    char     d0_vfn[48];
    char     fn[48];
    char     fbfn[48];
};
static pthread_mutex_t g_m2a_rp_top_lock = PTHREAD_MUTEX_INITIALIZER;
static struct m2a_rp_top_snap g_m2a_top_fb;
static struct m2a_rp_top_snap g_m2a_top_mm;
static struct m2a_g24_prof_snap g_m2a_g24_snap;
static struct m2a_g24_prof_snap g_m2a_g24_lo_snap;
static struct m2a_g24_prof_snap g_m2a_g8_snap;
static struct m2a_g24_prof_snap g_m2a_smx_snap;
struct m2a_rp_sh_snap {
    uint32_t             draws;
    uint32_t             sum_kpx;
    uint64_t             sum_work;
    uint8_t              cnt;
    struct m2a_rp_sh_bin bins[4];
};
static struct m2a_rp_sh_snap g_m2a_g24_sh;
static struct m2a_rp_sh_snap g_m2a_g8_sh;
static atomic_uint_fast64_t g_m2a_g24_sh_max_work = 0;
static atomic_uint_fast64_t g_m2a_g8_sh_max_work = 0;

static void m2a_record_sh_hist(BOOL isG24, uint32_t draws,
                               const struct m2a_rp_sh_bin *bins, uint8_t cnt) {
    if (!bins || cnt == 0u) {
        return;
    }
    uint32_t sumKpx = 0u;
    uint64_t sumWork = 0ULL;
    for (uint8_t si = 0u; si < cnt && si < 4u; si++) {
        sumKpx += bins[si].kpx;
        sumWork += bins[si].work;
    }
    if (sumWork == 0ULL) {
        sumWork = (uint64_t)sumKpx;
    }
    atomic_uint_fast64_t *maxAtom = isG24 ? &g_m2a_g24_sh_max_work : &g_m2a_g8_sh_max_work;
    uint64_t curMax = (uint64_t)atomic_load_explicit(maxAtom, memory_order_relaxed);
    if (sumWork > curMax) {
        pthread_mutex_lock(&g_m2a_rp_top_lock);
        struct m2a_rp_sh_snap *dstSh = isG24 ? &g_m2a_g24_sh : &g_m2a_g8_sh;
        if (sumWork > dstSh->sum_work) {
            dstSh->draws = draws;
            dstSh->sum_kpx = sumKpx;
            dstSh->sum_work = sumWork;
            dstSh->cnt = cnt;
            memcpy(dstSh->bins, bins, sizeof(dstSh->bins));
            atomic_store_explicit(maxAtom, sumWork, memory_order_relaxed);
        }
        pthread_mutex_unlock(&g_m2a_rp_top_lock);
    }
}
static uint32_t g_m2a_g24_cnt;
static uint32_t g_m2a_g24_cand;
static uint32_t g_m2a_g24_elided;
static uint32_t g_m2a_g24_part_elided;
static uint32_t g_m2a_g24_l_load;
static uint32_t g_m2a_g24_l_clear;
static uint32_t g_m2a_g24_l_dc;
static uint8_t  g_m2a_g24_cand_rej;
struct m2a_c3_d0_snap {
    uint32_t cnt;
    uint32_t elided;
    uint32_t w;
    uint32_t h;
    uint32_t vc;
    uint32_t vbm;
    uint8_t  rej;
    uint8_t  st;
    uint8_t  bl;
    uint8_t  wm;
    uint8_t  kill;
    uint8_t  sc;
    uint8_t  pt;
    uint8_t  ix;
    float    fl[8];
    char     fn[32];
    char     vf[32];
};
static struct m2a_c3_d0_snap g_m2a_c3_d0_snap;
static uint32_t g_m2a_oob_w;
static uint32_t g_m2a_oob_h;
static uint8_t  g_m2a_oob_r;
static pthread_mutex_t g_m2a_sid_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_m2a_sid_id[4];
static uint32_t g_m2a_sid_cnt[4];
static os_unfair_lock g_m2a_bb_seq_lock = OS_UNFAIR_LOCK_INIT;
static uint32_t g_m2a_bb_note_gen = 0u;
static uint32_t g_m2a_bb_comm_seq = 0u;
static uint32_t g_m2a_bb_done_seq = 0u;

static void m2a_bb_note_commit_enter(id<MTLDevice> dev) {
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(dev);
    if (!st || !st->core_dev) {
        return;
    }
    os_unfair_lock_lock(&g_m2a_bb_seq_lock);
    uint32_t gen = ++g_m2a_bb_note_gen;
    uint32_t comm = ++g_m2a_bb_comm_seq;
    uint32_t done = g_m2a_bb_done_seq;
    m2a_device_send_bb_seq_note(st->core_dev, gen, comm, done);
    os_unfair_lock_unlock(&g_m2a_bb_seq_lock);
}

static void m2a_bb_note_commit_done(id<MTLDevice> dev) {
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(dev);
    if (!st || !st->core_dev) {
        return;
    }
    os_unfair_lock_lock(&g_m2a_bb_seq_lock);
    uint32_t gen = ++g_m2a_bb_note_gen;
    uint32_t done = ++g_m2a_bb_done_seq;
    uint32_t comm = g_m2a_bb_comm_seq;
    m2a_device_send_bb_seq_note(st->core_dev, gen, comm, done);
    os_unfair_lock_unlock(&g_m2a_bb_seq_lock);
}

static inline bool m2a_bo_needs_host_dcache_sync(const struct m2a_bo *bo) {
    if (!bo || bo->handle == 0u || bo->logical_size == 0ULL) {
        return false;
    }
    if ((bo->flags & (M2A_BO_HOST_IMPORTED | M2A_BO_GPU_READ_WRITE)) !=
        (M2A_BO_HOST_IMPORTED | M2A_BO_GPU_READ_WRITE)) {
        return false;
    }
    if ((bo->flags & M2A_BO_IOSURFACE) != 0u &&
        bo->logical_size > (12ULL * 1024ULL * 1024ULL)) {
        return false;
    }
    return true;
}

static void m2a_bb_record_sid(uint32_t sid) {
    if (sid == 0u) {
        return;
    }
    pthread_mutex_lock(&g_m2a_sid_lock);
    int free_i = -1;
    for (int i = 0; i < 4; i++) {
        if (g_m2a_sid_id[i] == sid) {
            g_m2a_sid_cnt[i]++;
            pthread_mutex_unlock(&g_m2a_sid_lock);
            return;
        }
        if (g_m2a_sid_id[i] == 0u && free_i < 0) {
            free_i = i;
        }
    }
    if (free_i >= 0) {
        g_m2a_sid_id[free_i] = sid;
        g_m2a_sid_cnt[free_i] = 1u;
    }
    pthread_mutex_unlock(&g_m2a_sid_lock);
}

static inline BOOL m2a_bb_tex_is_identity_swizzle(MTLTextureSwizzleChannels ch) {
    if (ch.red == 0 && ch.green == 0 && ch.blue == 0 && ch.alpha == 0) {
        return YES;
    }
    return ch.red == MTLTextureSwizzleRed &&
           ch.green == MTLTextureSwizzleGreen &&
           ch.blue == MTLTextureSwizzleBlue &&
           ch.alpha == MTLTextureSwizzleAlpha;
}

static inline uint32_t m2a_bb_shadow_base_fmt(uint32_t hwFmt) {
    if (hwFmt == M2A_FMT_BGRA8_UNORM || hwFmt == M2A_FMT_BGRA8_SRGB) {
        return M2A_FMT_BGRA8_UNORM;
    }
    if (hwFmt == M2A_FMT_RGBA8_UNORM || hwFmt == M2A_FMT_RGBA8_SRGB) {
        return M2A_FMT_RGBA8_UNORM;
    }
    return 0u;
}

static inline BOOL m2a_bb_tex_shadow_eligible(M2ATexture *tex) {
    if (!tex || tex->_iosurface == NULL || tex->_iosurfacePlane != 0u ||
        tex->_bo == NULL || !tex->_hasHwLayout ||
        tex->_hwLayout.tile_mode != A7XX_TILE_LINEAR ||
        tex->_width < 512u || tex->_height < 512u ||
        tex->_depth != 1u || tex->_mipmapLevelCount != 1u ||
        tex->_arrayLength != 1u || tex->_sampleCount > 1u ||
        tex->_bufferOffset != 0u ||
        tex->_parentRelativeLevel != 0u || tex->_parentRelativeSlice != 0u ||
        m2a_bb_shadow_base_fmt(tex->_hwFormat) == 0u) {
        return NO;
    }
    return m2a_bb_tex_is_identity_swizzle(tex->_swizzle);
}

static uint64_t m2a_iosurf_linear_va(IOSurfaceRef surf) {
    if (!surf) {
        return 0ULL;
    }
    void *linVa = IOSurfaceGetBaseAddress(surf);
    if (!linVa) {
        if (IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL) == 0) {
            linVa = IOSurfaceGetBaseAddress(surf);
            (void)IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
        }
    }
    return (uint64_t)(uintptr_t)linVa;
}

void m2a_bb_shadow_invalidate_sid(struct m2a_plugin_device_state *st, uint32_t sid) {
    if (!st || sid == 0u ||
        atomic_load_explicit(&st->bb_shadow_count, memory_order_acquire) == 0u) {
        return;
    }
    uint64_t unregVa = 0ULL;
    BOOL unregDpu = NO;
    BOOL unregXproc = NO;
    struct m2a_bo *relLinBO = NULL;
    pthread_mutex_lock(&st->bb_shadow_lock);
    uint32_t cnt = atomic_load_explicit(&st->bb_shadow_count, memory_order_relaxed);
    for (uint32_t i = 0u; i < cnt && i < M2A_BB_SHADOW_MAX; i++) {
        struct m2a_bb_ubwc_shadow *e = &st->bb_shadows[i];
        if (e->sid == sid) {
            e->valid = NO;
            if (e->dpu_ubwc_registered) {
                unregDpu = YES;
                unregVa = e->linear_va;
                e->dpu_ubwc_registered = NO;
            }
            if (e->xproc_ubwc_registered) {
                unregXproc = YES;
                if (unregVa == 0ULL) {
                    unregVa = e->linear_va;
                }
                e->xproc_ubwc_registered = NO;
            }
            e->dpu_ubwc_attempted = NO;
            e->dpu_ubwc_tries = 0u;
            e->last_dpu_try_ns = 0ULL;
            e->xproc_ubwc_attempted = NO;
            e->xproc_ubwc_pending_reg = NO;
            e->xproc_registered_seed = 0u;
            e->render_count = 0u;
            e->linear_stale = NO;
            e->linear_va = 0ULL;
            e->idle_sync_seq++;
            relLinBO = e->linear_bo;
            e->linear_bo = NULL;
            (void)atomic_fetch_add_explicit(&st->bb_sh_inval, 1u, memory_order_relaxed);
            break;
        }
    }
    pthread_mutex_unlock(&st->bb_shadow_lock);
    if (relLinBO) {
        m2a_bo_release(relLinBO);
    }
    if (unregVa != 0ULL && st->core_dev) {
        if (unregDpu) {
            (void)m2a_device_register_ubwc_shadow(st->core_dev, unregVa,
                                                  0ULL, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
        }
        if (unregXproc) {
            (void)m2a_device_xproc_ubwc_unregister(st->core_dev, unregVa);
        }
    }
}

static void m2a_bb_shadow_finish_evict(struct m2a_device *coreDev,
                                       struct m2a_bo *evictLinBO,
                                       uint64_t evictVa,
                                       BOOL evictDpu,
                                       BOOL evictXproc) {
    if (evictLinBO) {
        m2a_bo_release(evictLinBO);
    }
    if (evictVa != 0ULL && coreDev) {
        if (evictDpu) {
            (void)m2a_device_register_ubwc_shadow(coreDev, evictVa,
                                                  0ULL, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
        }
        if (evictXproc) {
            (void)m2a_device_xproc_ubwc_unregister(coreDev, evictVa);
        }
    }
}

static inline BOOL m2a_is_display_swapchain_dims(uint32_t w, uint32_t h) {
    return ((w >= 1000u && h >= 2000u) || (w >= 2000u && h >= 1000u));
}

static BOOL m2a_bb_shadow_prepare_rt(struct m2a_plugin_device_state *st,
                                     M2ATexture *tex,
                                     BOOL isBB,
                                     struct m2a_bo **outBO,
                                     struct a7xx_tex_layout *outLayout,
                                     BOOL *outNeedSyncIn,
                                     uint32_t *outSid) {
    if (!st || !st->core_dev || !tex || tex->_iosurface == NULL ||
        !outBO || !outLayout || !outNeedSyncIn || !outSid) {
        return NO;
    }
    uint32_t baseFmt = m2a_bb_shadow_base_fmt(tex->_hwFormat);
    if (baseFmt == 0u) {
        return NO;
    }
    uint32_t sid = (uint32_t)IOSurfaceGetID(tex->_iosurface);
    if (sid == 0u) {
        return NO;
    }
    uint32_t curSeed = (uint32_t)IOSurfaceGetSeed(tex->_iosurface);
    const struct m2a_chip_info *chip = m2a_device_chip_info(st->core_dev);
    uint32_t w = (uint32_t)tex->_width;
    uint32_t h = (uint32_t)tex->_height;
    if (isBB && !(baseFmt == M2A_FMT_BGRA8_UNORM &&
                  m2a_is_display_swapchain_dims(w, h))) {
        return NO;
    }

    pthread_mutex_lock(&st->bb_shadow_lock);
    uint32_t cnt = atomic_load_explicit(&st->bb_shadow_count, memory_order_relaxed);
    int foundIdx = -1;
    for (uint32_t i = 0u; i < cnt && i < M2A_BB_SHADOW_MAX; i++) {
        if (st->bb_shadows[i].sid == sid) {
            foundIdx = (int)i;
            break;
        }
    }
    struct m2a_bb_ubwc_shadow *entry = NULL;
    BOOL newlyAdded = NO;
    uint64_t evictVa = 0ULL;
    BOOL evictDpu = NO;
    BOOL evictXproc = NO;
    struct m2a_bo *evictLinBO = NULL;
    if (foundIdx >= 0) {
        entry = &st->bb_shadows[foundIdx];
        if (entry->width != w || entry->height != h || entry->base_fmt != baseFmt) {
            if (entry->dpu_ubwc_registered) {
                evictDpu = YES;
                evictVa = entry->linear_va;
            }
            if (entry->xproc_ubwc_registered) {
                evictXproc = YES;
                if (evictVa == 0ULL) {
                    evictVa = entry->linear_va;
                }
            }
            evictLinBO = entry->linear_bo;
            if (entry->shadow_bo) {
                m2a_bo_release(entry->shadow_bo);
            }
            memset(entry, 0, sizeof(*entry));
            entry->sid = sid;
        }
    } else if (cnt < M2A_BB_SHADOW_MAX) {
        entry = &st->bb_shadows[cnt];
        memset(entry, 0, sizeof(*entry));
        entry->sid = sid;
        newlyAdded = YES;
    } else {
        uint32_t lruIdx = 0u;
        uint64_t minUsed = UINT64_MAX;
        for (uint32_t i = 0u; i < M2A_BB_SHADOW_MAX; i++) {
            if (st->bb_shadows[i].last_used < minUsed) {
                minUsed = st->bb_shadows[i].last_used;
                lruIdx = i;
            }
        }
        entry = &st->bb_shadows[lruIdx];
        if (entry->dpu_ubwc_registered) {
            evictDpu = YES;
            evictVa = entry->linear_va;
        }
        if (entry->xproc_ubwc_registered) {
            evictXproc = YES;
            if (evictVa == 0ULL) {
                evictVa = entry->linear_va;
            }
        }
        evictLinBO = entry->linear_bo;
        if (entry->shadow_bo) {
            m2a_bo_release(entry->shadow_bo);
        }
        memset(entry, 0, sizeof(*entry));
        entry->sid = sid;
    }

    if (isBB && !entry->dpu_ubwc_registered && entry->dpu_ubwc_tries >= 5u) {
        entry->valid = NO;
        entry->last_used = atomic_fetch_add_explicit(&st->bb_shadow_seq, 1ULL, memory_order_relaxed) + 1ULL;
        if (newlyAdded) {
            atomic_store_explicit(&st->bb_shadow_count, cnt + 1u, memory_order_release);
        }
        pthread_mutex_unlock(&st->bb_shadow_lock);
        m2a_bb_shadow_finish_evict(st->core_dev, evictLinBO, evictVa, evictDpu, evictXproc);
        return NO;
    }

    if (!isBB && !entry->shadow_bo && entry->render_count == 0u) {
        entry->width = w;
        entry->height = h;
        entry->base_fmt = baseFmt;
        entry->render_count = 1u;
        entry->valid = NO;
        entry->last_used = atomic_fetch_add_explicit(&st->bb_shadow_seq, 1ULL, memory_order_relaxed) + 1ULL;
        if (newlyAdded) {
            atomic_store_explicit(&st->bb_shadow_count, cnt + 1u, memory_order_release);
        }
        pthread_mutex_unlock(&st->bb_shadow_lock);
        m2a_bb_shadow_finish_evict(st->core_dev, evictLinBO, evictVa, evictDpu, evictXproc);
        return NO;
    }

    if (!entry->shadow_bo) {
        struct a7xx_tex_desc td;
        memset(&td, 0, sizeof(td));
        td.format = baseFmt;
        td.type = A7XX_TEX_TYPE_2D;
        td.width = w;
        td.height = h;
        td.depth = 1u;
        td.mip_levels = 1u;
        td.array_layers = 1u;
        td.samples = 1u;
        td.usage_flags = M2A_TEX_USAGE_SHADER_READ |
                         M2A_TEX_USAGE_RENDER_TARGET |
                         M2A_TEX_USAGE_ALLOW_UBWC;
        struct a7xx_tex_layout shLayout;
        if (a7xx_tex_layout_init(&shLayout, &td, chip) != M2A_OK ||
            shLayout.tile_mode != A7XX_TILE_3 || !shLayout.ubwc_enabled) {
            pthread_mutex_unlock(&st->bb_shadow_lock);
            return NO;
        }
        struct m2a_bo *shBO = NULL;
        if (m2a_bo_alloc(st->core_dev, shLayout.total_size,
                         M2A_BO_GPU_READ_WRITE | M2A_BO_EXPLICIT_SYNC,
                         true, &shBO) != M2A_OK || !shBO) {
            pthread_mutex_unlock(&st->bb_shadow_lock);
            return NO;
        }
        struct a7xx_tex_view_desc view;
        memset(&view, 0, sizeof(view));
        view.layout = &shLayout;
        view.base_iova = shBO->iova;
        view.base_mip = 0u;
        view.mip_count = 1u;
        view.base_layer = 0u;
        view.layer_count = 1u;
        view.format_override = baseFmt;
        BOOL okUnorm = (a7xx_pack_tex_const64(entry->const64_unorm, &view) == M2A_OK);
        view.format_override = (baseFmt == M2A_FMT_RGBA8_UNORM)
                                   ? M2A_FMT_RGBA8_SRGB
                                   : M2A_FMT_BGRA8_SRGB;
        BOOL okSrgb = (a7xx_pack_tex_const64(entry->const64_srgb, &view) == M2A_OK);
        if (!okUnorm || !okSrgb) {
            m2a_bo_release(shBO);
            pthread_mutex_unlock(&st->bb_shadow_lock);
            return NO;
        }
        entry->width = w;
        entry->height = h;
        entry->base_fmt = baseFmt;
        entry->shadow_bo = shBO;
        entry->shadow_layout = shLayout;
        entry->has_const64_unorm = okUnorm;
        entry->has_const64_srgb = okSrgb;
        entry->valid = NO;
        if (newlyAdded) {
            atomic_store_explicit(&st->bb_shadow_count, cnt + 1u, memory_order_release);
        }
    }

    entry->render_count++;
    BOOL needSyncIn = (!entry->valid || entry->last_seed != curSeed);
    entry->valid = YES;
    entry->last_seed = curSeed;
    entry->last_used = atomic_fetch_add_explicit(&st->bb_shadow_seq, 1ULL, memory_order_relaxed) + 1ULL;
    BOOL needRegDpuUbwc = NO;
    BOOL needRegXproc = NO;
    BOOL needUpdateXprocSeed = NO;
    uint64_t updXprocVa = entry->linear_va;
    struct a7xx_tex_layout regLayout = entry->shadow_layout;
    if (isBB) {
        if (!entry->dpu_ubwc_registered && entry->render_count >= 2u &&
            entry->dpu_ubwc_tries < 5u && baseFmt == M2A_FMT_BGRA8_UNORM &&
            m2a_is_display_swapchain_dims(w, h) &&
            entry->shadow_layout.tile_mode == A7XX_TILE_3 &&
            entry->shadow_layout.ubwc_enabled) {
            struct timespec dts;
            clock_gettime(CLOCK_MONOTONIC, &dts);
            uint64_t nowNs = (uint64_t)dts.tv_sec * 1000000000ULL + (uint64_t)dts.tv_nsec;
            if (entry->last_dpu_try_ns == 0ULL ||
                (nowNs > entry->last_dpu_try_ns &&
                 (nowNs - entry->last_dpu_try_ns) >= 50000000ULL)) {
                entry->last_dpu_try_ns = nowNs;
                entry->dpu_ubwc_tries++;
                entry->dpu_ubwc_attempted = YES;
                needRegDpuUbwc = YES;
            }
        }
    } else {
        if (!entry->xproc_ubwc_attempted && !entry->xproc_ubwc_registered &&
            !entry->xproc_ubwc_pending_reg && entry->render_count >= 2u &&
            entry->shadow_layout.tile_mode == A7XX_TILE_3 &&
            entry->shadow_layout.ubwc_enabled) {
            entry->xproc_ubwc_attempted = YES;
            entry->xproc_ubwc_pending_reg = YES;
            needRegXproc = YES;
        } else if (entry->xproc_ubwc_registered &&
                   entry->xproc_registered_seed != curSeed &&
                   updXprocVa != 0ULL) {
            needUpdateXprocSeed = YES;
        }
    }
    *outBO = m2a_bo_retain(entry->shadow_bo);
    *outLayout = entry->shadow_layout;
    *outNeedSyncIn = needSyncIn;
    *outSid = sid;
    pthread_mutex_unlock(&st->bb_shadow_lock);

    m2a_bb_shadow_finish_evict(st->core_dev, evictLinBO, evictVa, evictDpu, evictXproc);
    if (needRegDpuUbwc && *outBO) {
        uint64_t linVa = m2a_iosurf_linear_va(tex->_iosurface);
        if (linVa != 0ULL &&
            m2a_device_register_ubwc_shadow(st->core_dev,
                                            linVa,
                                            (*outBO)->handle,
                                            regLayout.slices[0].offset,
                                            regLayout.slices[0].pitch,
                                            regLayout.ubwc_slices[0].offset,
                                            regLayout.ubwc_slices[0].pitch,
                                            w, h, 0u) == M2A_OK) {
            pthread_mutex_lock(&st->bb_shadow_lock);
            uint32_t curCnt = atomic_load_explicit(&st->bb_shadow_count, memory_order_relaxed);
            for (uint32_t i = 0u; i < curCnt && i < M2A_BB_SHADOW_MAX; i++) {
                struct m2a_bb_ubwc_shadow *e = &st->bb_shadows[i];
                if (e->sid == sid && e->shadow_bo == *outBO) {
                    e->dpu_ubwc_registered = YES;
                    e->linear_va = linVa;
                    break;
                }
            }
            pthread_mutex_unlock(&st->bb_shadow_lock);
        }
    }
    if (needRegXproc && *outBO) {
        /* Defer 0x7104 kernel registration until GPU completion of this CB so
         * cross-process consumers never import an unrendered or half-written UBWC shadow. */
        uint64_t linVa = m2a_iosurf_linear_va(tex->_iosurface);
        pthread_mutex_lock(&st->bb_shadow_lock);
        uint32_t curCnt = atomic_load_explicit(&st->bb_shadow_count, memory_order_relaxed);
        for (uint32_t i = 0u; i < curCnt && i < M2A_BB_SHADOW_MAX; i++) {
            struct m2a_bb_ubwc_shadow *e = &st->bb_shadows[i];
            if (e->sid == sid && e->shadow_bo == *outBO) {
                if (linVa != 0ULL) {
                    e->linear_va = linVa;
                    e->xproc_registered_seed = curSeed;
                } else {
                    e->xproc_ubwc_pending_reg = NO;
                }
                break;
            }
        }
        pthread_mutex_unlock(&st->bb_shadow_lock);
    } else if (needUpdateXprocSeed && updXprocVa != 0ULL) {
        if (m2a_device_xproc_ubwc_update_seed(st->core_dev, updXprocVa,
                                              curSeed, NULL) == M2A_OK) {
            pthread_mutex_lock(&st->bb_shadow_lock);
            uint32_t curCnt = atomic_load_explicit(&st->bb_shadow_count, memory_order_relaxed);
            for (uint32_t i = 0u; i < curCnt && i < M2A_BB_SHADOW_MAX; i++) {
                struct m2a_bb_ubwc_shadow *e = &st->bb_shadows[i];
                if (e->sid == sid && e->linear_va == updXprocVa) {
                    e->xproc_registered_seed = curSeed;
                    break;
                }
            }
            pthread_mutex_unlock(&st->bb_shadow_lock);
        }
    }

    (void)atomic_fetch_add_explicit(&st->bb_sh_rt_hits, 1u, memory_order_relaxed);
    return YES;
}

static void m2a_xproc_log_milestone(struct m2a_plugin_device_state *st,
                                    M2ATexture *tex,
                                    uint64_t hits,
                                    uint32_t w,
                                    uint32_t h) {
    if (hits == 1ULL || hits == 100ULL || hits == 1000ULL ||
        hits == 5000ULL || hits == 20000ULL) {
        uint64_t imps = (uint64_t)atomic_load_explicit(&st->xproc_imports, memory_order_relaxed);
        uint64_t miss = (uint64_t)atomic_load_explicit(&st->xproc_misses, memory_order_relaxed);
        uint64_t mm = (uint64_t)atomic_load_explicit(&st->xproc_seed_mismatch, memory_order_relaxed);
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "M2A_XPROC_UBWC hits=%llu imp=%llu miss=%llu mm=%llu last=%ux%u",
                 (unsigned long long)hits, (unsigned long long)imps,
                 (unsigned long long)miss, (unsigned long long)mm, w, h);
        m2a_plugin_send_log_note_async([tex device], msg);
    }
}

static BOOL m2a_xproc_shadow_lookup_tex(struct m2a_plugin_device_state *st,
                                        M2ATexture *tex,
                                        struct m2a_bo **outBO,
                                        struct a7xx_tex_layout *outLayout,
                                        uint32_t outConst64[16]) {
    if (!st || !st->core_dev || !tex || tex->_iosurface == NULL ||
        !m2a_bb_tex_shadow_eligible(tex)) {
        return NO;
    }
    uint32_t baseFmt = m2a_bb_shadow_base_fmt(tex->_hwFormat);
    uint32_t sid = (uint32_t)IOSurfaceGetID(tex->_iosurface);
    if (baseFmt == 0u || sid == 0u) {
        return NO;
    }
    uint32_t curSeed = (uint32_t)IOSurfaceGetSeed(tex->_iosurface);
    uint32_t w = (uint32_t)tex->_width;
    uint32_t h = (uint32_t)tex->_height;
    BOOL wantSrgb = (tex->_hwFormat == M2A_FMT_BGRA8_SRGB ||
                     tex->_hwFormat == M2A_FMT_RGBA8_SRGB);
    uint64_t cbSeq = (uint64_t)atomic_load_explicit(&st->xproc_cb_seq, memory_order_relaxed);

    uint32_t expectedGen = 0u;
    BOOL fastHit = NO;
    BOOL fastMiss = NO;
    pthread_mutex_lock(&st->xproc_shadow_lock);
    for (uint32_t i = 0u; i < M2A_XPROC_SHADOW_MAX; i++) {
        struct m2a_xproc_ubwc_cache *e = &st->xproc_shadows[i];
        if (e->sid == sid) {
            BOOL sameSeqWin = (cbSeq != 0ULL && cbSeq >= e->last_validated_cb_seq);
            uint64_t seqDelta = sameSeqWin ? (cbSeq - e->last_validated_cb_seq) : UINT64_MAX;
            if (e->valid && e->shadow_bo != NULL &&
                e->width == w && e->height == h && e->base_fmt == baseFmt &&
                e->last_seed == curSeed && sameSeqWin && seqDelta < 4ULL) {
                e->last_used = atomic_fetch_add_explicit(&st->xproc_shadow_seq, 1ULL, memory_order_relaxed) + 1ULL;
                if (outBO) {
                    *outBO = e->shadow_bo;
                }
                if (outLayout) {
                    *outLayout = e->shadow_layout;
                }
                if (outConst64) {
                    memcpy(outConst64,
                           (wantSrgb && e->has_const64_srgb) ? e->const64_srgb : e->const64_unorm,
                           sizeof(e->const64_unorm));
                }
                fastHit = YES;
                break;
            }
            if (!e->valid && e->last_seed == curSeed && sameSeqWin && seqDelta < 60ULL) {
                fastMiss = YES;
                break;
            }
            if (e->valid && e->shadow_bo != NULL &&
                e->width == w && e->height == h && e->base_fmt == baseFmt) {
                expectedGen = e->kernel_gen;
            }
            break;
        }
    }
    pthread_mutex_unlock(&st->xproc_shadow_lock);
    if (fastHit) {
        uint64_t hits = (uint64_t)atomic_fetch_add_explicit(&st->xproc_hits, 1u, memory_order_relaxed) + 1ULL;
        m2a_xproc_log_milestone(st, tex, hits, w, h);
        return YES;
    }
    if (fastMiss) {
        return NO;
    }

    uint64_t linVa = m2a_iosurf_linear_va(tex->_iosurface);
    if (linVa == 0ULL) {
        return NO;
    }

    struct m2a_xproc_ubwc_info info;
    memset(&info, 0, sizeof(info));
    m2a_status_t stRpc = m2a_device_xproc_ubwc_lookup_import(st->core_dev, linVa, expectedGen, &info);
    if (stRpc != M2A_OK || info.accepted == 0u ||
        info.width != w || info.height != h || info.base_fmt != baseFmt ||
        info.ios_seed != curSeed) {
        if (stRpc == M2A_OK && info.accepted != 0u && info.ios_seed != curSeed) {
            (void)atomic_fetch_add_explicit(&st->xproc_seed_mismatch, 1u, memory_order_relaxed);
        } else {
            (void)atomic_fetch_add_explicit(&st->xproc_misses, 1u, memory_order_relaxed);
        }
        struct m2a_bo *relBO = NULL;
        pthread_mutex_lock(&st->xproc_shadow_lock);
        int pick = -1, freeIdx = -1, lruIdx = 0;
        uint64_t minUsed = UINT64_MAX;
        for (uint32_t i = 0u; i < M2A_XPROC_SHADOW_MAX; i++) {
            struct m2a_xproc_ubwc_cache *e = &st->xproc_shadows[i];
            if (e->sid == sid) {
                pick = (int)i;
                break;
            }
            if (e->sid == 0u && freeIdx < 0) {
                freeIdx = (int)i;
            }
            if (e->last_used < minUsed) {
                minUsed = e->last_used;
                lruIdx = (int)i;
            }
        }
        if (pick < 0) {
            pick = (freeIdx >= 0) ? freeIdx : lruIdx;
        }
        struct m2a_xproc_ubwc_cache *e = &st->xproc_shadows[pick];
        relBO = e->shadow_bo;
        memset(e, 0, sizeof(*e));
        e->sid = sid;
        e->last_seed = curSeed;
        e->last_validated_cb_seq = cbSeq;
        e->last_used = atomic_fetch_add_explicit(&st->xproc_shadow_seq, 1ULL, memory_order_relaxed) + 1ULL;
        pthread_mutex_unlock(&st->xproc_shadow_lock);
        if (relBO) {
            m2a_bo_release(relBO);
        }
        return NO;
    }

    struct m2a_bo *impBO = NULL;
    struct a7xx_tex_layout impLayout;
    uint32_t cUnorm[16], cSrgb[16];
    BOOL haveNewBO = NO;
    if (info.handle != 0ULL) {
        const struct m2a_chip_info *chip = m2a_device_chip_info(st->core_dev);
        struct a7xx_tex_desc td;
        memset(&td, 0, sizeof(td));
        td.format = baseFmt;
        td.type = A7XX_TEX_TYPE_2D;
        td.width = w;
        td.height = h;
        td.depth = 1u;
        td.mip_levels = 1u;
        td.array_layers = 1u;
        td.samples = 1u;
        td.usage_flags = M2A_TEX_USAGE_SHADER_READ |
                         M2A_TEX_USAGE_RENDER_TARGET |
                         M2A_TEX_USAGE_ALLOW_UBWC;
        if (a7xx_tex_layout_init(&impLayout, &td, chip) != M2A_OK ||
            impLayout.tile_mode != A7XX_TILE_3 || !impLayout.ubwc_enabled ||
            impLayout.slices[0].offset != info.data_offset ||
            impLayout.slices[0].pitch != info.data_pitch ||
            impLayout.ubwc_slices[0].offset != info.meta_offset ||
            impLayout.ubwc_slices[0].pitch != info.meta_pitch ||
            info.bytes < impLayout.total_size) {
            return NO;
        }
        if (m2a_bo_wrap_imported_handle(st->core_dev, info.handle, info.bytes,
                                        M2A_BO_GPU_READ_ONLY, &impBO) != M2A_OK || !impBO) {
            return NO;
        }
        struct a7xx_tex_view_desc view;
        memset(&view, 0, sizeof(view));
        view.layout = &impLayout;
        view.base_iova = impBO->iova;
        view.base_mip = 0u;
        view.mip_count = 1u;
        view.base_layer = 0u;
        view.layer_count = 1u;
        view.format_override = baseFmt;
        if (a7xx_pack_tex_const64(cUnorm, &view) != M2A_OK) {
            m2a_bo_release(impBO);
            return NO;
        }
        view.format_override = (baseFmt == M2A_FMT_RGBA8_UNORM)
                                   ? M2A_FMT_RGBA8_SRGB
                                   : M2A_FMT_BGRA8_SRGB;
        if (a7xx_pack_tex_const64(cSrgb, &view) != M2A_OK) {
            m2a_bo_release(impBO);
            return NO;
        }
        haveNewBO = YES;
        (void)atomic_fetch_add_explicit(&st->xproc_imports, 1u, memory_order_relaxed);
    }

    struct m2a_bo *oldRelBO = NULL;
    BOOL ok = NO;
    pthread_mutex_lock(&st->xproc_shadow_lock);
    int pick = -1, freeIdx = -1, lruIdx = 0;
    uint64_t minUsed = UINT64_MAX;
    for (uint32_t i = 0u; i < M2A_XPROC_SHADOW_MAX; i++) {
        struct m2a_xproc_ubwc_cache *e = &st->xproc_shadows[i];
        if (e->sid == sid) {
            pick = (int)i;
            break;
        }
        if (e->sid == 0u && freeIdx < 0) {
            freeIdx = (int)i;
        }
        if (e->last_used < minUsed) {
            minUsed = e->last_used;
            lruIdx = (int)i;
        }
    }
    if (pick < 0) {
        pick = (freeIdx >= 0) ? freeIdx : lruIdx;
    }
    struct m2a_xproc_ubwc_cache *e = &st->xproc_shadows[pick];
    if (haveNewBO) {
        oldRelBO = e->shadow_bo;
        memset(e, 0, sizeof(*e));
        e->sid = sid;
        e->width = w;
        e->height = h;
        e->base_fmt = baseFmt;
        e->shadow_bo = impBO;
        e->shadow_layout = impLayout;
        memcpy(e->const64_unorm, cUnorm, sizeof(cUnorm));
        memcpy(e->const64_srgb, cSrgb, sizeof(cSrgb));
        e->has_const64_unorm = YES;
        e->has_const64_srgb = YES;
        e->valid = YES;
    }
    if (e->sid == sid && e->valid && e->shadow_bo != NULL &&
        e->width == w && e->height == h && e->base_fmt == baseFmt &&
        (haveNewBO || e->kernel_gen == info.gen)) {
        e->last_seed = curSeed;
        e->kernel_gen = info.gen;
        e->last_validated_cb_seq = cbSeq;
        e->last_used = atomic_fetch_add_explicit(&st->xproc_shadow_seq, 1ULL, memory_order_relaxed) + 1ULL;
        if (outBO) {
            *outBO = e->shadow_bo;
        }
        if (outLayout) {
            *outLayout = e->shadow_layout;
        }
        if (outConst64) {
            memcpy(outConst64,
                   (wantSrgb && e->has_const64_srgb) ? e->const64_srgb : e->const64_unorm,
                   sizeof(e->const64_unorm));
        }
        ok = YES;
    }
    pthread_mutex_unlock(&st->xproc_shadow_lock);
    if (oldRelBO) {
        m2a_bo_release(oldRelBO);
    }
    if (ok) {
        uint64_t hits = (uint64_t)atomic_fetch_add_explicit(&st->xproc_hits, 1u, memory_order_relaxed) + 1ULL;
        m2a_xproc_log_milestone(st, tex, hits, w, h);
    }
    return ok;
}

static BOOL m2a_bb_shadow_lookup_tex_ex(struct m2a_plugin_device_state *st,
                                         M2ATexture *tex,
                                         struct m2a_bo **outBO,
                                         struct a7xx_tex_layout *outLayout,
                                         uint32_t outConst64[16],
                                         BOOL allowXproc) {
    if (!st || !tex || tex->_iosurface == NULL || tex->_iosurfacePlane != 0u ||
        tex->_width < 512u || tex->_height < 512u ||
        tex->_depth != 1u || tex->_mipmapLevelCount != 1u ||
        tex->_arrayLength != 1u || tex->_sampleCount > 1u ||
        tex->_bufferOffset != 0u ||
        tex->_parentRelativeLevel != 0u || tex->_parentRelativeSlice != 0u ||
        !m2a_bb_tex_is_identity_swizzle(tex->_swizzle)) {
        return NO;
    }
    uint32_t baseFmt = m2a_bb_shadow_base_fmt(tex->_hwFormat);
    if (baseFmt == 0u) {
        return NO;
    }
    uint32_t sid = (uint32_t)IOSurfaceGetID(tex->_iosurface);
    if (sid == 0u) {
        return NO;
    }
    uint32_t curSeed = (uint32_t)IOSurfaceGetSeed(tex->_iosurface);
    uint32_t w = (uint32_t)tex->_width;
    uint32_t h = (uint32_t)tex->_height;

    if (atomic_load_explicit(&st->bb_shadow_count, memory_order_acquire) > 0u) {
        pthread_mutex_lock(&st->bb_shadow_lock);
        uint32_t cnt = atomic_load_explicit(&st->bb_shadow_count, memory_order_relaxed);
        BOOL hit = NO;
        for (uint32_t i = 0u; i < cnt && i < M2A_BB_SHADOW_MAX; i++) {
            struct m2a_bb_ubwc_shadow *e = &st->bb_shadows[i];
            if (e->sid == sid && e->valid && e->shadow_bo != NULL &&
                e->width == w && e->height == h && e->base_fmt == baseFmt &&
                e->last_seed == curSeed) {
                e->last_used = atomic_fetch_add_explicit(&st->bb_shadow_seq, 1ULL, memory_order_relaxed) + 1ULL;
                if (outBO) {
                    *outBO = e->shadow_bo;
                }
                if (outLayout) {
                    *outLayout = e->shadow_layout;
                }
                if (outConst64) {
                    BOOL wantSrgb = (tex->_hwFormat == M2A_FMT_BGRA8_SRGB ||
                                     tex->_hwFormat == M2A_FMT_RGBA8_SRGB);
                    if (wantSrgb && e->has_const64_srgb) {
                        memcpy(outConst64, e->const64_srgb, sizeof(e->const64_srgb));
                    } else {
                        memcpy(outConst64, e->const64_unorm, sizeof(e->const64_unorm));
                    }
                }
                hit = YES;
                break;
            }
        }
        pthread_mutex_unlock(&st->bb_shadow_lock);
        if (hit) {
            (void)atomic_fetch_add_explicit(&st->bb_sh_tex_hits, 1u, memory_order_relaxed);
            return YES;
        }
    }
    if (allowXproc && m2a_is_backboardd()) {
        return m2a_xproc_shadow_lookup_tex(st, tex, outBO, outLayout, outConst64);
    }
    return NO;
}

static BOOL m2a_bb_shadow_lookup_tex(struct m2a_plugin_device_state *st,
                                     M2ATexture *tex,
                                     struct m2a_bo **outBO,
                                     struct a7xx_tex_layout *outLayout,
                                     uint32_t outConst64[16]) {
    return m2a_bb_shadow_lookup_tex_ex(st, tex, outBO, outLayout, outConst64, YES);
}

static void m2a_cb_prof_maybe_log(id<MTLDevice> dev, uint64_t now_ns) {
    uint64_t prev = atomic_load_explicit(&g_m2a_cb_prof.last_log_ns, memory_order_relaxed);
    if (prev == 0ULL) {
        atomic_compare_exchange_strong_explicit(&g_m2a_cb_prof.last_log_ns, &prev, now_ns,
                                                memory_order_acq_rel, memory_order_relaxed);
        return;
    }
    if (now_ns <= prev || (now_ns - prev) < 8000000000ULL) {
        return;
    }
    if (!atomic_compare_exchange_strong_explicit(&g_m2a_cb_prof.last_log_ns, &prev, now_ns,
                                                 memory_order_acq_rel, memory_order_relaxed)) {
        return;
    }
    uint32_t cb = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.cb, 0u, memory_order_acq_rel);
    if (cb == 0u) {
        return;
    }
    uint32_t gm = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.rp_gm, 0u, memory_order_acq_rel);
    uint32_t sys = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.rp_sys, 0u, memory_order_acq_rel);
    uint32_t bin = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.rp_bin, 0u, memory_order_acq_rel);
    uint32_t coal = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.coal, 0u, memory_order_acq_rel);
    uint32_t dr_ds = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.dr_ds, 0u, memory_order_acq_rel);
    uint32_t dr_fb = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.dr_fb, 0u, memory_order_acq_rel);
    uint32_t dr_dc = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.dr_dc, 0u, memory_order_acq_rel);
    uint32_t dr_ls = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.dr_ls, 0u, memory_order_acq_rel);
    uint32_t dr_mm = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.dr_mm, 0u, memory_order_acq_rel);
    uint32_t dr_ot = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.dr_ot, 0u, memory_order_acq_rel);
    uint32_t draws = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.draws, 0u, memory_order_acq_rel);
    uint32_t fb_draws = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.fb_draws, 0u, memory_order_acq_rel);
    uint32_t gm_bins = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.gm_bins, 0u, memory_order_acq_rel);
    uint32_t oob_cnt = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.oob_cnt, 0u, memory_order_acq_rel);
    uint32_t mm_mem = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.mm_mem, 0u, memory_order_acq_rel);
    uint32_t mm_res = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.mm_res, 0u, memory_order_acq_rel);
    uint32_t mm_oth = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.mm_oth, 0u, memory_order_acq_rel);
    uint32_t noop_cnt = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.noop_cnt, 0u, memory_order_acq_rel);
    uint32_t pruned_cnt = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.pruned_cnt, 0u, memory_order_acq_rel);
    uint32_t sys_clr = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.rp_sys_clr, 0u, memory_order_acq_rel);
    uint32_t sys_clr3d = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.rp_sys_clr3d, 0u, memory_order_acq_rel);
    uint32_t c3_el = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.c3_elided, 0u, memory_order_acq_rel);
    uint32_t fb_raw_bar = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.fb_raw_bar, 0u, memory_order_acq_rel);
    uint32_t fb_war_bar = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.fb_war_bar, 0u, memory_order_acq_rel);
    uint32_t fb_raw_fs = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.fb_raw_fs, 0u, memory_order_acq_rel);
    uint32_t fb_raw_dm = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.fb_raw_dm, 0u, memory_order_acq_rel);
    uint32_t fb_raw_gm = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.fb_raw_gm, 0u, memory_order_acq_rel);
    uint32_t hoisted_haz = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.hoisted_haz, 0u, memory_order_acq_rel);
    uint32_t hf_fstex = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.hf_fstex, 0u, memory_order_acq_rel);
    uint32_t hf_vstex = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.hf_vstex, 0u, memory_order_acq_rel);
    uint32_t hf_fsbuf = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.hf_fsbuf, 0u, memory_order_acq_rel);
    uint32_t hf_vsbuf = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.hf_vsbuf, 0u, memory_order_acq_rel);
    uint32_t hf_vb = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.hf_vb, 0u, memory_order_acq_rel);
    uint32_t hf_ibo = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.hf_ibo, 0u, memory_order_acq_rel);
    uint32_t sys_sz0 = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.sys_sz[0], 0u, memory_order_acq_rel);
    uint32_t sys_sz1 = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.sys_sz[1], 0u, memory_order_acq_rel);
    uint32_t sys_sz2 = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.sys_sz[2], 0u, memory_order_acq_rel);
    uint32_t sys_sz3 = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.sys_sz[3], 0u, memory_order_acq_rel);
    uint32_t hw_flushes = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.hw_flushes, 0u, memory_order_acq_rel);
    uint32_t cb_al = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.cb_alloc, 0u, memory_order_acq_rel);
    uint32_t cb_dr = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.cb_drop, 0u, memory_order_acq_rel);
    uint32_t cb_em = (uint32_t)atomic_exchange_explicit(&g_m2a_cb_prof.cb_empty, 0u, memory_order_acq_rel);
    struct m2a_rp_top_snap topFb;
    struct m2a_rp_top_snap topMm;
    struct m2a_g24_prof_snap g24Snap;
    struct m2a_g24_prof_snap g24LoSnap;
    struct m2a_g24_prof_snap g8Snap;
    struct m2a_g24_prof_snap smxSnap;
    struct m2a_rp_sh_snap g24Sh;
    struct m2a_rp_sh_snap g8Sh;
    uint32_t g24Cnt = 0u, g24Cand = 0u, g24Elided = 0u, g24PartElided = 0u;
    uint32_t g24LLoad = 0u, g24LClear = 0u, g24LDc = 0u;
    uint8_t g24CandRej = 0u;
    struct m2a_c3_d0_snap c3Snap;
    uint32_t oobW = 0u, oobH = 0u;
    uint8_t oobR = 0u;
    pthread_mutex_lock(&g_m2a_rp_top_lock);
    topFb = g_m2a_top_fb;
    topMm = g_m2a_top_mm;
    g24Snap = g_m2a_g24_snap;
    g24LoSnap = g_m2a_g24_lo_snap;
    g8Snap = g_m2a_g8_snap;
    smxSnap = g_m2a_smx_snap;
    g24Sh = g_m2a_g24_sh;
    g8Sh = g_m2a_g8_sh;
    g24Cnt = g_m2a_g24_cnt;
    g24Cand = g_m2a_g24_cand;
    g24Elided = g_m2a_g24_elided;
    g24PartElided = g_m2a_g24_part_elided;
    g24LLoad = g_m2a_g24_l_load;
    g24LClear = g_m2a_g24_l_clear;
    g24LDc = g_m2a_g24_l_dc;
    g24CandRej = g_m2a_g24_cand_rej;
    c3Snap = g_m2a_c3_d0_snap;
    oobW = g_m2a_oob_w;
    oobH = g_m2a_oob_h;
    oobR = g_m2a_oob_r;
    memset(&g_m2a_top_fb, 0, sizeof(g_m2a_top_fb));
    memset(&g_m2a_top_mm, 0, sizeof(g_m2a_top_mm));
    memset(&g_m2a_g24_snap, 0, sizeof(g_m2a_g24_snap));
    memset(&g_m2a_g24_lo_snap, 0, sizeof(g_m2a_g24_lo_snap));
    memset(&g_m2a_g8_snap, 0, sizeof(g_m2a_g8_snap));
    memset(&g_m2a_smx_snap, 0, sizeof(g_m2a_smx_snap));
    memset(&g_m2a_g24_sh, 0, sizeof(g_m2a_g24_sh));
    memset(&g_m2a_g8_sh, 0, sizeof(g_m2a_g8_sh));
    atomic_store_explicit(&g_m2a_g24_sh_max_work, 0ULL, memory_order_relaxed);
    atomic_store_explicit(&g_m2a_g8_sh_max_work, 0ULL, memory_order_relaxed);
    memset(&g_m2a_c3_d0_snap, 0, sizeof(g_m2a_c3_d0_snap));
    g_m2a_g24_cnt = 0u;
    g_m2a_g24_cand = 0u;
    g_m2a_g24_elided = 0u;
    g_m2a_g24_part_elided = 0u;
    g_m2a_g24_l_load = 0u;
    g_m2a_g24_l_clear = 0u;
    g_m2a_g24_l_dc = 0u;
    g_m2a_g24_cand_rej = 0u;
    g_m2a_oob_w = 0u;
    g_m2a_oob_h = 0u;
    g_m2a_oob_r = 0u;
    pthread_mutex_unlock(&g_m2a_rp_top_lock);
    uint32_t sid_id[4];
    uint32_t sid_cnt[4];
    pthread_mutex_lock(&g_m2a_sid_lock);
    memcpy(sid_id, g_m2a_sid_id, sizeof(sid_id));
    memcpy(sid_cnt, g_m2a_sid_cnt, sizeof(sid_cnt));
    memset(g_m2a_sid_id, 0, sizeof(g_m2a_sid_id));
    memset(g_m2a_sid_cnt, 0, sizeof(g_m2a_sid_cnt));
    pthread_mutex_unlock(&g_m2a_sid_lock);
    uint64_t enc_us = (uint64_t)atomic_exchange_explicit(&g_m2a_cb_prof.enc_us, 0ULL, memory_order_acq_rel);
    uint64_t rp_begin_us = m2a_ticks_to_us((uint64_t)atomic_exchange_explicit(&g_m2a_cb_prof.rp_begin_us, 0ULL, memory_order_acq_rel)) * 32ULL;
    uint64_t rp_draw_us = m2a_ticks_to_us((uint64_t)atomic_exchange_explicit(&g_m2a_cb_prof.rp_draw_us, 0ULL, memory_order_acq_rel)) * 32ULL;
    uint64_t rp_end_us = m2a_ticks_to_us((uint64_t)atomic_exchange_explicit(&g_m2a_cb_prof.rp_end_us, 0ULL, memory_order_acq_rel)) * 32ULL;
    uint64_t rp_set_us = m2a_ticks_to_us((uint64_t)atomic_exchange_explicit(&g_m2a_cb_prof.rp_set_us, 0ULL, memory_order_acq_rel)) * 32ULL;
    uint64_t wait_us = (uint64_t)atomic_exchange_explicit(&g_m2a_cb_prof.wait_us, 0ULL, memory_order_acq_rel);
    uint64_t sync_us = (uint64_t)atomic_exchange_explicit(&g_m2a_cb_prof.sync_us, 0ULL, memory_order_acq_rel);
    uint64_t sub_us = (uint64_t)atomic_exchange_explicit(&g_m2a_cb_prof.sub_us, 0ULL, memory_order_acq_rel);
    uint64_t sub_ioctl_us = (uint64_t)atomic_exchange_explicit(&g_m2a_cb_prof.sub_ioctl_us, 0ULL, memory_order_acq_rel);
    uint64_t gpu_us = (uint64_t)atomic_exchange_explicit(&g_m2a_cb_prof.gpu_us, 0ULL, memory_order_acq_rel);
    uint64_t gap_us = (uint64_t)atomic_exchange_explicit(&g_m2a_cb_prof.gap_us, 0ULL, memory_order_acq_rel);
    struct m2a_plugin_device_state *devSt = m2a_plugin_device_state_for(dev);
    if (devSt && devSt->core_dev) {
        NSMutableArray<NSString *> *profLines = [[NSMutableArray alloc] initWithCapacity:28];
        char line1[120];
        snprintf(line1, sizeof(line1),
                 "M2A_CB_PROF cb=%u rp=%u/%u/%u co=%u e=%llu w=%llu sy=%llu sb=%llu g=%llu gp=%llu",
                 cb, gm, sys, bin, coal,
                 (unsigned long long)enc_us, (unsigned long long)wait_us,
                 (unsigned long long)sync_us, (unsigned long long)sub_us,
                 (unsigned long long)gpu_us, (unsigned long long)gap_us);
        if (line1[0]) [profLines addObject:[NSString stringWithUTF8String:line1]];
        char line2[128];
        snprintf(line2, sizeof(line2),
                 "M2A_CB_PROF2 dr=%u/%u/%u/%u/%u/%u dw=%u/%u bn=%u ob=%u mm=%u/%u/%u sc=%u sk=%llu",
                 dr_ds, dr_fb, dr_dc, dr_ls, dr_mm, dr_ot,
                 draws, fb_draws, gm_bins, oob_cnt, mm_mem, mm_res, mm_oth, sys_clr,
                 (unsigned long long)sub_ioctl_us);
        if (line2[0]) [profLines addObject:[NSString stringWithUTF8String:line2]];
        char lineEnc[160];
        snprintf(lineEnc, sizeof(lineEnc),
                 "M2A_ENC_PROF bg=%llu dr=%llu en=%llu st=%llu e=%llu c3=%u fb=%u/%u(%u/%u/%u) hf=%u fl=%u",
                 (unsigned long long)rp_begin_us,
                 (unsigned long long)rp_draw_us,
                 (unsigned long long)rp_end_us,
                 (unsigned long long)rp_set_us,
                 (unsigned long long)enc_us,
                 sys_clr3d,
                 fb_raw_bar,
                 fb_war_bar,
                 fb_raw_fs,
                 fb_raw_dm,
                 fb_raw_gm,
                 hoisted_haz,
                 hw_flushes);
        if (lineEnc[0]) [profLines addObject:[NSString stringWithUTF8String:lineEnc]];
        char line3[208];
        if (oobR != 0u) {
            snprintf(line3, sizeof(line3),
                     "M2A_RP_TOP fb=%ux%u m=%x w=%x r=%x d=%u/%u b=%u->%u mm=%ux%u m=%x w=%x r=%x d=%u b=%u c=%u/%u/%u l=%u hb=%u no=%u pr=%u ob=%ux%u:%u",
                     topFb.w, topFb.h, topFb.mmask, topFb.wmask, topFb.rmask,
                     topFb.d, topFb.fbd, topFb.ob, topFb.nb,
                     topMm.w, topMm.h, topMm.mmask, topMm.wmask, topMm.rmask,
                     topMm.d, topMm.nb, (unsigned)topMm.cpp[0], (unsigned)topMm.cpp[1],
                     (unsigned)topMm.cpp[2], (unsigned)topMm.load_op, (unsigned)topMm.hb,
                     noop_cnt, pruned_cnt, oobW, oobH, (unsigned)oobR);
        } else {
            snprintf(line3, sizeof(line3),
                     "M2A_RP_TOP fb=%ux%u m=%x w=%x r=%x d=%u/%u b=%u->%u mm=%ux%u m=%x w=%x r=%x d=%u b=%u c=%u/%u/%u l=%u hb=%u no=%u pr=%u",
                     topFb.w, topFb.h, topFb.mmask, topFb.wmask, topFb.rmask,
                     topFb.d, topFb.fbd, topFb.ob, topFb.nb,
                     topMm.w, topMm.h, topMm.mmask, topMm.wmask, topMm.rmask,
                     topMm.d, topMm.nb, (unsigned)topMm.cpp[0], (unsigned)topMm.cpp[1],
                     (unsigned)topMm.cpp[2], (unsigned)topMm.load_op, (unsigned)topMm.hb,
                     noop_cnt, pruned_cnt);
        }
        if (line3[0]) [profLines addObject:[NSString stringWithUTF8String:line3]];
        uint64_t cur_ic_hit = (uint64_t)atomic_load_explicit(&devSt->surface_cache_hits, memory_order_relaxed);
        uint64_t cur_ic_miss = (uint64_t)atomic_load_explicit(&devSt->surface_cache_misses, memory_order_relaxed);
        static atomic_uint_fast64_t s_prev_ic_hit = 0;
        static atomic_uint_fast64_t s_prev_ic_miss = 0;
        uint64_t prev_ic_hit = (uint64_t)atomic_exchange_explicit(&s_prev_ic_hit, cur_ic_hit, memory_order_relaxed);
        uint64_t prev_ic_miss = (uint64_t)atomic_exchange_explicit(&s_prev_ic_miss, cur_ic_miss, memory_order_relaxed);
        uint64_t ic_hits = (cur_ic_hit >= prev_ic_hit) ? (cur_ic_hit - prev_ic_hit) : 0ULL;
        uint64_t ic_miss = (cur_ic_miss >= prev_ic_miss) ? (cur_ic_miss - prev_ic_miss) : 0ULL;
        struct m2a_bo_pool_stats bps;
        m2a_bo_pool_get_stats(devSt->core_dev, &bps);
        static atomic_uint_fast64_t s_prev_bp_hit = 0;
        static atomic_uint_fast64_t s_prev_bp_miss = 0;
        uint64_t prev_hit = (uint64_t)atomic_exchange_explicit(&s_prev_bp_hit, bps.hit_count, memory_order_relaxed);
        uint64_t prev_miss = (uint64_t)atomic_exchange_explicit(&s_prev_bp_miss, bps.miss_count, memory_order_relaxed);
        uint64_t bp_hits = (bps.hit_count >= prev_hit) ? (bps.hit_count - prev_hit) : bps.hit_count;
        uint64_t bp_miss = (bps.miss_count >= prev_miss) ? (bps.miss_count - prev_miss) : bps.miss_count;
        uint64_t cur_sh_rt = (uint64_t)atomic_load_explicit(&devSt->bb_sh_rt_hits, memory_order_relaxed);
        uint64_t cur_sh_tx = (uint64_t)atomic_load_explicit(&devSt->bb_sh_tex_hits, memory_order_relaxed);
        uint64_t cur_sh_in = (uint64_t)atomic_load_explicit(&devSt->bb_sh_sync_in, memory_order_relaxed);
        uint64_t cur_sh_out = (uint64_t)atomic_load_explicit(&devSt->bb_sh_res_out, memory_order_relaxed);
        uint64_t cur_sh_rpx = (uint64_t)atomic_load_explicit(&devSt->bb_sh_res_px, memory_order_relaxed);
        uint64_t cur_sh_fpx = (uint64_t)atomic_load_explicit(&devSt->bb_sh_full_px, memory_order_relaxed);
        uint64_t cur_sh_dsk = (uint64_t)atomic_load_explicit(&devSt->bb_sh_dpu_skip, memory_order_relaxed);
        static atomic_uint_fast64_t s_prev_sh_rt = 0;
        static atomic_uint_fast64_t s_prev_sh_tx = 0;
        static atomic_uint_fast64_t s_prev_sh_in = 0;
        static atomic_uint_fast64_t s_prev_sh_out = 0;
        static atomic_uint_fast64_t s_prev_sh_rpx = 0;
        static atomic_uint_fast64_t s_prev_sh_fpx = 0;
        static atomic_uint_fast64_t s_prev_sh_dsk = 0;
        uint64_t p_rt = (uint64_t)atomic_exchange_explicit(&s_prev_sh_rt, cur_sh_rt, memory_order_relaxed);
        uint64_t p_tx = (uint64_t)atomic_exchange_explicit(&s_prev_sh_tx, cur_sh_tx, memory_order_relaxed);
        uint64_t p_in = (uint64_t)atomic_exchange_explicit(&s_prev_sh_in, cur_sh_in, memory_order_relaxed);
        uint64_t p_out = (uint64_t)atomic_exchange_explicit(&s_prev_sh_out, cur_sh_out, memory_order_relaxed);
        uint64_t p_rpx = (uint64_t)atomic_exchange_explicit(&s_prev_sh_rpx, cur_sh_rpx, memory_order_relaxed);
        uint64_t p_fpx = (uint64_t)atomic_exchange_explicit(&s_prev_sh_fpx, cur_sh_fpx, memory_order_relaxed);
        uint64_t p_dsk = (uint64_t)atomic_exchange_explicit(&s_prev_sh_dsk, cur_sh_dsk, memory_order_relaxed);
        uint64_t sh_rt = (cur_sh_rt >= p_rt) ? (cur_sh_rt - p_rt) : 0ULL;
        uint64_t sh_tx = (cur_sh_tx >= p_tx) ? (cur_sh_tx - p_tx) : 0ULL;
        uint64_t sh_in = (cur_sh_in >= p_in) ? (cur_sh_in - p_in) : 0ULL;
        uint64_t sh_out = (cur_sh_out >= p_out) ? (cur_sh_out - p_out) : 0ULL;
        uint64_t sh_rpx = (cur_sh_rpx >= p_rpx) ? (cur_sh_rpx - p_rpx) : 0ULL;
        uint64_t sh_fpx = (cur_sh_fpx >= p_fpx) ? (cur_sh_fpx - p_fpx) : 0ULL;
        uint64_t sh_dsk = (cur_sh_dsk >= p_dsk) ? (cur_sh_dsk - p_dsk) : 0ULL;
        uint32_t sh_px_pct = (sh_fpx > 0ULL)
                                 ? (uint32_t)((sh_rpx * 100ULL + (sh_fpx / 2ULL)) / sh_fpx)
                                 : 0u;
        char line4[224];
        snprintf(line4, sizeof(line4),
                 "M2A_BB_IDLE al=%u dr=%u em=%u s=%u:%u,%u:%u,%u:%u,%u:%u ic=%llu/%llu bp=%llu/%llu sh=%llu/%llu/%llu/%llu/%u%%/%llu",
                 cb_al, cb_dr, cb_em,
                 sid_id[0], sid_cnt[0], sid_id[1], sid_cnt[1],
                 sid_id[2], sid_cnt[2], sid_id[3], sid_cnt[3],
                 (unsigned long long)ic_hits, (unsigned long long)ic_miss,
                 (unsigned long long)bp_hits, (unsigned long long)bp_miss,
                 (unsigned long long)sh_rt, (unsigned long long)sh_tx,
                 (unsigned long long)sh_in, (unsigned long long)sh_out,
                 (unsigned)sh_px_pct, (unsigned long long)sh_dsk);
        if (line4[0]) [profLines addObject:[NSString stringWithUTF8String:line4]];
        char rpTsLine[120];
        char g24TsLine[128];
        char g8TsLine[128];
        char splitLine[128];
        char cbG24Line[128];
        char cbG8Line[128];
        char g24MetaLine[128];
        char g8MetaLine[128];
        char cbSmLine[128];
        g24TsLine[0] = '\0';
        g8TsLine[0] = '\0';
        splitLine[0] = '\0';
        cbG24Line[0] = '\0';
        cbG8Line[0] = '\0';
        g24MetaLine[0] = '\0';
        g8MetaLine[0] = '\0';
        cbSmLine[0] = '\0';
        if (m2a_prof_ts_global_snapshot_and_format_v4(rpTsLine, sizeof(rpTsLine),
                                                       g24TsLine, sizeof(g24TsLine),
                                                       g8TsLine, sizeof(g8TsLine),
                                                       splitLine, sizeof(splitLine),
                                                       cbG24Line, sizeof(cbG24Line),
                                                       cbG8Line, sizeof(cbG8Line),
                                                       g24MetaLine, sizeof(g24MetaLine),
                                                       g8MetaLine, sizeof(g8MetaLine),
                                                       cbSmLine, sizeof(cbSmLine))) {
            uint32_t rpTsSeq = (uint32_t)atomic_fetch_add_explicit(
                &g_m2a_cb_prof.rp_ts_seq, 1u, memory_order_relaxed);
            char rpTsKey[16];
            snprintf(rpTsKey, sizeof(rpTsKey), "%u", rpTsSeq);
            if (rpTsLine[0]) [profLines addObject:[NSString stringWithUTF8String:rpTsLine]];
        }
        if (g24TsLine[0]) {
            if (g24TsLine[0]) [profLines addObject:[NSString stringWithUTF8String:g24TsLine]];
        }
        if (g8TsLine[0]) {
            if (g8TsLine[0]) [profLines addObject:[NSString stringWithUTF8String:g8TsLine]];
        }
        if (splitLine[0]) {
            if (splitLine[0]) [profLines addObject:[NSString stringWithUTF8String:splitLine]];
        }
        if (cbG24Line[0]) {
            if (cbG24Line[0]) [profLines addObject:[NSString stringWithUTF8String:cbG24Line]];
        }
        if (cbG8Line[0]) {
            if (cbG8Line[0]) [profLines addObject:[NSString stringWithUTF8String:cbG8Line]];
        }
        if (g24MetaLine[0]) {
            if (g24MetaLine[0]) [profLines addObject:[NSString stringWithUTF8String:g24MetaLine]];
        }
        if (g8MetaLine[0]) {
            if (g8MetaLine[0]) [profLines addObject:[NSString stringWithUTF8String:g8MetaLine]];
        }
        if (cbSmLine[0]) {
            [profLines addObject:[NSString stringWithUTF8String:cbSmLine]];
        }
        char g24Line[304];
        if (g24Snap.ltx_w > 0u) {
            snprintf(g24Line, sizeof(g24Line),
                     "M2A_G24_PROF d=%u/%u ti=%x ov=%u/%u war=%u fr=%u cd=%u hr=%u pvt=%u/%u s64=%u sw=%u ep=%u stx=%u:%u/%u/%u ltx=s%u:%ux%u:f%u:m%u:u%x:b%u fn=%.16s fb=%.16s",
                     g24Snap.draws, g24Snap.fb_draws,
                     (unsigned)g24Snap.ti, g24Snap.ov_draws, g24Snap.nf_draws, g24Snap.fb_war,
                     g24Snap.fr, g24Snap.code,
                     g24Snap.hr, g24Snap.pvt, g24Snap.pvt_draws,
                     g24Snap.s64_draws, g24Snap.sw, g24Snap.ep_draws,
                     (unsigned)g24Snap.stx_cnt, (unsigned)g24Snap.stx_lin,
                     (unsigned)g24Snap.stx_ubwc, (unsigned)g24Snap.stx_ios,
                     (unsigned)g24Snap.ltx_slot, g24Snap.ltx_w, g24Snap.ltx_h,
                     (unsigned)g24Snap.ltx_fmt, (unsigned)g24Snap.ltx_sm,
                     (unsigned)g24Snap.ltx_u, (unsigned)g24Snap.ltx_buf,
                     g24Snap.fn[0] ? g24Snap.fn : "-",
                     g24Snap.fbfn[0] ? g24Snap.fbfn : "-");
        } else {
            snprintf(g24Line, sizeof(g24Line),
                     "M2A_G24_PROF d=%u/%u ti=%x ov=%u/%u war=%u fr=%u cd=%u hr=%u pvt=%u/%u s64=%u sw=%u ep=%u stx=%u:%u/%u/%u fn=%.16s fb=%.16s",
                     g24Snap.draws, g24Snap.fb_draws,
                     (unsigned)g24Snap.ti, g24Snap.ov_draws, g24Snap.nf_draws, g24Snap.fb_war,
                     g24Snap.fr, g24Snap.code,
                     g24Snap.hr, g24Snap.pvt, g24Snap.pvt_draws,
                     g24Snap.s64_draws, g24Snap.sw, g24Snap.ep_draws,
                     (unsigned)g24Snap.stx_cnt, (unsigned)g24Snap.stx_lin,
                     (unsigned)g24Snap.stx_ubwc, (unsigned)g24Snap.stx_ios,
                     g24Snap.fn[0] ? g24Snap.fn : "-",
                     g24Snap.fbfn[0] ? g24Snap.fbfn : "-");
        }
        if (g24Line[0]) [profLines addObject:[NSString stringWithUTF8String:g24Line]];
        if (g8Snap.draws > 0u) {
            char g8Line[272];
            if (g8Snap.ltx_w > 0u) {
                snprintf(g8Line, sizeof(g8Line),
                         "M2A_G8_PROF d=%u/%u hb=%u ti=%x ov=%u/%u war=%u fr=%u cd=%u stx=%u:%u/%u/%u ltx=s%u:%ux%u:f%u:m%u:u%x:b%u fn=%.16s fb=%.16s",
                         g8Snap.draws, g8Snap.fb_draws,
                         (unsigned)g8Snap.hb, (unsigned)g8Snap.ti,
                         g8Snap.ov_draws, g8Snap.nf_draws, g8Snap.fb_war,
                         g8Snap.fr, g8Snap.code,
                         (unsigned)g8Snap.stx_cnt, (unsigned)g8Snap.stx_lin,
                         (unsigned)g8Snap.stx_ubwc, (unsigned)g8Snap.stx_ios,
                         (unsigned)g8Snap.ltx_slot, g8Snap.ltx_w, g8Snap.ltx_h,
                         (unsigned)g8Snap.ltx_fmt, (unsigned)g8Snap.ltx_sm,
                         (unsigned)g8Snap.ltx_u, (unsigned)g8Snap.ltx_buf,
                         g8Snap.fn[0] ? g8Snap.fn : "-",
                         g8Snap.fbfn[0] ? g8Snap.fbfn : "-");
            } else {
                snprintf(g8Line, sizeof(g8Line),
                         "M2A_G8_PROF d=%u/%u hb=%u ti=%x ov=%u/%u war=%u fr=%u cd=%u stx=%u:%u/%u/%u fn=%.16s fb=%.16s",
                         g8Snap.draws, g8Snap.fb_draws,
                         (unsigned)g8Snap.hb, (unsigned)g8Snap.ti,
                         g8Snap.ov_draws, g8Snap.nf_draws, g8Snap.fb_war,
                         g8Snap.fr, g8Snap.code,
                         (unsigned)g8Snap.stx_cnt, (unsigned)g8Snap.stx_lin,
                         (unsigned)g8Snap.stx_ubwc, (unsigned)g8Snap.stx_ios,
                         g8Snap.fn[0] ? g8Snap.fn : "-",
                         g8Snap.fbfn[0] ? g8Snap.fbfn : "-");
            }
            if (g8Line[0]) [profLines addObject:[NSString stringWithUTF8String:g8Line]];
        }
        for (uint32_t si = 0u; si < 2u; si++) {
            const struct m2a_rp_sh_snap *shs = (si == 0u) ? &g24Sh : &g8Sh;
            const char *tag = (si == 0u) ? "M2A_G24_SH" : "M2A_G8_SH";
            if (shs->cnt == 0u) {
                continue;
            }
            char shLine[128];
            size_t effCap = M2A_PROF_TS_LINE_MAX;
            int nw = snprintf(shLine, effCap + 1u, "%s d=%u [", tag, shs->draws);
            size_t pos = (nw > 0 && (size_t)nw < effCap) ? (size_t)nw : 0u;
            for (uint32_t bi = 0u; bi < shs->cnt && bi < 4u; bi++) {
                char item[40];
                char kbuf[16];
                if (shs->bins[bi].kpx >= 1000u) {
                    snprintf(kbuf, sizeof(kbuf), "%uM", (shs->bins[bi].kpx + 500u) / 1000u);
                } else {
                    snprintf(kbuf, sizeof(kbuf), "%uk", shs->bins[bi].kpx);
                }
                int iw = 0;
                if (shs->bins[bi].code_kb > 0u) {
                    iw = snprintf(item, sizeof(item), "%s%.10s:%u/%uK:%s",
                                  (bi > 0u) ? "," : "",
                                  shs->bins[bi].fn[0] ? shs->bins[bi].fn : "-",
                                  (unsigned)shs->bins[bi].draws,
                                  (unsigned)shs->bins[bi].code_kb, kbuf);
                } else {
                    iw = snprintf(item, sizeof(item), "%s%.12s:%u/%u:%s",
                                  (bi > 0u) ? "," : "",
                                  shs->bins[bi].fn[0] ? shs->bins[bi].fn : "-",
                                  (unsigned)shs->bins[bi].draws,
                                  (unsigned)shs->bins[bi].ep, kbuf);
                }
                if (iw > 0 && pos + (size_t)iw + 1u <= effCap) {
                    memcpy(shLine + pos, item, (size_t)iw);
                    pos += (size_t)iw;
                    shLine[pos] = '\0';
                }
            }
            if (pos + 1u <= effCap) {
                shLine[pos++] = ']';
                shLine[pos] = '\0';
            }
            if (shLine[0]) [profLines addObject:[NSString stringWithUTF8String:shLine]];
        }
        if (smxSnap.draws > 0u) {
            char smxLine[200];
            snprintf(smxLine, sizeof(smxLine),
                     "M2A_SMX_PROF d=%u/%u fr=%u cd=%u stx=%u:%u/%u/%u fn=%.16s",
                     smxSnap.draws, smxSnap.fb_draws,
                     smxSnap.fr, smxSnap.code,
                     (unsigned)smxSnap.stx_cnt, (unsigned)smxSnap.stx_lin,
                     (unsigned)smxSnap.stx_ubwc, (unsigned)smxSnap.stx_ios,
                     smxSnap.fn[0] ? smxSnap.fn : "-");
            if (smxLine[0]) [profLines addObject:[NSString stringWithUTF8String:smxLine]];
        }
        if (g24Snap.draws > 0u) {
            char d0Line[256];
            snprintf(d0Line, sizeof(d0Line),
                     "M2A_G24_D0 n=%u/%u/%u pe=%u l=%u/%u/%u ix=%u rj=%u cr=%u st=%u l0=%u ios=%u tm=%u ub=%u p=%u fb=%u bl=%u wm=%x k=%u sc=%u pt=%u vc=%u fn=%.16s",
                     g24Cnt, g24Cand, g24Elided, g24PartElided,
                     g24LLoad, g24LClear, g24LDc,
                     (unsigned)g24Snap.d0_indexed, (unsigned)g24Snap.d0_rej,
                     (unsigned)g24CandRej, (unsigned)g24Snap.d0_stride,
                     (unsigned)g24Snap.d0_l0, (unsigned)g24Snap.d0_ios,
                     (unsigned)g24Snap.d0_tm, (unsigned)g24Snap.d0_ub,
                     g24Snap.d0_pitch,
                     (unsigned)g24Snap.d0_fb, (unsigned)g24Snap.d0_bl,
                     (unsigned)g24Snap.d0_wm, (unsigned)g24Snap.d0_kill,
                     (unsigned)g24Snap.d0_sc, (unsigned)g24Snap.d0_pt,
                     g24Snap.d0_vc,
                     g24Snap.d0_fn[0] ? g24Snap.d0_fn : "-");
            if (d0Line[0]) [profLines addObject:[NSString stringWithUTF8String:d0Line]];
            char vbLine[224];
            snprintf(vbLine, sizeof(vbLine),
                     "M2A_G24_VB va=%u af=%u as=%u vm=%x bi=%u bs=%u vf=%.20s f=%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f",
                     (unsigned)g24Snap.d0_va, (unsigned)g24Snap.d0_af,
                     (unsigned)g24Snap.d0_as, (unsigned)g24Snap.d0_vb_mask,
                     (unsigned)g24Snap.d0_vb_idx, g24Snap.d0_vb_sz,
                     g24Snap.d0_vfn[0] ? g24Snap.d0_vfn : "-",
                     g24Snap.d0_floats[0], g24Snap.d0_floats[1],
                     g24Snap.d0_floats[2], g24Snap.d0_floats[3],
                     g24Snap.d0_floats[4], g24Snap.d0_floats[5],
                     g24Snap.d0_floats[6], g24Snap.d0_floats[7]);
            if (vbLine[0]) [profLines addObject:[NSString stringWithUTF8String:vbLine]];
            if (g24Snap.d0_vb2_sz > 0u) {
                char vb2Line[224];
                snprintf(vb2Line, sizeof(vb2Line),
                         "M2A_G24_VB2 sz=%u m0=%.4f m5=%.4f m12=%.3f m13=%.3f m14=%.3f m15=%.3f f=%.4f,%.4f,%.4f,%.4f",
                         g24Snap.d0_vb2_sz,
                         g24Snap.d0_vb2[0], g24Snap.d0_vb2[5],
                         g24Snap.d0_vb2[12], g24Snap.d0_vb2[13],
                         g24Snap.d0_vb2[14], g24Snap.d0_vb2[15],
                         g24Snap.d0_vb2[1], g24Snap.d0_vb2[4],
                         g24Snap.d0_vb2[10], g24Snap.d0_vb2[11]);
                if (vb2Line[0]) [profLines addObject:[NSString stringWithUTF8String:vb2Line]];
            }
        }
        if (g24LoSnap.draws > 0u) {
            char loLine[192];
            snprintf(loLine, sizeof(loLine),
                     "M2A_G24_LO d=%u l0=%u ios=%u tm=%u ub=%u p=%u fb=%u bl=%u wm=%x k=%u sc=%u pt=%u vc=%u fn=%.16s vf=%.16s",
                     g24LoSnap.draws,
                     (unsigned)g24LoSnap.d0_l0, (unsigned)g24LoSnap.d0_ios,
                     (unsigned)g24LoSnap.d0_tm, (unsigned)g24LoSnap.d0_ub,
                     g24LoSnap.d0_pitch,
                     (unsigned)g24LoSnap.d0_fb, (unsigned)g24LoSnap.d0_bl,
                     (unsigned)g24LoSnap.d0_wm, (unsigned)g24LoSnap.d0_kill,
                     (unsigned)g24LoSnap.d0_sc, (unsigned)g24LoSnap.d0_pt,
                     g24LoSnap.d0_vc,
                     g24LoSnap.d0_fn[0] ? g24LoSnap.d0_fn : "-",
                     g24LoSnap.d0_vfn[0] ? g24LoSnap.d0_vfn : "-");
            if (loLine[0]) [profLines addObject:[NSString stringWithUTF8String:loLine]];
        }
        char hfLine[144];
        snprintf(hfLine, sizeof(hfLine),
                 "M2A_HF_PROF ft=%u vt=%u fb=%u vb=%u vtx=%u ibo=%u sz=%u/%u/%u/%u",
                 hf_fstex, hf_vstex, hf_fsbuf, hf_vsbuf, hf_vb, hf_ibo,
                 sys_sz0, sys_sz1, sys_sz2, sys_sz3);
        if (hfLine[0]) [profLines addObject:[NSString stringWithUTF8String:hfLine]];
        if (sys_clr3d > 0u || c3_el > 0u || c3Snap.w > 0u) {
            char c3Line[256];
            snprintf(c3Line, sizeof(c3Line),
                     "M2A_C3_D0 n=%u el=%u %ux%u rj=%u ix=%u bl=%u wm=%x k=%u sc=%u pt=%u vc=%u st=%u vf=%.16s fn=%.16s vbm=%x fl=%.1f,%.1f,%.1f,%.1f",
                     sys_clr3d, c3_el, c3Snap.w, c3Snap.h,
                     (unsigned)c3Snap.rej,
                     (unsigned)c3Snap.ix, (unsigned)c3Snap.bl, (unsigned)c3Snap.wm,
                     (unsigned)c3Snap.kill, (unsigned)c3Snap.sc, (unsigned)c3Snap.pt,
                     c3Snap.vc, (unsigned)c3Snap.st,
                     c3Snap.vf[0] ? c3Snap.vf : "-",
                     c3Snap.fn[0] ? c3Snap.fn : "-",
                     c3Snap.vbm,
                     c3Snap.fl[0], c3Snap.fl[1],
                     c3Snap.fl[4], c3Snap.fl[5]);
            if (c3Line[0]) [profLines addObject:[NSString stringWithUTF8String:c3Line]];
        }
        m2a_plugin_send_log_notes_async(dev, profLines);
        [profLines release];
    }
}

static void m2a_init_draw_breadcrumbs_env(void) {
    const char *v = getenv("M2A_DRAW_BREADCRUMBS");
    g_m2a_bc_env = (v && v[0] == '1' && v[1] == '\0');
}

static bool m2a_draw_breadcrumbs_enabled(void) {
#if defined(M2A_ENABLE_DRAW_BREADCRUMBS) && M2A_ENABLE_DRAW_BREADCRUMBS
    return true;
#else
    (void)pthread_once(&g_m2a_bc_once, m2a_init_draw_breadcrumbs_env);
    return g_m2a_bc_env;
#endif
}

static void m2a_plugin_trace_log_sink(void *ctx, const char *line) {
    struct m2a_device *dev = (struct m2a_device *)ctx;
    if (dev) {
        m2a_device_send_log_note(dev, line);
    }
}

static uint32_t m2a_trace_add_mtl_fn(struct m2a_cb_recorder *rec, M2AFunction *fn, uint32_t stage) {
    if (!rec || !fn) {
        return UINT32_MAX;
    }
    const char *fnName = [fn name] ? [[fn name] UTF8String] : NULL;
    M2ALibrary *lib = [fn library];
    const char *libPath = (lib && [lib label]) ? [[lib label] UTF8String] : NULL;
#ifdef M2A_ENABLE_COMPILER
    const struct m2a_shader_bin *bin = [fn compiledBin];
    if (bin) {
        return m2a_cb_recorder_add_shader_bin(rec, bin, fnName, libPath);
    }
#endif
    struct m2a_trace_shader sh;
    memset(&sh, 0, sizeof(sh));
    sh.stage = stage;
    sh.flags = M2A_TSF_MERGED_REGS;
    if (fnName && fnName[0]) {
        snprintf(sh.name, sizeof(sh.name), "%s", fnName);
    }
    if (libPath && libPath[0]) {
        snprintf(sh.metallib_path, sizeof(sh.metallib_path), "%s", libPath);
    }
    struct m2a_bo *bo = [fn shaderBO];
    uint32_t bytes = [fn shaderBytes];
    const void *codePtr = (bo && bytes > 0u) ? m2a_bo_cpu_map(bo) : NULL;
    sh.code_bytes = codePtr ? bytes : 0u;
    sh.code_dwords = sh.code_bytes / 4u;
    return m2a_cb_recorder_add_shader_raw(rec, &sh, codePtr, NULL);
}

typedef void (^M2ACommandBufferHandler)(id<MTLCommandBuffer>);

struct m2a_cb_completion_dispatch {
    dispatch_queue_t  dq;
    void             *cb_obj;
    m2a_status_t      status;
    uint64_t          submit_time_ns;
    double            retire_media_time;
    bool              from_pool;
    bool              log_wp_ts;
    char              wp_ts_line[160];
};

#define M2A_CB_DISP_POOL_CAP 64u
static pthread_mutex_t g_cb_disp_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static struct m2a_cb_completion_dispatch g_cb_disp_pool_storage[M2A_CB_DISP_POOL_CAP];
static struct m2a_cb_completion_dispatch *g_cb_disp_free[M2A_CB_DISP_POOL_CAP];
static uint32_t g_cb_disp_free_cnt = 0u;
static bool     g_cb_disp_pool_inited = false;

static struct m2a_cb_completion_dispatch *m2a_cb_disp_alloc(void) {
    struct m2a_cb_completion_dispatch *p = NULL;
    pthread_mutex_lock(&g_cb_disp_pool_lock);
    if (!g_cb_disp_pool_inited) {
        for (uint32_t i = 0u; i < M2A_CB_DISP_POOL_CAP; i++) {
            g_cb_disp_pool_storage[i].from_pool = true;
            g_cb_disp_free[i] = &g_cb_disp_pool_storage[M2A_CB_DISP_POOL_CAP - 1u - i];
        }
        g_cb_disp_free_cnt = M2A_CB_DISP_POOL_CAP;
        g_cb_disp_pool_inited = true;
    }
    if (g_cb_disp_free_cnt > 0u) {
        p = g_cb_disp_free[--g_cb_disp_free_cnt];
    }
    pthread_mutex_unlock(&g_cb_disp_pool_lock);
    if (p) {
        memset(p, 0, sizeof(*p));
        p->from_pool = true;
        return p;
    }
    p = (struct m2a_cb_completion_dispatch *)calloc(1u, sizeof(*p));
    return p;
}

static void m2a_cb_disp_free(struct m2a_cb_completion_dispatch *p) {
    if (!p) {
        return;
    }
    if (p->from_pool) {
        pthread_mutex_lock(&g_cb_disp_pool_lock);
        if (g_cb_disp_free_cnt < M2A_CB_DISP_POOL_CAP) {
            g_cb_disp_free[g_cb_disp_free_cnt++] = p;
            pthread_mutex_unlock(&g_cb_disp_pool_lock);
            return;
        }
        pthread_mutex_unlock(&g_cb_disp_pool_lock);
        return;
    }
    free(p);
}

struct m2a_cb_sched_dispatch {
    void *cb_obj;
    id    block;
};

static void m2a_cb_run_late_sched_on_dq(void *raw_ctx) {
    struct m2a_cb_sched_dispatch *ctx = (struct m2a_cb_sched_dispatch *)raw_ctx;
    if (!ctx) {
        return;
    }
    @autoreleasepool {
        if (ctx->block && ctx->cb_obj) {
            ((M2ACommandBufferHandler)ctx->block)((id<MTLCommandBuffer>)ctx->cb_obj);
        }
        [ctx->block release];
        [(M2ACommandBuffer *)ctx->cb_obj release];
    }
    free(ctx);
}

static void m2a_cb_run_handlers_on_dq(void *raw_ctx) {
    struct m2a_cb_completion_dispatch *ctx = (struct m2a_cb_completion_dispatch *)raw_ctx;
    if (!ctx) {
        return;
    }
    @autoreleasepool {
        M2ACommandBuffer *cb = (M2ACommandBuffer *)ctx->cb_obj;
        if (ctx->wp_ts_line[0] != '\0') {
            m2a_plugin_send_log_note_async([cb device], ctx->wp_ts_line);
        }
        [cb _deliverHandlersWithStatus:ctx->status gpuEndTime:ctx->retire_media_time];
        [cb release];
    }
    if (ctx->dq) {
        dispatch_release(ctx->dq);
    }
    m2a_cb_disp_free(ctx);
}

static void m2a_cb_retire_trampoline(const struct m2a_completion_event *ev) {
    if (!ev || !ev->user_ctx) {
        return;
    }
    /*
     * Runs on C11 m2a_retire_worker AFTER retired_epoch advancement, BO/arena
     * recycling, and waitUntilCompleted wakeup. Never invokes ObjC blocks on the C
     * thread: hands off via pure-C dispatch_async_f to the plugin's dispatch_queue_t.
     */
    struct m2a_cb_completion_dispatch *ctx = (struct m2a_cb_completion_dispatch *)ev->user_ctx;
    ctx->retire_media_time = m2a_media_time_now();
    if (ctx->submit_time_ns > 0ULL) {
        uint64_t t_ret = m2a_now_ns();
        if (t_ret > ctx->submit_time_ns) {
            (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.gpu_us,
                                            (t_ret - ctx->submit_time_ns) / 1000ULL,
                                            memory_order_relaxed);
        }
    }
    if (ev->prof_ts && ev->prof_ts->has_cb_ts) {
        if (ctx->log_wp_ts) {
            uint32_t idx = (uint32_t)atomic_fetch_add_explicit(&g_m2a_wp_ts_logged, 1u, memory_order_relaxed);
            if (idx < 8u) {
                int off = snprintf(ctx->wp_ts_line, sizeof(ctx->wp_ts_line),
                                   "M2A_WP_TS#%u gpu=%llu rps=%u",
                                   (unsigned)idx,
                                   (unsigned long long)ev->prof_ts->gpu_hw_us,
                                   (unsigned)ev->prof_ts->rp_count);
                uint32_t n = ev->prof_ts->rp_count;
                if (n > M2A_PROF_MAX_RPS) n = M2A_PROF_MAX_RPS;
                for (uint32_t i = 0u; i < n && i < 3u && off > 0 && (size_t)off < sizeof(ctx->wp_ts_line) - 1u; i++) {
                    const struct m2a_prof_rp_record *r = &ev->prof_ts->rps[i];
                    uint64_t r_us = (r->end_tick > r->start_tick && r->start_tick > 0ULL)
                                        ? m2a_aon_ticks_to_us(r->end_tick - r->start_tick)
                                        : 0ULL;
                    off += snprintf(ctx->wp_ts_line + off, sizeof(ctx->wp_ts_line) - (size_t)off,
                                    " %ux%u/%c/b%u/d%u/u%llu/%s/k%u",
                                    (unsigned)r->width, (unsigned)r->height,
                                    r->use_gmem ? 'G' : 'S',
                                    (unsigned)r->nbins, (unsigned)r->draw_count,
                                    (unsigned long long)r_us,
                                    r->meta.top_fn[0] ? r->meta.top_fn : "-",
                                    (unsigned)r->meta.top_code_kb);
                }
            }
        } else {
            m2a_prof_ts_global_record(ev->prof_ts);
            if (ev->prof_ts->gpu_hw_us >= 5500ULL) {
                atomic_store_explicit(&g_m2a_cb_prof.sample_next_hw, true, memory_order_release);
            }
        }
    }
    ctx->status = ev->status;
    if (ctx->dq) {
        dispatch_async_f(ctx->dq, ctx, m2a_cb_run_handlers_on_dq);
    } else {
        m2a_cb_run_handlers_on_dq(ctx);
    }
}

/* --------------------------------------------------------------------------
 * M2ACommandQueue
 * -------------------------------------------------------------------------- */

struct m2a_bcolor_entry {
    uint32_t fp32[4];
    uint64_t ui16;
    uint64_t si16;
    uint64_t fp16;
    uint16_t rgb565;
    uint16_t rgb5a1;
    uint16_t rgba4;
    uint16_t pad0;
    uint32_t ui8;
    uint32_t si8;
    uint32_t rgb10a2;
    uint32_t z24;
    uint64_t srgb;
    uint8_t  pad1[56];
};
_Static_assert(sizeof(struct m2a_bcolor_entry) == 128u, "a7xx bcolor entry must be 128 bytes");

static void m2a_init_border_color_table(void *dst) {
    struct m2a_bcolor_entry *e = (struct m2a_bcolor_entry *)dst;
    memset(dst, 0, 4096u);
    /* Entry 0: TransparentBlack (0, 0, 0, 0) — already zeroed. */
    /* Entry 1: OpaqueBlack (0, 0, 0, 1). */
    e[1].fp32[3] = 0x3f800000u;
    e[1].ui16 = 0xffffULL << 48;
    e[1].si16 = 0x7fffULL << 48;
    e[1].fp16 = 0x3c00ULL << 48;
    e[1].rgb5a1 = 0x8000u;
    e[1].rgba4 = 0xf000u;
    e[1].ui8 = 0xff000000u;
    e[1].si8 = 0x7f000000u;
    e[1].rgb10a2 = 0xc0000000u;
    e[1].srgb = 0x3c00ULL << 48;
    /* Entry 2: OpaqueWhite (1, 1, 1, 1). */
    for (uint32_t i = 0u; i < 4u; i++) {
        e[2].fp32[i] = 0x3f800000u;
    }
    e[2].ui16 = 0xffffffffffffffffULL;
    e[2].si16 = 0x7fff7fff7fff7fffULL;
    e[2].fp16 = 0x3c003c003c003c00ULL;
    e[2].rgb565 = 0xffffu;
    e[2].rgb5a1 = 0xffffu;
    e[2].rgba4 = 0xffffu;
    e[2].ui8 = 0xffffffffu;
    e[2].si8 = 0x7f7f7f7fu;
    e[2].rgb10a2 = 0xffffffffu;
    e[2].z24 = 0x00ffffffu;
    e[2].srgb = 0x3c003c003c003c00ULL;
}

@implementation M2ACommandQueue
@dynamic device, label;

- (instancetype)initWithDevice:(id<MTLDevice>)device
                   maxBuffers:(NSUInteger)maxCommandBufferCount {
    self = [super initWithDevice:device];
    if (self) {
        struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(device);
        if (!st || !st->core_dev) {
            [self release];
            return nil;
        }
        if (m2a_queue_create(st->core_dev, 0u, &_coreQueue) != M2A_OK || !_coreQueue) {
            [self release];
            return nil;
        }
        if (!st->border_color_bo) {
            struct m2a_bo *bcBo = NULL;
            if (m2a_bo_alloc(st->core_dev, 4096ULL,
                             M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                             YES, &bcBo) == M2A_OK && bcBo) {
                void *bcMap = m2a_bo_cpu_map(bcBo);
                if (bcMap) {
                    m2a_init_border_color_table(bcMap);
                    m2a_bo_sync_cache(bcBo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
                }
                st->border_color_bo = bcBo;
            }
        }
        if (st->border_color_bo) {
            m2a_device_set_border_color_bo(st->core_dev, st->border_color_bo);
        }
        if (!st->init_hw_emitted) {
            struct m2a_cmdbuf *initCb = NULL;
            struct m2a_bo *initBo = NULL;
            const struct m2a_chip_info *chip = m2a_device_chip_info(st->core_dev);
            if (chip && m2a_cmdbuf_begin(_coreQueue, &initCb) == M2A_OK && initCb) {
                if (m2a_bo_alloc(st->core_dev, 4096ULL,
                                 M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED,
                                 YES, &initBo) == M2A_OK && initBo) {
                    struct m2a_cs initCs;
                    if (m2a_cs_init(&initCs, initBo) == M2A_OK) {
                        m2a_hw_ops_for_chip(chip)->emit_init_hw(&initCs, chip);
                        if (st->border_color_bo) {
                            (void)m2a_cmdbuf_attach_bo(initCb, st->border_color_bo);
                            a7xx_hw_emit_border_color_base(&initCs, st->border_color_bo->iova);
                        }
                        uint32_t dw = m2a_cs_dwords(&initCs);
                        if (dw > 0u) {
                            m2a_bo_sync_cache(initBo, 0ULL, (uint64_t)dw * 4ULL, M2A_CACHE_CLEAN);
                            if (m2a_cmdbuf_add_ib(initCb, initBo, dw) == M2A_OK) {
                                uint64_t initEp = 0ULL;
                                if (m2a_cmdbuf_commit(initCb, &initEp) == M2A_OK) {
                                    (void)m2a_cmdbuf_wait_completed(initCb, UINT64_MAX);
                                    st->init_hw_emitted = YES;
                                }
                            }
                        }
                    }
                    m2a_bo_release(initBo);
                }
                m2a_cmdbuf_release(initCb);
            }
        }
        pthread_mutex_init(&_queueLock, NULL);
        dispatch_queue_attr_t qattr =
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
                                                    QOS_CLASS_USER_INTERACTIVE, 0);
        _completionQueue = dispatch_queue_create("com.metal2adreno.completion", qattr);
        _submitQueue = dispatch_queue_create("com.metal2adreno.submit", qattr);
        _residencySets = [[NSMutableArray alloc] init];
        atomic_init(&_pendingAsyncCommits, 0u);
        atomic_init(&_residencyCount, 0u);
        _fgPriority = 1u;
        _bgPriority = 1u;
        _maxCommandBufferCount = maxCommandBufferCount > 0u ? maxCommandBufferCount : 64u;
        _executionEnabled = YES;
    }
    return self;
}

- (void)dealloc {
    if (_coreQueue) {
        m2a_queue_destroy(_coreQueue);
        _coreQueue = NULL;
    }
    if (_completionQueue) {
        dispatch_release(_completionQueue);
        _completionQueue = NULL;
    }
    if (_submitQueue) {
        dispatch_release(_submitQueue);
        _submitQueue = NULL;
    }
    pthread_mutex_destroy(&_queueLock);
    [_residencySets release];
    _residencySets = nil;
    [super dealloc];
}

- (struct m2a_queue *)coreQueue {
    return _coreQueue;
}

- (dispatch_queue_t)completionQueue {
    pthread_mutex_lock(&_queueLock);
    dispatch_queue_t q = _completionQueue;
    pthread_mutex_unlock(&_queueLock);
    return q;
}

- (void)setCompletionQueue:(dispatch_queue_t)queue {
    pthread_mutex_lock(&_queueLock);
    if (_completionQueue != queue) {
        if (queue) {
            dispatch_retain(queue);
        }
        if (_completionQueue) {
            dispatch_release(_completionQueue);
        }
        _completionQueue = queue;
    }
    pthread_mutex_unlock(&_queueLock);
}

- (dispatch_queue_t)copyRetainedCompletionQueue {
    pthread_mutex_lock(&_queueLock);
    dispatch_queue_t q = _completionQueue;
    if (q) {
        dispatch_retain(q);
    }
    pthread_mutex_unlock(&_queueLock);
    return q;
}

- (dispatch_queue_t)submitQueue {
    return _submitQueue;
}

- (uint32_t)pendingAsyncCommits {
    return (uint32_t)atomic_load_explicit(&_pendingAsyncCommits, memory_order_acquire);
}

- (void)incrementPendingAsyncCommits {
    (void)atomic_fetch_add_explicit(&_pendingAsyncCommits, 1u, memory_order_acq_rel);
}

- (void)decrementPendingAsyncCommits {
    (void)atomic_fetch_sub_explicit(&_pendingAsyncCommits, 1u, memory_order_acq_rel);
}

- (BOOL)hasResidencySets {
    return atomic_load_explicit(&_residencyCount, memory_order_acquire) > 0u;
}

- (NSArray *)snapshotResidencySets {
    if (atomic_load_explicit(&_residencyCount, memory_order_acquire) == 0u) {
        return nil;
    }
    pthread_mutex_lock(&_queueLock);
    NSArray *sets = ([_residencySets count] > 0u) ? [[_residencySets copy] autorelease] : nil;
    pthread_mutex_unlock(&_queueLock);
    return sets;
}

- (id<MTLCommandBuffer>)commandBuffer {
    return [[[M2ACommandBuffer alloc] initWithQueue:self retainedReferences:YES] autorelease];
}

- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences {
    return [[[M2ACommandBuffer alloc] initWithQueue:self retainedReferences:NO] autorelease];
}

- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)descriptor {
    BOOL retained = descriptor ? descriptor.retainedReferences : YES;
    M2ACommandBuffer *cb = [[M2ACommandBuffer alloc] initWithQueue:self retainedReferences:retained];
    if (cb && descriptor) {
        [cb setErrorOptions:descriptor.errorOptions];
    }
    return [cb autorelease];
}

/* 4 of 6 Gate 0.2 MTLResidencySet Queue Methods */
- (void)addResidencySet:(id<MTLResidencySet>)residencySet {
    if (!residencySet) {
        return;
    }
    pthread_mutex_lock(&_queueLock);
    [_residencySets addObject:residencySet];
    atomic_store_explicit(&_residencyCount, (uint32_t)[_residencySets count], memory_order_release);
    pthread_mutex_unlock(&_queueLock);
}

- (void)addResidencySets:(const id<MTLResidencySet> *)residencySets count:(NSUInteger)count {
    if (!residencySets || count == 0u) {
        return;
    }
    pthread_mutex_lock(&_queueLock);
    for (NSUInteger i = 0u; i < count; i++) {
        if (residencySets[i]) {
            [_residencySets addObject:residencySets[i]];
        }
    }
    atomic_store_explicit(&_residencyCount, (uint32_t)[_residencySets count], memory_order_release);
    pthread_mutex_unlock(&_queueLock);
}

- (void)removeResidencySet:(id<MTLResidencySet>)residencySet {
    if (!residencySet) {
        return;
    }
    pthread_mutex_lock(&_queueLock);
    [_residencySets removeObject:residencySet];
    atomic_store_explicit(&_residencyCount, (uint32_t)[_residencySets count], memory_order_release);
    pthread_mutex_unlock(&_queueLock);
}

- (void)removeResidencySets:(const id<MTLResidencySet> *)residencySets count:(NSUInteger)count {
    if (!residencySets || count == 0u) {
        return;
    }
    pthread_mutex_lock(&_queueLock);
    for (NSUInteger i = 0u; i < count; i++) {
        if (residencySets[i]) {
            [_residencySets removeObject:residencySets[i]];
        }
    }
    atomic_store_explicit(&_residencyCount, (uint32_t)[_residencySets count], memory_order_release);
    pthread_mutex_unlock(&_queueLock);
}

/* Queue SPIs (Gate 0.2) */
- (void)setSubmissionQueue:(dispatch_queue_t)queue {
    (void)queue;
}

- (NSUInteger)maxCommandBufferCount {
    return _maxCommandBufferCount ? _maxCommandBufferCount : 64u;
}

- (BOOL)isProfilingEnabled {
    return _profilingEnabled;
}

- (void)setProfilingEnabled:(BOOL)enabled {
    _profilingEnabled = enabled;
}

- (BOOL)skipRender {
    return _skipRender;
}

- (void)setSkipRender:(BOOL)skip {
    _skipRender = skip;
}

- (BOOL)executionEnabled {
    return _executionEnabled;
}

- (void)setExecutionEnabled:(BOOL)enabled {
    _executionEnabled = enabled;
}

- (BOOL)commitSynchronously {
    return NO;
}

- (NSInteger)qosRelativePriority {
    return 0;
}

- (int)backgroundTrackingPID {
    return _backgroundTrackingPID;
}

- (void)setBackgroundTrackingPID:(int)pid {
    _backgroundTrackingPID = pid;
}

- (NSUInteger)getGPUPriority {
    return _fgPriority;
}

- (NSUInteger)getBackgroundGPUPriority {
    return _bgPriority;
}

- (BOOL)setGPUPriority:(NSUInteger)priority {
    _fgPriority = priority;
    return YES;
}

- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority {
    _bgPriority = priority;
    return YES;
}

- (BOOL)setGPUPriority:(NSUInteger)priority offset:(unsigned short)offset {
    (void)offset;
    _fgPriority = priority;
    return YES;
}

- (BOOL)_setGPUPriority:(NSUInteger)fg backgroundPriority:(NSUInteger)bg {
    _fgPriority = fg;
    _bgPriority = bg;
    return YES;
}

- (void)finish {
    if (_submitQueue && atomic_load_explicit(&_pendingAsyncCommits, memory_order_acquire) > 0u) {
        dispatch_sync(_submitQueue, ^{});
    }
    if (_coreQueue) {
        (void)m2a_queue_wait_idle(_coreQueue);
    }
}

- (void)insertDebugCaptureBoundary {
}

@end

/* --------------------------------------------------------------------------
 * M2ACommandBuffer
 * -------------------------------------------------------------------------- */

@implementation M2ACommandBuffer
@dynamic device, label;

- (instancetype)initWithQueue:(M2ACommandQueue *)queue retainedReferences:(BOOL)retained {
    self = [super initWithDevice:[queue device]];
    if (self) {
        _queue = [queue retain];
        _retainedReferences = retained;
        _status = MTLCommandBufferStatusNotEnqueued;
        _scheduledHandlers = [[NSMutableArray alloc] init];
        _completedHandlers = [[NSMutableArray alloc] init];
        _retainedObjects = [[NSMutableArray alloc] init];
        _pendingSharedWaits = [[NSMutableArray alloc] init];
        _mirroredBuffers = nil;
        _mirroredBufferTargets = nil;
        _mirroredReadbackBuffers = nil;
        _hostImportDirtyBOs = nil;
        _unalignedIosReadTextures = nil;
        _unalignedIosWriteTextures = nil;
        _usedResidencySets = nil;
        _usedResidencySet = NO;
        _completionGroup = dispatch_group_create();
        _commitSubmitted = NO;
        _scheduledDelivered = NO;
        _schedRunning = NO;
        _wroteCrossProcIOSurface = NO;
        _deferSchedToComplete = NO;
        _xprocPendingRegCount = 0u;
        _schedThread = (pthread_t)0;
        pthread_mutex_init(&_stateLock, NULL);
        pthread_mutex_init(&_schedLock, NULL);
        pthread_cond_init(&_schedCond, NULL);
        _retainLock = OS_UNFAIR_LOCK_INIT;
        _devState = m2a_plugin_device_state_for(_device);
        _isBB = m2a_is_backboardd();
        if (_isBB && _devState) {
            _xprocCbSeq = (uint64_t)atomic_fetch_add_explicit(&_devState->xproc_cb_seq, 1ULL, memory_order_relaxed) + 1ULL;
        }
        _bbProf = (_isBB && m2a_plugin_bb_prof_enabled());
        _singleSample = m2a_plugin_single_sample_enabled();

        if (![queue coreQueue] ||
            m2a_cmdbuf_begin([queue coreQueue], &_coreCmdBuf) != M2A_OK ||
            !_coreCmdBuf) {
            [self release];
            return nil;
        }
        if (M2A_TRACE_ENABLED()) {
            _traceRec = m2a_cb_recorder_create();
        }
        if (_bbProf) {
            _profEnc =
                ((atomic_fetch_add_explicit(&g_m2a_cb_prof.enc_prof_seq, 1u,
                                            memory_order_relaxed) & 31u) == 0u);
            bool sampleRps = _profEnc ||
                atomic_exchange_explicit(&g_m2a_cb_prof.sample_next_hw, false,
                                         memory_order_acq_rel);
            (void)m2a_cmdbuf_prof_enable(_coreCmdBuf, sampleRps);
            _createTimeNs = m2a_now_ns();
            _createCpuNs = m2a_thread_cpu_ns();
            _createResNs = m2a_plugin_tls_res_ns_get();
            m2a_plugin_tls_res_reset_cb();
            (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.cb_alloc, 1u, memory_order_relaxed);
        } else if (m2a_is_wallpaper() &&
                   atomic_load_explicit(&g_m2a_wp_ts_logged, memory_order_relaxed) < 8u) {
            _profEnc = NO;
            (void)m2a_cmdbuf_prof_enable(_coreCmdBuf, true);
        } else {
            _profEnc = NO;
        }
    }
    return self;
}

- (void)dealloc {
    if (_bbProf && !_committed) {
        (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.cb_drop, 1u, memory_order_relaxed);
    }
    pthread_cond_destroy(&_schedCond);
    pthread_mutex_destroy(&_schedLock);
    pthread_mutex_destroy(&_stateLock);
    if (_traceRec) {
        m2a_cb_recorder_destroy(_traceRec);
        _traceRec = NULL;
    }
    if (_coreCmdBuf) {
        m2a_cmdbuf_release(_coreCmdBuf);
        _coreCmdBuf = NULL;
    }
    if (_completionGroup) {
        dispatch_release(_completionGroup);
        _completionGroup = NULL;
    }
    [_queue release];
    _queue = nil;
    [_error release];
    _error = nil;
    [_userDictionary release];
    _userDictionary = nil;
    [_scheduledHandlers release];
    _scheduledHandlers = nil;
    [_completedHandlers release];
    _completedHandlers = nil;
    [_retainedObjects release];
    _retainedObjects = nil;
    [_pendingSharedWaits release];
    _pendingSharedWaits = nil;
    if (_mirroredBuffers) {
        NSUInteger mc = [_mirroredBuffers count];
        for (NSUInteger mi = 0u; mi < mc; mi++) {
            [(M2ABuffer *)[_mirroredBuffers objectAtIndex:mi] decPendingMirrorSync];
            if (_mirroredBufferTargets && mi < [_mirroredBufferTargets count]) {
                struct m2a_bo *tbo =
                    (struct m2a_bo *)[(NSValue *)[_mirroredBufferTargets objectAtIndex:mi] pointerValue];
                if (tbo) {
                    m2a_bo_release(tbo);
                }
            }
        }
    }
    [_mirroredBuffers release];
    _mirroredBuffers = nil;
    [_mirroredBufferTargets release];
    _mirroredBufferTargets = nil;
    if (_mirroredReadbackBuffers) {
        NSUInteger rc = [_mirroredReadbackBuffers count];
        for (NSUInteger ri = 0u; ri < rc; ri++) {
            [(M2ABuffer *)[_mirroredReadbackBuffers objectAtIndex:ri] decPendingMirrorReadback];
        }
    }
    [_mirroredReadbackBuffers release];
    _mirroredReadbackBuffers = nil;
    if (_hostImportDirtyBOs) {
        NSUInteger dc = [_hostImportDirtyBOs count];
        for (NSUInteger di = 0u; di < dc; di++) {
            struct m2a_bo *dbo =
                (struct m2a_bo *)[(NSValue *)[_hostImportDirtyBOs objectAtIndex:di] pointerValue];
            if (dbo) {
                m2a_bo_release(dbo);
            }
        }
        [_hostImportDirtyBOs release];
        _hostImportDirtyBOs = nil;
    }
    if (_unalignedIosWriteTextures) {
        NSUInteger uwc = [_unalignedIosWriteTextures count];
        for (NSUInteger uwi = 0u; uwi < uwc; uwi++) {
            [(M2ATexture *)[_unalignedIosWriteTextures objectAtIndex:uwi] decUnalignedIOSurfacePendingWrite];
        }
    }
    [_unalignedIosReadTextures release];
    _unalignedIosReadTextures = nil;
    [_unalignedIosWriteTextures release];
    _unalignedIosWriteTextures = nil;
    [_usedResidencySets release];
    _usedResidencySets = nil;
    for (uint32_t di = 0u; di < _bbDirtyShadowCount && di < M2A_BB_SHADOW_MAX; di++) {
        if (_bbDirtyShadows[di].shadow_bo) {
            m2a_bo_release(_bbDirtyShadows[di].shadow_bo);
            _bbDirtyShadows[di].shadow_bo = NULL;
        }
        if (_bbDirtyShadows[di].linear_bo) {
            m2a_bo_release(_bbDirtyShadows[di].linear_bo);
            _bbDirtyShadows[di].linear_bo = NULL;
        }
    }
    _bbDirtyShadowCount = 0u;
    [super dealloc];
}

- (id<MTLCommandQueue>)commandQueue {
    return _queue;
}

- (struct m2a_cmdbuf *)coreCmdBuf {
    return _coreCmdBuf;
}

- (struct m2a_cb_recorder *)traceRecorder {
    return _traceRec;
}

- (BOOL)usedResidencySet {
    return _usedResidencySet;
}

- (BOOL)profEnc {
    return _profEnc;
}

- (void)markHasGpuWork {
    _hasGpuWork = YES;
}

- (void)markWroteCrossProcIOSurface {
    _wroteCrossProcIOSurface = YES;
}

- (void)_markM2aEncStart {
    if (_bbProf && _m2aEncOpenNs == 0ULL) {
        _m2aEncOpenNs = m2a_now_ns();
    }
}

- (void)_markM2aEncEnd {
    if (_bbProf && _m2aEncOpenNs > 0ULL) {
        uint64_t now = m2a_now_ns();
        if (now > _m2aEncOpenNs) {
            _m2aEncWallNs += (now - _m2aEncOpenNs);
        }
        _m2aEncOpenNs = 0ULL;
    }
}

- (void)_addM2aInTicks:(uint64_t)ticks {
    if (_bbProf) {
        _m2aInTicks += ticks;
    }
}

- (void)_addBbRpEndNs:(uint64_t)ns {
    if (_bbProf) {
        _bbRpEndNs += ns;
    }
}

- (void)_noteBbDraw {
    if (_bbProf) {
        _bbDrawCount++;
    }
}

- (void)markBbShadowDirtySid:(uint32_t)sid
                    shadowBO:(struct m2a_bo *)shBO
                shadowLayout:(const struct a7xx_tex_layout *)shLayout
                   linearTex:(M2ATexture *)linTex {
    if (sid == 0u || !shBO || !shLayout || !linTex || !linTex->_bo || !linTex->_hasHwLayout) {
        return;
    }
    for (uint32_t i = 0u; i < _bbDirtyShadowCount && i < M2A_BB_SHADOW_MAX; i++) {
        if (_bbDirtyShadows[i].sid == sid) {
            return;
        }
    }
    if (_bbDirtyShadowCount < M2A_BB_SHADOW_MAX) {
        struct m2a_bb_cb_dirty_shadow *d = &_bbDirtyShadows[_bbDirtyShadowCount++];
        memset(d, 0, sizeof(*d));
        d->sid = sid;
        d->width = (uint32_t)linTex->_width;
        d->height = (uint32_t)linTex->_height;
        d->base_fmt = m2a_bb_shadow_base_fmt(linTex->_hwFormat);
        d->dirty_x0 = d->width;
        d->dirty_y0 = d->height;
        d->dirty_x1 = 0u;
        d->dirty_y1 = 0u;
        d->shadow_bo = m2a_bo_retain(shBO);
        d->shadow_layout = *shLayout;
        d->linear_bo = m2a_bo_retain(linTex->_bo);
        d->linear_offset = (uint64_t)linTex->_bufferOffset;
        d->linear_layout = linTex->_hwLayout;
        d->linear_pitch = (uint32_t)linTex->_hwLayout.pitch0;
    }
}

- (void)expandBbShadowDirtySid:(uint32_t)sid
                            x0:(uint32_t)x0
                            y0:(uint32_t)y0
                            x1:(uint32_t)x1
                            y1:(uint32_t)y1 {
    if (sid == 0u || x1 <= x0 || y1 <= y0) {
        return;
    }
    for (uint32_t i = 0u; i < _bbDirtyShadowCount && i < M2A_BB_SHADOW_MAX; i++) {
        struct m2a_bb_cb_dirty_shadow *d = &_bbDirtyShadows[i];
        if (d->sid == sid) {
            if (x0 >= d->width || y0 >= d->height) {
                return;
            }
            if (x1 > d->width) {
                x1 = d->width;
            }
            if (y1 > d->height) {
                y1 = d->height;
            }
            if (x0 < d->dirty_x0) {
                d->dirty_x0 = x0;
            }
            if (y0 < d->dirty_y0) {
                d->dirty_y0 = y0;
            }
            if (x1 > d->dirty_x1) {
                d->dirty_x1 = x1;
            }
            if (y1 > d->dirty_y1) {
                d->dirty_y1 = y1;
            }
            return;
        }
    }
}

- (void)resolveBbDirtyShadowsBeforeCommit {
    [self resolveBbDirtyShadowsForCommit:NO];
}

struct m2a_bb_snap_item {
    struct m2a_bo         *shadow_bo;
    struct m2a_bo         *linear_bo;
    struct a7xx_tex_layout shadow_layout;
    struct a7xx_tex_layout linear_layout;
    uint32_t               linear_pitch;
    uint32_t               base_fmt;
    uint32_t               width;
    uint32_t               height;
};

static void m2a_bb_blit_snap_items(struct m2a_plugin_device_state *dSt,
                                   struct m2a_bb_snap_item *items,
                                   uint32_t nItems) {
    if (!dSt || !dSt->core_dev || !items || nItems == 0u) {
        return;
    }
    const struct m2a_chip_info *dChip = m2a_device_chip_info(dSt->core_dev);
    pthread_mutex_lock(&dSt->blit_lock);
    if (!dSt->blit_queue) {
        (void)m2a_queue_create(dSt->core_dev, 0u, &dSt->blit_queue);
    }
    if (dSt->blit_queue) {
        struct m2a_cmdbuf *cb = NULL;
        if (m2a_cmdbuf_begin(dSt->blit_queue, &cb) == M2A_OK && cb) {
            if (!dSt->blit_init_hw_emitted && dChip) {
                struct m2a_bo *initBo = NULL;
                if (m2a_bo_alloc(dSt->core_dev, 4096ULL,
                                 M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED,
                                 true, &initBo) == M2A_OK && initBo) {
                    struct m2a_cs initCs;
                    if (m2a_cs_init(&initCs, initBo) == M2A_OK) {
                        m2a_hw_ops_for_chip(dChip)->emit_init_hw(&initCs, dChip);
                        uint32_t dw = m2a_cs_dwords(&initCs);
                        if (dw > 0u) {
                            m2a_bo_sync_cache(initBo, 0ULL,
                                              (uint64_t)dw * 4ULL,
                                              M2A_CACHE_CLEAN);
                            (void)m2a_cmdbuf_add_ib(cb, initBo, dw);
                            dSt->blit_init_hw_emitted = YES;
                        }
                    }
                    m2a_bo_release(initBo);
                }
            }
            for (uint32_t i = 0u; i < nItems; i++) {
                struct m2a_blit_op op;
                memset(&op, 0, sizeof(op));
                op.kind = A7XX_BLIT_COPY_TEX;
                op.chip = dChip;
                op.src_bo = items[i].shadow_bo;
                op.src_offset = 0ULL;
                op.src_layout = &items[i].shadow_layout;
                op.src_format = items[i].base_fmt;
                op.src_pitch = items[i].shadow_layout.pitch0;
                op.dst_bo = items[i].linear_bo;
                op.dst_offset = 0ULL;
                op.dst_layout = &items[i].linear_layout;
                op.dst_format = items[i].base_fmt;
                op.dst_pitch = items[i].linear_pitch;
                op.width = items[i].width;
                op.height = items[i].height;
                op.flush_after = true;
                a7xx_hw_emit_blit(cb, &op);
            }
            uint64_t ep = 0ULL;
            if (m2a_cmdbuf_commit(cb, &ep) == M2A_OK) {
                (void)m2a_cmdbuf_wait_completed(cb, UINT64_MAX);
            }
            m2a_cmdbuf_release(cb);
        }
    }
    pthread_mutex_unlock(&dSt->blit_lock);
    for (uint32_t i = 0u; i < nItems; i++) {
        struct m2a_bo *linBO = items[i].linear_bo;
        if (linBO && m2a_bo_needs_host_dcache_sync(linBO)) {
            uint64_t syncBytes = linBO->alloc_size > 0ULL
                                     ? linBO->alloc_size
                                     : linBO->logical_size;
            if (syncBytes > 0ULL) {
                m2a_bo_sync_cache(linBO, 0ULL, syncBytes, M2A_CACHE_INVALIDATE);
            }
        }
        if (items[i].shadow_bo) {
            m2a_bo_release(items[i].shadow_bo);
        }
        if (linBO) {
            m2a_bo_release(linBO);
        }
    }
}

static void m2a_xproc_flush_sids(struct m2a_plugin_device_state *dSt,
                                 const uint32_t *sids,
                                 uint32_t count,
                                 BOOL checkSeq,
                                 uint64_t expectedSeq) {
    if (!dSt || !dSt->core_dev || !sids || count == 0u) {
        return;
    }
    struct m2a_bb_snap_item items[M2A_BB_SHADOW_MAX];
    uint32_t nItems = 0u;
    pthread_mutex_lock(&dSt->bb_shadow_lock);
    uint32_t cnt = atomic_load_explicit(&dSt->bb_shadow_count, memory_order_relaxed);
    for (uint32_t si = 0u; si < count && nItems < M2A_BB_SHADOW_MAX; si++) {
        uint32_t sid = sids[si];
        if (sid == 0u) {
            continue;
        }
        for (uint32_t k = 0u; k < cnt && k < M2A_BB_SHADOW_MAX; k++) {
            struct m2a_bb_ubwc_shadow *e = &dSt->bb_shadows[k];
            if (e->sid == sid && e->xproc_ubwc_registered && e->linear_stale &&
                (!checkSeq || e->idle_sync_seq == expectedSeq) &&
                e->shadow_bo && e->linear_bo && e->width > 0u && e->height > 0u) {
                struct m2a_bb_snap_item *it = &items[nItems++];
                it->shadow_bo = m2a_bo_retain(e->shadow_bo);
                it->linear_bo = m2a_bo_retain(e->linear_bo);
                it->shadow_layout = e->shadow_layout;
                it->linear_layout = e->linear_layout;
                it->linear_pitch = e->linear_pitch;
                it->base_fmt = e->base_fmt ? e->base_fmt : M2A_FMT_BGRA8_UNORM;
                it->width = e->width;
                it->height = e->height;
                e->linear_stale = NO;
                break;
            }
        }
    }
    pthread_mutex_unlock(&dSt->bb_shadow_lock);
    if (nItems > 0u) {
        m2a_bb_blit_snap_items(dSt, items, nItems);
    }
}

static void m2a_bb_ensure_ubwc_snap_thread(id device, struct m2a_plugin_device_state *st) {
    if (!device || !st || !st->core_dev || !m2a_is_backboardd()) {
        return;
    }
    if (atomic_exchange_explicit(&st->bb_snap_thread_started, true, memory_order_acq_rel)) {
        return;
    }
    id devHold = [device retain];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        struct m2a_plugin_device_state *dSt = m2a_plugin_device_state_for(devHold);
        while (dSt && dSt->core_dev) {
            if (m2a_device_register_ubwc_shadow(dSt->core_dev, 0ULL, 0ULL,
                                                0u, 0u, 0u, 0u, 0u, 0u, 1u) != M2A_OK) {
                break;
            }
            struct m2a_bb_snap_item items[M2A_BB_SHADOW_MAX];
            uint32_t nItems = 0u;
            pthread_mutex_lock(&dSt->bb_shadow_lock);
            uint32_t cnt = atomic_load_explicit(&dSt->bb_shadow_count, memory_order_relaxed);
            for (uint32_t k = 0u; k < cnt && k < M2A_BB_SHADOW_MAX; k++) {
                struct m2a_bb_ubwc_shadow *e = &dSt->bb_shadows[k];
                if (e->dpu_ubwc_registered && e->linear_stale &&
                    e->shadow_bo && e->linear_bo && e->width > 0u && e->height > 0u) {
                    struct m2a_bb_snap_item *it = &items[nItems++];
                    it->shadow_bo = m2a_bo_retain(e->shadow_bo);
                    it->linear_bo = m2a_bo_retain(e->linear_bo);
                    it->shadow_layout = e->shadow_layout;
                    it->linear_layout = e->linear_layout;
                    it->linear_pitch = e->linear_pitch;
                    it->base_fmt = e->base_fmt ? e->base_fmt : M2A_FMT_BGRA8_UNORM;
                    it->width = e->width;
                    it->height = e->height;
                    e->linear_stale = NO;
                }
            }
            pthread_mutex_unlock(&dSt->bb_shadow_lock);
            if (nItems > 0u) {
                m2a_bb_blit_snap_items(dSt, items, nItems);
            }
            (void)m2a_device_register_ubwc_shadow(dSt->core_dev, 0ULL, 0ULL,
                                                0u, 0u, 0u, 0u, 0u, 0u, 2u);
        }
        [devHold release];
    });
}

static void m2a_xproc_complete_pending_regs(struct m2a_plugin_device_state *st,
                                            const uint32_t *sids,
                                            uint32_t count,
                                            BOOL commitOk) {
    if (!st || !st->core_dev || !sids || count == 0u) {
        return;
    }
    for (uint32_t si = 0u; si < count; si++) {
        uint32_t sid = sids[si];
        if (sid == 0u) {
            continue;
        }
        struct m2a_bo *shBO = NULL;
        struct a7xx_tex_layout shLayout;
        uint64_t linVa = 0ULL;
        uint32_t baseFmt = 0u;
        uint32_t w = 0u, h = 0u, seed = 0u;
        pthread_mutex_lock(&st->bb_shadow_lock);
        uint32_t cnt = atomic_load_explicit(&st->bb_shadow_count, memory_order_relaxed);
        for (uint32_t i = 0u; i < cnt && i < M2A_BB_SHADOW_MAX; i++) {
            struct m2a_bb_ubwc_shadow *e = &st->bb_shadows[i];
            if (e->sid == sid && e->xproc_ubwc_pending_reg && !e->xproc_ubwc_registered) {
                if (commitOk && e->shadow_bo && e->linear_va != 0ULL) {
                    shBO = m2a_bo_retain(e->shadow_bo);
                    shLayout = e->shadow_layout;
                    linVa = e->linear_va;
                    baseFmt = e->base_fmt;
                    w = e->width;
                    h = e->height;
                    seed = e->xproc_registered_seed;
                } else {
                    e->xproc_ubwc_pending_reg = NO;
                    e->xproc_ubwc_attempted = NO;
                }
                break;
            }
        }
        pthread_mutex_unlock(&st->bb_shadow_lock);

        if (!shBO || linVa == 0ULL) {
            if (shBO) {
                m2a_bo_release(shBO);
            }
            continue;
        }
        m2a_status_t regSt = m2a_device_xproc_ubwc_register(
            st->core_dev, linVa, shBO->handle, baseFmt,
            shLayout.slices[0].offset, shLayout.slices[0].pitch,
            shLayout.ubwc_slices[0].offset, shLayout.ubwc_slices[0].pitch,
            w, h, seed, NULL);
        pthread_mutex_lock(&st->bb_shadow_lock);
        cnt = atomic_load_explicit(&st->bb_shadow_count, memory_order_relaxed);
        for (uint32_t i = 0u; i < cnt && i < M2A_BB_SHADOW_MAX; i++) {
            struct m2a_bb_ubwc_shadow *e = &st->bb_shadows[i];
            if (e->sid == sid && e->shadow_bo == shBO) {
                e->xproc_ubwc_pending_reg = NO;
                if (regSt == M2A_OK) {
                    e->xproc_ubwc_registered = YES;
                } else {
                    e->xproc_ubwc_attempted = NO;
                }
                break;
            }
        }
        pthread_mutex_unlock(&st->bb_shadow_lock);
        m2a_bo_release(shBO);
        if (regSt == M2A_OK && m2a_is_wallpaper()) {
            (void)atomic_fetch_add_explicit(&g_m2a_wp_xreg_cnt, 1u, memory_order_relaxed);
        }
    }
}

- (void)resolveBbDirtyShadowsForCommit:(BOOL)deferDpuUbwc {
    if (_bbDirtyShadowCount == 0u) {
        return;
    }
    struct m2a_plugin_device_state *st =
        _devState ? _devState : m2a_plugin_device_state_for(_device);
    const struct m2a_chip_info *chip =
        (st && st->core_dev) ? m2a_device_chip_info(st->core_dev) : NULL;
    for (uint32_t i = 0u; i < _bbDirtyShadowCount && i < M2A_BB_SHADOW_MAX; i++) {
        struct m2a_bb_cb_dirty_shadow *d = &_bbDirtyShadows[i];
        uint64_t fullPx = (uint64_t)d->width * (uint64_t)d->height;
        BOOL emitted = NO;
        BOOL skippedDpu = NO;
        if (deferDpuUbwc && st && d->shadow_bo && d->linear_bo &&
            d->linear_offset == 0ULL &&
            d->dirty_x1 > d->dirty_x0 && d->dirty_y1 > d->dirty_y0) {
            BOOL matched = NO;
            BOOL matchedXproc = NO;
            uint64_t idleSeq = 0ULL;
            struct m2a_bo *oldLinBO = NULL;
            uint32_t sid = d->sid;
            BOOL isPendingXproc = NO;
            pthread_mutex_lock(&st->bb_shadow_lock);
            uint32_t cnt = atomic_load_explicit(&st->bb_shadow_count, memory_order_relaxed);
            for (uint32_t si = 0u; si < cnt && si < M2A_BB_SHADOW_MAX; si++) {
                struct m2a_bb_ubwc_shadow *e = &st->bb_shadows[si];
                if (e->sid == sid && e->shadow_bo == d->shadow_bo &&
                    ((_isBB && e->dpu_ubwc_registered) || (!_isBB && e->xproc_ubwc_registered))) {
                    oldLinBO = e->linear_bo;
                    e->linear_bo = m2a_bo_retain(d->linear_bo);
                    e->linear_layout = d->linear_layout;
                    e->linear_pitch = d->linear_pitch;
                    e->linear_stale = YES;
                    idleSeq = ++e->idle_sync_seq;
                    matched = YES;
                    matchedXproc = (!_isBB && e->xproc_ubwc_registered);
                    break;
                } else if (!_isBB && e->sid == sid && e->shadow_bo == d->shadow_bo &&
                           !e->xproc_ubwc_registered && e->xproc_ubwc_pending_reg) {
                    isPendingXproc = YES;
                    break;
                }
            }
            pthread_mutex_unlock(&st->bb_shadow_lock);
            if (!matched && isPendingXproc) {
                BOOL pdup = NO;
                for (uint32_t pi = 0u; pi < _xprocPendingRegCount; pi++) {
                    if (_xprocPendingRegSids[pi] == sid) {
                        pdup = YES;
                        break;
                    }
                }
                if (!pdup && _xprocPendingRegCount < M2A_BB_SHADOW_MAX) {
                    _xprocPendingRegSids[_xprocPendingRegCount++] = sid;
                }
            }
            if (oldLinBO) {
                m2a_bo_release(oldLinBO);
            }
            if (matched) {
                if (matchedXproc) {
                    BOOL dup = NO;
                    for (uint32_t di = 0u; di < _xprocDeferredSidCount; di++) {
                        if (_xprocDeferredSids[di] == sid) {
                            dup = YES;
                            break;
                        }
                    }
                    if (!dup && _xprocDeferredSidCount < M2A_BB_SHADOW_MAX) {
                        _xprocDeferredSids[_xprocDeferredSidCount++] = sid;
                    }
                    id devHold = [_device retain];
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5000000000LL),
                                   dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                        struct m2a_plugin_device_state *dSt = m2a_plugin_device_state_for(devHold);
                        if (dSt) {
                            m2a_xproc_flush_sids(dSt, &sid, 1u, YES, idleSeq);
                        }
                        [devHold release];
                    });
                } else {
                    (void)atomic_fetch_add_explicit(&st->bb_sh_dpu_skip, 1u, memory_order_relaxed);
                    if (fullPx > 0ULL) {
                        (void)atomic_fetch_add_explicit(&st->bb_sh_full_px, fullPx, memory_order_relaxed);
                    }
                    if (!atomic_load_explicit(&st->bb_snap_thread_started, memory_order_acquire)) {
                        m2a_bb_ensure_ubwc_snap_thread(_device, st);
                    }
                }
                skippedDpu = YES;
            }
        }
        if (!skippedDpu && _coreCmdBuf && d->shadow_bo && d->linear_bo &&
            d->dirty_x1 > d->dirty_x0 && d->dirty_y1 > d->dirty_y0) {
            uint32_t rx0 = d->dirty_x0 & ~63u;
            uint32_t ry0 = d->dirty_y0 & ~15u;
            uint32_t rx1 = (d->dirty_x1 + 63u) & ~63u;
            uint32_t ry1 = (d->dirty_y1 + 15u) & ~15u;
            if (rx1 > d->width) {
                rx1 = d->width;
            }
            if (ry1 > d->height) {
                ry1 = d->height;
            }
            if (rx1 > rx0 && ry1 > ry0) {
                uint32_t rw = rx1 - rx0;
                uint32_t rh = ry1 - ry0;
                struct m2a_blit_op op;
                memset(&op, 0, sizeof(op));
                op.kind = A7XX_BLIT_COPY_TEX;
                op.chip = chip;
                op.src_bo = d->shadow_bo;
                op.src_offset = 0ULL;
                op.src_layout = &d->shadow_layout;
                uint32_t copyFmt = d->base_fmt ? d->base_fmt : M2A_FMT_BGRA8_UNORM;
                op.src_format = copyFmt;
                op.src_pitch = d->shadow_layout.pitch0;
                op.src_x = rx0;
                op.src_y = ry0;
                op.dst_bo = d->linear_bo;
                op.dst_offset = d->linear_offset;
                op.dst_layout = &d->linear_layout;
                op.dst_format = copyFmt;
                op.dst_pitch = d->linear_pitch;
                op.dst_x = rx0;
                op.dst_y = ry0;
                op.width = rw;
                op.height = rh;
                op.flush_after = false;
                a7xx_hw_emit_blit(_coreCmdBuf, &op);
                m2a_plugin_note_gpu_write_bo(_device, d->linear_bo);
                if (m2a_bo_needs_host_dcache_sync(d->linear_bo)) {
                    [self trackHostImportBO:d->linear_bo isWrite:YES];
                }
                [self markHasGpuWork];
                if (st) {
                    (void)atomic_fetch_add_explicit(&st->bb_sh_res_out, 1u, memory_order_relaxed);
                    (void)atomic_fetch_add_explicit(&st->bb_sh_res_px,
                                                    (uint64_t)rw * (uint64_t)rh,
                                                    memory_order_relaxed);
                    (void)atomic_fetch_add_explicit(&st->bb_sh_full_px, fullPx, memory_order_relaxed);
                    pthread_mutex_lock(&st->bb_shadow_lock);
                    uint32_t c = atomic_load_explicit(&st->bb_shadow_count, memory_order_relaxed);
                    for (uint32_t k = 0u; k < c && k < M2A_BB_SHADOW_MAX; k++) {
                        if (st->bb_shadows[k].sid == d->sid) {
                            st->bb_shadows[k].linear_stale = NO;
                            st->bb_shadows[k].idle_sync_seq++;
                            break;
                        }
                    }
                    pthread_mutex_unlock(&st->bb_shadow_lock);
                }
                emitted = YES;
            }
        }
        if (!emitted && !skippedDpu && st && fullPx > 0ULL) {
            (void)atomic_fetch_add_explicit(&st->bb_sh_full_px, fullPx, memory_order_relaxed);
        }
        if (d->shadow_bo) {
            m2a_bo_release(d->shadow_bo);
            d->shadow_bo = NULL;
        }
        if (d->linear_bo) {
            m2a_bo_release(d->linear_bo);
            d->linear_bo = NULL;
        }
    }
    _bbDirtyShadowCount = 0u;
}

- (BOOL)retainedReferences {
    return _retainedReferences;
}

- (MTLCommandBufferStatus)status {
    return _status;
}

- (NSError *)error {
    return _error;
}

- (void)retainResourceForLifetime:(id)resource {
    m2a_cb_retain_resource(self, resource);
}

- (void)trackHostImportBO:(struct m2a_bo *)bo isWrite:(BOOL)isWrite {
    if (!bo) {
        return;
    }
    if (_coreCmdBuf) {
        (void)m2a_cmdbuf_attach_bo(_coreCmdBuf, bo);
    }
    if (!isWrite || !m2a_bo_needs_host_dcache_sync(bo)) {
        return;
    }
    os_unfair_lock_lock(&_retainLock);
    if (!_hostImportDirtyBOs) {
        _hostImportDirtyBOs = [[NSMutableArray alloc] init];
    }
    BOOL foundDirty = NO;
    NSUInteger dc = [_hostImportDirtyBOs count];
    for (NSUInteger di = 0u; di < dc; di++) {
        if ((struct m2a_bo *)[(NSValue *)[_hostImportDirtyBOs objectAtIndex:di] pointerValue] == bo) {
            foundDirty = YES;
            break;
        }
    }
    if (!foundDirty) {
        [_hostImportDirtyBOs addObject:[NSValue valueWithPointer:m2a_bo_retain(bo)]];
    }
    os_unfair_lock_unlock(&_retainLock);
}

- (void)trackUnalignedIOSurfaceTexture:(M2ATexture *)texture isWrite:(BOOL)isWrite {
    M2ATexture *root = texture ? [texture unalignedIOSurfaceRoot] : nil;
    if (!root) {
        return;
    }
    BOOL addedWrite = NO;
    os_unfair_lock_lock(&_retainLock);
    if (isWrite) {
        if (!_unalignedIosWriteTextures) {
            _unalignedIosWriteTextures = [[NSMutableArray alloc] init];
        }
        if ([_unalignedIosWriteTextures indexOfObjectIdenticalTo:root] == NSNotFound) {
            [_unalignedIosWriteTextures addObject:root];
            addedWrite = YES;
        }
    } else {
        BOOL alreadyWritten = (_unalignedIosWriteTextures &&
                               [_unalignedIosWriteTextures indexOfObjectIdenticalTo:root] != NSNotFound);
        if (!alreadyWritten) {
            if (!_unalignedIosReadTextures) {
                _unalignedIosReadTextures = [[NSMutableArray alloc] init];
            }
            if ([_unalignedIosReadTextures indexOfObjectIdenticalTo:root] == NSNotFound) {
                [_unalignedIosReadTextures addObject:root];
            }
        }
    }
    os_unfair_lock_unlock(&_retainLock);
    if (addedWrite) {
        [root incUnalignedIOSurfacePendingWrite];
    }
}

- (struct m2a_bo *)bindMirroredInputBuffer:(M2ABuffer *)buffer cmdBuf:(struct m2a_cmdbuf *)coreCB {
    if (!buffer) {
        return NULL;
    }
    if (![buffer isMirrored] || ![buffer externalPtr]) {
        struct m2a_bo *bo = [buffer coreBO];
        if (m2a_bo_needs_host_dcache_sync(bo)) {
            [self trackHostImportBO:bo isWrite:NO];
        }
        return bo;
    }
    os_unfair_lock_lock(&_retainLock);
    if (_mirroredBuffers) {
        NSUInteger idx = [_mirroredBuffers indexOfObjectIdenticalTo:buffer];
        if (idx != NSNotFound && _mirroredBufferTargets && idx < [_mirroredBufferTargets count]) {
            struct m2a_bo *existing =
                (struct m2a_bo *)[(NSValue *)[_mirroredBufferTargets objectAtIndex:idx] pointerValue];
            os_unfair_lock_unlock(&_retainLock);
            return existing ? existing : [buffer coreBO];
        }
    }
    os_unfair_lock_unlock(&_retainLock);

    if (coreCB) {
        (void)[buffer maybePromoteToHostImportForCmdBuf:coreCB];
    }
    if (![buffer isMirrored]) {
        struct m2a_bo *bo = [buffer coreBO];
        if (m2a_bo_needs_host_dcache_sync(bo)) {
            [self trackHostImportBO:bo isWrite:NO];
        }
        return bo;
    }
    struct m2a_bo *bo = [buffer rotateMirroredBOIfBusy];
    if (!bo) {
        return NULL;
    }
    os_unfair_lock_lock(&_retainLock);
    if (!_mirroredBuffers) {
        _mirroredBuffers = [[NSMutableArray alloc] init];
        _mirroredBufferTargets = [[NSMutableArray alloc] init];
    }
    NSUInteger idx = [_mirroredBuffers indexOfObjectIdenticalTo:buffer];
    if (idx == NSNotFound) {
        [buffer incPendingMirrorSync];
        [_mirroredBuffers addObject:buffer];
        [_mirroredBufferTargets addObject:[NSValue valueWithPointer:m2a_bo_retain(bo)]];
    } else if (_mirroredBufferTargets && idx < [_mirroredBufferTargets count]) {
        bo = (struct m2a_bo *)[(NSValue *)[_mirroredBufferTargets objectAtIndex:idx] pointerValue];
    }
    os_unfair_lock_unlock(&_retainLock);
    return bo;
}

- (void)trackMirroredBuffer:(M2ABuffer *)buffer {
    if (!buffer) {
        return;
    }
    struct m2a_bo *bo = [buffer coreBO];
    os_unfair_lock_lock(&_retainLock);
    if (!_mirroredBuffers) {
        _mirroredBuffers = [[NSMutableArray alloc] init];
        _mirroredBufferTargets = [[NSMutableArray alloc] init];
    }
    if ([_mirroredBuffers indexOfObjectIdenticalTo:buffer] == NSNotFound) {
        [buffer incPendingMirrorSync];
        [_mirroredBuffers addObject:buffer];
        [_mirroredBufferTargets addObject:[NSValue valueWithPointer:(bo ? m2a_bo_retain(bo) : NULL)]];
    }
    os_unfair_lock_unlock(&_retainLock);
}

- (void)trackMirroredReadbackBuffer:(M2ABuffer *)buffer {
    if (!buffer) {
        return;
    }
    os_unfair_lock_lock(&_retainLock);
    if (!_mirroredReadbackBuffers) {
        _mirroredReadbackBuffers = [[NSMutableArray alloc] init];
    }
    if ([_mirroredReadbackBuffers indexOfObjectIdenticalTo:buffer] == NSNotFound) {
        [buffer incPendingMirrorReadback];
        [_mirroredReadbackBuffers addObject:buffer];
    }
    os_unfair_lock_unlock(&_retainLock);
}

- (NSMutableDictionary *)userDictionary {
    pthread_mutex_lock(&_stateLock);
    if (!_userDictionary) {
        _userDictionary = [[NSMutableDictionary dictionary] retain];
    }
    NSMutableDictionary *d = _userDictionary;
    pthread_mutex_unlock(&_stateLock);
    return d;
}

- (void)setResponsibleTaskIDs:(const unsigned int *)ids count:(NSUInteger)count {
    (void)ids;
    (void)count;
}

- (NSUInteger)protectionOptions {
    return _protectionOptions;
}

- (void)setProtectionOptions:(NSUInteger)options {
    _protectionOptions = options;
}

- (MTLCommandBufferErrorOption)errorOptions {
    return _errorOptions;
}

- (void)setErrorOptions:(MTLCommandBufferErrorOption)options {
    _errorOptions = options;
}

- (double)kernelStartTime { return _kernelStartTime; }
- (double)kernelEndTime { return _kernelEndTime; }
- (double)GPUStartTime { return _gpuStartTime; }
- (double)GPUEndTime { return _gpuEndTime; }

- (NSArray *)logs {
    return [NSArray array];
}

- (void)encodeCacheHintTag:(uint64_t)tag resourceGroups:(const id *)groups count:(NSUInteger)count {
    (void)tag;
    (void)groups;
    (void)count;
}

- (void)encodeCacheHintFinalize:(uint64_t)tag resourceGroups:(const id *)groups count:(NSUInteger)count {
    (void)tag;
    (void)groups;
    (void)count;
}

/* Remaining 2 of 6 Gate 0.2 MTLResidencySet Methods */
- (void)useResidencySet:(id<MTLResidencySet>)residencySet {
    if (!residencySet || !_coreCmdBuf) {
        return;
    }
    _usedResidencySet = YES;
    if ([residencySet isKindOfClass:[M2AResidencySet class]]) {
        M2AResidencySet *rs = (M2AResidencySet *)residencySet;
        if ([rs coreResidencySet]) {
            (void)m2a_cmdbuf_use_residency(_coreCmdBuf, [rs coreResidencySet]);
        }
        os_unfair_lock_lock(&_retainLock);
        if (!_usedResidencySets) {
            _usedResidencySets = [[NSMutableArray alloc] init];
        }
        if ([_usedResidencySets indexOfObjectIdenticalTo:rs] == NSNotFound) {
            [_usedResidencySets addObject:rs];
        }
        os_unfair_lock_unlock(&_retainLock);
    }
    [self retainResourceForLifetime:residencySet];
}

- (void)useResidencySets:(const id<MTLResidencySet> *)residencySets count:(NSUInteger)count {
    if (!residencySets) {
        return;
    }
    for (NSUInteger i = 0u; i < count; i++) {
        [self useResidencySet:residencySets[i]];
    }
}

- (void)addScheduledHandler:(void (^)(id<MTLCommandBuffer>))block {
    if (!block) {
        return;
    }
    if (!_isBB && m2a_is_wallpaper()) {
        (void)atomic_fetch_add_explicit(&g_m2a_wp_sched_cnt, 1u, memory_order_relaxed);
    }
    id copied = [block copy];
    bool alreadyDelivered = false;
    pthread_mutex_lock(&_stateLock);
    pthread_mutex_lock(&_schedLock);
    alreadyDelivered = (_scheduledDelivered != NO);
    pthread_mutex_unlock(&_schedLock);
    if (!alreadyDelivered) {
        [_scheduledHandlers addObject:copied];
    }
    pthread_mutex_unlock(&_stateLock);
    if (alreadyDelivered) {
        struct m2a_cb_sched_dispatch *ctx =
            (struct m2a_cb_sched_dispatch *)calloc(1u, sizeof(*ctx));
        if (ctx) {
            ctx->cb_obj = (void *)[self retain];
            ctx->block = copied;
            dispatch_queue_t dq = [_queue copyRetainedCompletionQueue];
            dispatch_async_f(dq ? dq : dispatch_get_global_queue(0, 0),
                             ctx, m2a_cb_run_late_sched_on_dq);
            if (dq) {
                dispatch_release(dq);
            }
            return;
        }
    }
    [copied release];
}

- (void)addCompletedHandler:(void (^)(id<MTLCommandBuffer>))block {
    if (!block) {
        return;
    }
    id copied = [block copy];
    pthread_mutex_lock(&_stateLock);
    [_completedHandlers addObject:copied];
    pthread_mutex_unlock(&_stateLock);
    [copied release];
}

- (void)enqueue {
    if (_status == MTLCommandBufferStatusNotEnqueued) {
        _status = MTLCommandBufferStatusEnqueued;
    }
}

- (void)_deliverHandlersWithStatus:(m2a_status_t)status {
    [self _deliverHandlersWithStatus:status gpuEndTime:m2a_media_time_now()];
}

- (void)_deliverHandlersWithStatus:(m2a_status_t)status gpuEndTime:(double)gpuEndTime {
    pthread_mutex_lock(&_schedLock);
    while (!_commitSubmitted) {
        pthread_cond_wait(&_schedCond, &_schedLock);
    }
    BOOL needDeferSched = _deferSchedToComplete;
    while (!needDeferSched && !_scheduledDelivered) {
        pthread_cond_wait(&_schedCond, &_schedLock);
    }
    pthread_mutex_unlock(&_schedLock);

    NSArray *sched = nil;
    NSArray *comp = nil;
    NSArray *retained = nil;
    NSArray *readbacks = nil;
    NSArray *dirtyHostBOs = nil;
    NSArray *unalignedWrites = nil;
    uint32_t pendingRegs[M2A_BB_SHADOW_MAX];
    uint32_t pendingRegCnt = 0u;
    pthread_mutex_lock(&_stateLock);
    if (_traceRec) {
        if (status != M2A_OK && m2a_trace_get_mode() == M2A_TRACE_OUT_LOG_ON_ERR) {
            struct m2a_plugin_device_state *devSt = m2a_plugin_device_state_for(_device);
            (void)m2a_cb_recorder_flush_log(_traceRec, m2a_plugin_trace_log_sink,
                                            devSt ? devSt->core_dev : NULL);
        }
        m2a_cb_recorder_destroy(_traceRec);
        _traceRec = NULL;
    }
    _status = (status == M2A_OK) ? MTLCommandBufferStatusCompleted : MTLCommandBufferStatusError;
    double t_gpu_end = (gpuEndTime > 0.0) ? gpuEndTime : m2a_media_time_now();
    if (_gpuStartTime <= 0.0) {
        _gpuStartTime = t_gpu_end;
    }
    if (t_gpu_end <= _gpuStartTime) {
        t_gpu_end = _gpuStartTime + 1e-6;
    }
    _gpuEndTime = t_gpu_end;
    if (status != M2A_OK && !_error) {
        _error = [[NSError errorWithDomain:@"com.metal2adreno.cmdbuf"
                                     code:(NSInteger)status
                                 userInfo:nil] retain];
    }
    if (_xprocPendingRegCount > 0u) {
        pendingRegCnt = _xprocPendingRegCount;
        if (pendingRegCnt > M2A_BB_SHADOW_MAX) {
            pendingRegCnt = M2A_BB_SHADOW_MAX;
        }
        memcpy(pendingRegs, _xprocPendingRegSids, pendingRegCnt * sizeof(uint32_t));
        _xprocPendingRegCount = 0u;
    }
    if ([_scheduledHandlers count] > 0u) {
        sched = [_scheduledHandlers copy];
        [_scheduledHandlers removeAllObjects];
    }
    if ([_completedHandlers count] > 0u) {
        comp = [_completedHandlers copy];
        [_completedHandlers removeAllObjects];
    }
    pthread_mutex_unlock(&_stateLock);
    os_unfair_lock_lock(&_retainLock);
    if ([_retainedObjects count] > 0u) {
        retained = [_retainedObjects copy];
        [_retainedObjects removeAllObjects];
    }
    if (_mirroredReadbackBuffers && [_mirroredReadbackBuffers count] > 0u) {
        readbacks = [_mirroredReadbackBuffers copy];
        [_mirroredReadbackBuffers removeAllObjects];
    }
    if (_hostImportDirtyBOs && [_hostImportDirtyBOs count] > 0u) {
        dirtyHostBOs = [_hostImportDirtyBOs copy];
        [_hostImportDirtyBOs removeAllObjects];
    }
    if (_unalignedIosWriteTextures && [_unalignedIosWriteTextures count] > 0u) {
        unalignedWrites = [_unalignedIosWriteTextures copy];
        [_unalignedIosWriteTextures removeAllObjects];
    }
    if (_usedResidencySets) {
        [_usedResidencySets removeAllObjects];
    }
    memset(_retainedCache, 0, sizeof(_retainedCache));
    os_unfair_lock_unlock(&_retainLock);

    if (dirtyHostBOs) {
        NSUInteger dc = [dirtyHostBOs count];
        for (NSUInteger di = 0u; di < dc; di++) {
            struct m2a_bo *dbo =
                (struct m2a_bo *)[(NSValue *)[dirtyHostBOs objectAtIndex:di] pointerValue];
            if (dbo) {
                uint64_t syncBytes = dbo->alloc_size > 0ULL ? dbo->alloc_size : dbo->logical_size;
                if (status == M2A_OK && syncBytes > 0ULL) {
                    m2a_bo_sync_cache(dbo, 0ULL, syncBytes, M2A_CACHE_INVALIDATE);
#ifdef __APPLE__
                    {
                        const char *pn = getprogname();
                        if (pn && strcmp(pn, "iconservicesagent") == 0) {
                            if (syncBytes <= 65536ULL) {
                                static atomic_uint s_icon_done_logs = 0u;
                                uint32_t didx = atomic_fetch_add_explicit(&s_icon_done_logs, 1u, memory_order_relaxed);
                                if (didx < 12u) {
                                    uint32_t nz = 0u, tot = 0u, px0 = 0u, pxm = 0u;
                                    m2a_scan_bo_dwords(dbo, syncBytes, &nz, &tot, &px0, &pxm);
                                    char dlog[118];
                                    snprintf(dlog, sizeof(dlog),
                                             "M2A_ICON_DONE#%u sz=%llu nz=%u/%u px0=0x%x pxm=0x%x",
                                             didx, (unsigned long long)syncBytes, nz, tot, px0, pxm);
                                    m2a_plugin_send_log_note_async(_device, dlog);
                                }
                            }
                            if (atomic_load_explicit(&g_m2a_icon_post_stitch, memory_order_acquire) &&
                                syncBytes <= 512ULL * 1024ULL) {
                                static atomic_uint s_icon_post_done = 0u;
                                uint32_t pidx = atomic_fetch_add_explicit(&s_icon_post_done, 1u, memory_order_relaxed);
                                if (pidx < 16u) {
                                    uint32_t nz = 0u, tot = 0u, px0 = 0u, pxm = 0u;
                                    m2a_scan_bo_dwords(dbo, syncBytes, &nz, &tot, &px0, &pxm);
                                    char pdlog[118];
                                    snprintf(pdlog, sizeof(pdlog),
                                             "M2A_ICON_POST_DONE#%u sz=%llu nz=%u/%u px0=0x%x pxm=0x%x",
                                             pidx, (unsigned long long)syncBytes, nz, tot, px0, pxm);
                                    m2a_plugin_send_log_note_async(_device, pdlog);
                                }
                            }
                        }
                    }
#endif
                }
                m2a_bo_release(dbo);
            }
        }
        [dirtyHostBOs release];
    }
    if (readbacks) {
        NSUInteger rbc = [readbacks count];
        for (NSUInteger rbi = 0u; rbi < rbc; rbi++) {
            M2ABuffer *rb = (M2ABuffer *)[readbacks objectAtIndex:rbi];
            if (status == M2A_OK) {
                [rb syncMirroredReadback];
            }
            [rb decPendingMirrorReadback];
        }
        [readbacks release];
    }
    if (unalignedWrites) {
        NSUInteger uwc = [unalignedWrites count];
#ifdef __APPLE__
        if (uwc > 0u &&
            atomic_load_explicit(&g_m2a_icon_post_stitch, memory_order_acquire)) {
            const char *pn = getprogname();
            if (pn && strcmp(pn, "iconservicesagent") == 0) {
                static atomic_uint s_icon_unalign_post = 0u;
                uint32_t upidx = atomic_fetch_add_explicit(&s_icon_unalign_post, 1u, memory_order_relaxed);
                if (upidx < 8u) {
                    char ulog[118];
                    snprintf(ulog, sizeof(ulog),
                             "M2A_ICON_UNALIGN_POST#%u cnt=%lu",
                             upidx, (unsigned long)uwc);
                    m2a_plugin_send_log_note_async(_device, ulog);
                }
            }
        }
#endif
        for (NSUInteger uwi = 0u; uwi < uwc; uwi++) {
            M2ATexture *ut = (M2ATexture *)[unalignedWrites objectAtIndex:uwi];
            if (status == M2A_OK) {
                [ut syncToUnalignedIOSurface];
            }
            [ut decUnalignedIOSurfacePendingWrite];
        }
        [unalignedWrites release];
    }

    if (pendingRegCnt > 0u) {
        struct m2a_plugin_device_state *regSt =
            _devState ? _devState : m2a_plugin_device_state_for(_device);
        m2a_xproc_complete_pending_regs(regSt, pendingRegs, pendingRegCnt, (status == M2A_OK));
    }

    if (needDeferSched) {
        pthread_mutex_lock(&_schedLock);
        _schedRunning = YES;
        _schedThread = pthread_self();
        pthread_mutex_unlock(&_schedLock);
    }

    if (sched) {
        NSUInteger sc = [sched count];
        for (NSUInteger i = 0u; i < sc; i++) {
            M2ACommandBufferHandler h = (M2ACommandBufferHandler)[sched objectAtIndex:i];
            h((id<MTLCommandBuffer>)self);
        }
        [sched release];
    }

    if (needDeferSched) {
        pthread_mutex_lock(&_schedLock);
        _schedRunning = NO;
        _scheduledDelivered = YES;
        pthread_cond_broadcast(&_schedCond);
        pthread_mutex_unlock(&_schedLock);
    }

    if (comp) {
        NSUInteger cc = [comp count];
        for (NSUInteger i = 0u; i < cc; i++) {
            M2ACommandBufferHandler h = (M2ACommandBufferHandler)[comp objectAtIndex:i];
            h((id<MTLCommandBuffer>)self);
        }
        [comp release];
    }
    [retained release];

    if (!_isBB && m2a_is_wallpaper()) {
        uint32_t wc = (uint32_t)atomic_fetch_add_explicit(&g_m2a_wp_comp_cnt, 1u, memory_order_relaxed) + 1u;
        if (wc == 8u && !atomic_exchange_explicit(&g_m2a_wp_sync_logged, true, memory_order_acq_rel)) {
            char wline[160];
            snprintf(wline, sizeof(wline),
                     "M2A_WP_SYNC sched=%u pres=%u sig=%u wus=%u xreg=%u",
                     (unsigned)atomic_load_explicit(&g_m2a_wp_sched_cnt, memory_order_relaxed),
                     (unsigned)atomic_load_explicit(&g_m2a_wp_pres_cnt, memory_order_relaxed),
                     (unsigned)atomic_load_explicit(&g_m2a_wp_sig_cnt, memory_order_relaxed),
                     (unsigned)atomic_load_explicit(&g_m2a_wp_wus_cnt, memory_order_relaxed),
                     (unsigned)atomic_load_explicit(&g_m2a_wp_xreg_cnt, memory_order_relaxed));
            m2a_plugin_send_log_note_async(_device, wline);
        }
    }

    if (_completionGroup) {
        dispatch_group_leave(_completionGroup);
    }

    struct m2a_plugin_device_state *trimSt = m2a_plugin_device_state_for(_device);
    if (trimSt) {
        if (trimSt->idle_trim_timer) {
            m2a_plugin_note_daemon_activity(_device);
        }
        uint32_t tc = (uint32_t)atomic_fetch_add_explicit(&trimSt->surface_trim_counter, 1u,
                                                           memory_order_relaxed) + 1u;
        if ((tc & 127u) == 0u) {
            m2a_plugin_trim_iosurface_cache(_device, false);
        }
    }
}

- (void)_syncMirroredInputsForCommit {
    if ([_queue hasResidencySets]) {
        NSArray *qSets = [_queue snapshotResidencySets];
        NSUInteger qCount = qSets ? [qSets count] : 0u;
        for (NSUInteger i = 0u; i < qCount; i++) {
            [self useResidencySet:(id<MTLResidencySet>)[qSets objectAtIndex:i]];
        }
    }

    NSArray *mirrored = nil;
    NSArray *targets = nil;
    NSArray *unalignedReads = nil;
    NSArray *resSets = nil;
    os_unfair_lock_lock(&_retainLock);
    if (_mirroredBuffers && [_mirroredBuffers count] > 0u) {
        mirrored = [_mirroredBuffers copy];
        targets = _mirroredBufferTargets ? [_mirroredBufferTargets copy] : nil;
        [_mirroredBuffers removeAllObjects];
        [_mirroredBufferTargets removeAllObjects];
    }
    if (_unalignedIosReadTextures && [_unalignedIosReadTextures count] > 0u) {
        unalignedReads = [_unalignedIosReadTextures copy];
        [_unalignedIosReadTextures removeAllObjects];
    }
    if (_usedResidencySets && [_usedResidencySets count] > 0u) {
        resSets = [_usedResidencySets copy];
        [_usedResidencySets removeAllObjects];
    }
    os_unfair_lock_unlock(&_retainLock);

    if (mirrored) {
        NSUInteger mc = [mirrored count];
        NSUInteger tc = targets ? [targets count] : 0u;
        for (NSUInteger mi = 0u; mi < mc; mi++) {
            M2ABuffer *mb = (M2ABuffer *)[mirrored objectAtIndex:mi];
            struct m2a_bo *tbo = (mi < tc)
                ? (struct m2a_bo *)[(NSValue *)[targets objectAtIndex:mi] pointerValue]
                : NULL;
            if (tbo) {
                [mb syncMirroredTargetBO:tbo];
                m2a_bo_release(tbo);
            } else {
                [mb syncMirroredContents];
            }
            [mb decPendingMirrorSync];
        }
    }
    if (unalignedReads) {
        NSUInteger urc = [unalignedReads count];
        for (NSUInteger uri = 0u; uri < urc; uri++) {
            [(M2ATexture *)[unalignedReads objectAtIndex:uri] syncFromUnalignedIOSurface];
        }
        [unalignedReads release];
    }
    if (resSets) {
        struct m2a_plugin_device_state *msSt = m2a_plugin_device_state_for(_device);
        M2ABuffer *rsSynced[64];
        uint32_t rsSyncedCnt = 0u;
        NSUInteger rsc = [resSets count];
        for (NSUInteger rsi = 0u; rsi < rsc; rsi++) {
            M2AResidencySet *rs = (M2AResidencySet *)[resSets objectAtIndex:rsi];
            if ([rs mirroredBufferCount] == 0u) {
                continue;
            }
            NSArray *rsMir = [rs copyMirroredBuffers];
            if (!rsMir) {
                continue;
            }
            NSUInteger rmc = [rsMir count];
            for (NSUInteger rmi = 0u; rmi < rmc; rmi++) {
                M2ABuffer *mb = (M2ABuffer *)[rsMir objectAtIndex:rmi];
                if (mirrored && [mirrored indexOfObjectIdenticalTo:mb] != NSNotFound) {
                    continue;
                }
                BOOL seen = NO;
                for (uint32_t si = 0u; si < rsSyncedCnt; si++) {
                    if (rsSynced[si] == mb) {
                        seen = YES;
                        break;
                    }
                }
                if (seen) {
                    continue;
                }
                if (rsSyncedCnt < 64u) {
                    rsSynced[rsSyncedCnt++] = mb;
                }
                [mb syncMirroredContents];
                if (msSt) {
                    atomic_fetch_add_explicit(&msSt->mirror_sync_rs_cnt, 1u, memory_order_relaxed);
                }
            }
            [rsMir release];
        }
        [resSets release];
    }
    [targets release];
    [mirrored release];
}

- (void)_executeCommitWithPendingWaits:(NSArray *)pendingWaits
                         commitEntryNs:(uint64_t)t_commit_entry
                                  isBB:(bool)isBB
                         trackAsyncSeq:(BOOL)trackAsyncSeq {
    const bool bbProf = (isBB && _bbProf);
    if (pendingWaits) {
        NSUInteger wc = [pendingWaits count];
        for (NSUInteger wi = 0u; wi + 1u < wc; wi += 2u) {
            id evObj = [pendingWaits objectAtIndex:wi];
            NSNumber *valObj = (NSNumber *)[pendingWaits objectAtIndex:(wi + 1u)];
            uint64_t waitVal = [valObj unsignedLongLongValue];
            if ([evObj respondsToSelector:@selector(signaledValue)] &&
                [(id<MTLSharedEvent>)evObj signaledValue] < waitVal &&
                [evObj respondsToSelector:@selector(waitUntilSignaledValue:timeoutMS:)]) {
                BOOL signaled = [(M2ASharedEvent *)evObj waitUntilSignaledValue:waitVal timeoutMS:200u];
                if (!signaled) {
                    m2a_plugin_diag_hit(_device, M2A_DIAG_SHARED_EVENT_WAIT_TIMEOUT,
                                        "SHARED_EVENT_WAIT_TIMEOUT", waitVal,
                                        [(id<MTLSharedEvent>)evObj signaledValue]);
                }
            }
        }
    }

    uint64_t t_after_waits = bbProf ? m2a_now_ns() : 0ULL;
    if (bbProf && t_commit_entry > 0ULL && t_after_waits > t_commit_entry) {
        (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.wait_us,
                                        (t_after_waits - t_commit_entry) / 1000ULL,
                                        memory_order_relaxed);
    }

    struct m2a_cb_completion_dispatch *disp = m2a_cb_disp_alloc();
    if (disp) {
        dispatch_queue_t dq = [_queue copyRetainedCompletionQueue];
        disp->dq = dq;
        disp->cb_obj = (void *)[self retain];
        disp->submit_time_ns = bbProf ? m2a_now_ns() : 0ULL;
        disp->log_wp_ts = (!isBB && m2a_is_wallpaper());
        if (_completionGroup) {
            dispatch_group_enter(_completionGroup);
        }
        (void)m2a_cmdbuf_set_completion(_coreCmdBuf, m2a_cb_retire_trampoline, disp);
    }

    if (_hasGpuWork && _coreCmdBuf) {
        a7xx_cb_ensure_end_flush(_coreCmdBuf);
    }

    if (M2A_TRACE_ENABLED() && _traceRec) {
        enum m2a_trace_out_mode tmode = m2a_trace_get_mode();
        if (tmode == M2A_TRACE_OUT_FILE) {
            (void)m2a_cb_recorder_write_and_destroy(_traceRec);
            _traceRec = NULL;
        } else if (tmode == M2A_TRACE_OUT_LOG_ALL) {
            struct m2a_plugin_device_state *devSt = m2a_plugin_device_state_for(_device);
            (void)m2a_cb_recorder_flush_log(_traceRec, m2a_plugin_trace_log_sink,
                                            devSt ? devSt->core_dev : NULL);
            m2a_cb_recorder_destroy(_traceRec);
            _traceRec = NULL;
        }
    }

    m2a_plugin_maybe_log_perf(_device);
    m2a_plugin_maybe_log_bo_stat(_device);

#ifdef __APPLE__
    {
        const char *pn = getprogname();
        if (pn && strcmp(pn, "iconservicesagent") == 0 &&
            atomic_load_explicit(&g_m2a_icon_post_stitch, memory_order_acquire)) {
            static atomic_uint s_icon_cb_post = 0u;
            uint32_t cbIdx = atomic_fetch_add_explicit(&s_icon_cb_post, 1u, memory_order_relaxed);
            if (cbIdx < 16u || cbIdx == 20u || cbIdx == 30u || cbIdx == 40u ||
                cbIdx == 60u || cbIdx == 80u || cbIdx == 100u) {
                char cblog[118];
                snprintf(cblog, sizeof(cblog),
                         "M2A_ICON_CB_POST#%u rp=%u cs=%u bl=%u %ux%u gpu=%d",
                         cbIdx, _iconPostRpCnt, _iconPostCsCnt, _iconPostBlitCnt,
                         _iconPostW, _iconPostH, _hasGpuWork ? 1 : 0);
                m2a_plugin_send_log_note_async(_device, cblog);
                id<MTLDevice> cbDev = _device;
                [self addCompletedHandler:^(id<MTLCommandBuffer> doneCb) {
                    char dlog[118];
                    snprintf(dlog, sizeof(dlog), "M2A_ICON_CB_POST_DONE#%u st=%ld",
                             cbIdx, (long)[doneCb status]);
                    m2a_plugin_send_log_note_async(cbDev, dlog);
                }];
            }
        }
    }
#endif

    uint64_t t_before_sub = 0ULL;
    if (bbProf) {
        t_before_sub = m2a_now_ns();
        if (t_after_waits > 0ULL && t_before_sub > t_after_waits) {
            (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.sync_us,
                                            (t_before_sub - t_after_waits) / 1000ULL,
                                            memory_order_relaxed);
        }
        if (disp) {
            disp->submit_time_ns = t_before_sub;
        }
    }

    double t_kernel_start = m2a_media_time_now();
    uint64_t epoch = 0u;
    m2a_status_t st = m2a_cmdbuf_commit(_coreCmdBuf, &epoch);
    if (trackAsyncSeq) {
        m2a_bb_note_commit_done(_device);
    }
    double t_kernel_end = m2a_media_time_now();
    if (t_kernel_end <= t_kernel_start) {
        t_kernel_end = t_kernel_start + 1e-6;
    }
    if (bbProf) {
        struct m2a_flush_state *fst = m2a_cmdbuf_flush_state(_coreCmdBuf);
        if (fst && fst->emitted_flush_count > 0u) {
            (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.hw_flushes,
                                            fst->emitted_flush_count,
                                            memory_order_relaxed);
        }
        uint64_t t_after_sub = m2a_now_ns();
        if (t_after_sub > t_before_sub) {
            (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.sub_us,
                                            (t_after_sub - t_before_sub) / 1000ULL,
                                            memory_order_relaxed);
        }
        uint64_t ioctl_ns = m2a_cmdbuf_last_submit_ioctl_ns(_coreCmdBuf);
        if (ioctl_ns > 0ULL) {
            (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.sub_ioctl_us,
                                            ioctl_ns / 1000ULL,
                                            memory_order_relaxed);
        }
        (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.cb, 1u, memory_order_relaxed);
        if (!_hasGpuWork) {
            (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.cb_empty, 1u, memory_order_relaxed);
        }
        if (m2a_cmdbuf_did_coalesce(_coreCmdBuf)) {
            (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.coal, 1u, memory_order_relaxed);
        }
        m2a_cb_prof_maybe_log(_device, t_after_sub);
        static atomic_uint_fast64_t s_prev_bb_sub_ns = 0ULL;
        static atomic_uint s_bb_sub_cnt = 0u;
        static atomic_uint s_bb_gap_logs = 0u;
        uint32_t subCnt = atomic_fetch_add_explicit(&s_bb_sub_cnt, 1u, memory_order_relaxed) + 1u;
        uint64_t prevSubNs = atomic_exchange_explicit(&s_prev_bb_sub_ns, t_after_sub, memory_order_acq_rel);
        uint64_t this_enc_us = (_createTimeNs > 0ULL && t_commit_entry > _createTimeNs)
                                   ? ((t_commit_entry - _createTimeNs) / 1000ULL)
                                   : 0ULL;
        uint64_t this_wait_us = (t_commit_entry > 0ULL && t_after_waits > t_commit_entry)
                                    ? ((t_after_waits - t_commit_entry) / 1000ULL)
                                    : 0ULL;
        uint64_t this_sub_us = (t_before_sub > 0ULL && t_after_sub > t_before_sub)
                                   ? ((t_after_sub - t_before_sub) / 1000ULL)
                                   : 0ULL;
        uint64_t this_gap_us = (prevSubNs > 0ULL && t_after_sub > prevSubNs)
                                   ? ((t_after_sub - prevSubNs) / 1000ULL)
                                   : 0ULL;
        uint64_t this_q_us = (prevSubNs > 0ULL && _createTimeNs > prevSubNs)
                                 ? ((_createTimeNs - prevSubNs) / 1000ULL)
                                 : 0ULL;
        uint64_t this_cpu_us = _encodeCpuNs / 1000ULL;
        uint64_t this_m2a_us = _m2aEncWallNs / 1000ULL;
        uint64_t this_in_us = m2a_ticks_to_us(_m2aInTicks);
        uint64_t this_res_us = _encodeResNs / 1000ULL;
        if (subCnt > 120u &&
            ((this_gap_us >= 13000ULL && this_gap_us <= 45000ULL) ||
             this_enc_us >= 3500ULL || this_sub_us >= 3500ULL)) {
            if (atomic_fetch_add_explicit(&s_bb_gap_logs, 1u, memory_order_relaxed) < 256u) {
                char gline[288];
                if (this_enc_us >= 3500ULL) {
                    snprintf(gline, sizeof(gline),
                             "M2A_BB_GAP gap=%llu q=%llu e=%llu cpu=%llu m2a=%llu in=%llu res=%llu rop=%s:%llu/%u c=%u rp=%u dr=%u rinit=%llu rend=%llu sb=%llu w=%llu sid=%u",
                             (unsigned long long)this_gap_us,
                             (unsigned long long)this_q_us,
                             (unsigned long long)this_enc_us,
                             (unsigned long long)this_cpu_us,
                             (unsigned long long)this_m2a_us,
                             (unsigned long long)this_in_us,
                             (unsigned long long)this_res_us,
                             _encodeTopOp ? _encodeTopOp : "-",
                             (unsigned long long)_encodeTopOpUs,
                             (unsigned)_encodeResCnt,
                             (unsigned)_commitCpuId,
                             (unsigned)_bbRpCount,
                             (unsigned)_bbDrawCount,
                             (unsigned long long)(_bbRpInitNs / 1000ULL),
                             (unsigned long long)(_bbRpEndNs / 1000ULL),
                             (unsigned long long)this_sub_us,
                             (unsigned long long)this_wait_us,
                             (unsigned)subCnt);
                } else {
                    snprintf(gline, sizeof(gline),
                             "M2A_BB_GAP gap=%llu q=%llu e=%llu cpu=%llu m2a=%llu in=%llu res=%llu rop=%s:%llu/%u c=%u rp=%u dr=%u sb=%llu w=%llu sid=%u",
                             (unsigned long long)this_gap_us,
                             (unsigned long long)this_q_us,
                             (unsigned long long)this_enc_us,
                             (unsigned long long)this_cpu_us,
                             (unsigned long long)this_m2a_us,
                             (unsigned long long)this_in_us,
                             (unsigned long long)this_res_us,
                             _encodeTopOp ? _encodeTopOp : "-",
                             (unsigned long long)_encodeTopOpUs,
                             (unsigned)_encodeResCnt,
                             (unsigned)_commitCpuId,
                             (unsigned)_bbRpCount,
                             (unsigned)_bbDrawCount,
                             (unsigned long long)this_sub_us,
                             (unsigned long long)this_wait_us,
                             (unsigned)subCnt);
                }
                m2a_plugin_send_log_note_async(_device, gline);
            }
        }
    }

    NSArray *sched = nil;
    BOOL deferSched = NO;
    pthread_mutex_lock(&_stateLock);
    _kernelStartTime = t_kernel_start;
    _kernelEndTime = t_kernel_end;
    _gpuStartTime = t_kernel_start;
    _status = (st == M2A_OK) ? MTLCommandBufferStatusScheduled : MTLCommandBufferStatusError;
    deferSched = (!isBB && _wroteCrossProcIOSurface && st == M2A_OK);
    _deferSchedToComplete = deferSched;
    if (!deferSched && [_scheduledHandlers count] > 0u) {
        sched = [_scheduledHandlers copy];
        [_scheduledHandlers removeAllObjects];
    }
    if (st != M2A_OK && M2A_TRACE_ENABLED() && _traceRec) {
        if (m2a_trace_get_mode() == M2A_TRACE_OUT_LOG_ON_ERR) {
            struct m2a_plugin_device_state *devSt = m2a_plugin_device_state_for(_device);
            (void)m2a_cb_recorder_flush_log(_traceRec, m2a_plugin_trace_log_sink,
                                            devSt ? devSt->core_dev : NULL);
        }
        m2a_cb_recorder_destroy(_traceRec);
        _traceRec = NULL;
    }
    pthread_mutex_unlock(&_stateLock);

    pthread_mutex_lock(&_schedLock);
    _commitSubmitted = YES;
    if (!deferSched) {
        _schedRunning = YES;
        _schedThread = pthread_self();
    } else {
        pthread_cond_broadcast(&_schedCond);
    }
    pthread_mutex_unlock(&_schedLock);

    if (!deferSched) {
        if (sched) {
            NSUInteger sc = [sched count];
            for (NSUInteger i = 0u; i < sc; i++) {
                M2ACommandBufferHandler h = (M2ACommandBufferHandler)[sched objectAtIndex:i];
                h((id<MTLCommandBuffer>)self);
            }
            [sched release];
        }

        pthread_mutex_lock(&_schedLock);
        _schedRunning = NO;
        _scheduledDelivered = YES;
        pthread_cond_broadcast(&_schedCond);
        pthread_mutex_unlock(&_schedLock);
    }
}

- (void)commit {
    NSArray *pendingWaits = nil;
    pthread_mutex_lock(&_stateLock);
    if (_committed) {
        pthread_mutex_unlock(&_stateLock);
        return;
    }
    _committed = YES;
    _status = MTLCommandBufferStatusCommitted;
    if ([_pendingSharedWaits count] > 0u) {
        pendingWaits = [_pendingSharedWaits copy];
        [_pendingSharedWaits removeAllObjects];
    }
    pthread_mutex_unlock(&_stateLock);

    const bool isBB = _isBB;
    const bool bbProf = _bbProf;
    uint64_t t_commit_entry = 0ULL;
    if (bbProf) {
        t_commit_entry = m2a_now_ns();
        uint64_t t_cpu_now = m2a_thread_cpu_ns();
        if (_createCpuNs > 0ULL && t_cpu_now >= _createCpuNs) {
            _encodeCpuNs = t_cpu_now - _createCpuNs;
        }
        uint64_t t_res_now = m2a_plugin_tls_res_ns_get();
        if (t_res_now >= _createResNs) {
            _encodeResNs = t_res_now - _createResNs;
        }
        m2a_plugin_tls_res_top(&_encodeTopOp, &_encodeTopOpUs, &_encodeResCnt);
        uint64_t tpidrro = 0ULL;
        __asm__ volatile("mrs %0, TPIDRRO_EL0" : "=r"(tpidrro));
        _commitCpuId = (uint32_t)(tpidrro & 0x7ULL);
        if (_createTimeNs > 0ULL && t_commit_entry > _createTimeNs) {
            (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.enc_us,
                                            (t_commit_entry - _createTimeNs) / 1000ULL,
                                            memory_order_relaxed);
        }
        uint64_t prev_commit = atomic_exchange_explicit(&g_m2a_cb_prof.last_commit_ns,
                                                        t_commit_entry, memory_order_acq_rel);
        if (prev_commit > 0ULL && t_commit_entry > prev_commit) {
            (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.gap_us,
                                            (t_commit_entry - prev_commit) / 1000ULL,
                                            memory_order_relaxed);
        }
    }

    /* Snapshot CPU-written mirrored buffers synchronously before returning from -commit. */
    uint64_t t_m0 = bbProf ? m2a_now_ns() : 0ULL;
    [self _syncMirroredInputsForCommit];
    if (isBB || _bbDirtyShadowCount > 0u) {
        [self resolveBbDirtyShadowsForCommit:YES];
    }
    if (bbProf && t_m0 > 0ULL) {
        uint64_t t_m1 = m2a_now_ns();
        if (t_m1 > t_m0) {
            _m2aEncWallNs += (t_m1 - t_m0);
        }
        m2a_plugin_log_bb_stall(_device, "mirror", t_m0, 0ULL, 2000ULL);
    }

    bool canInline = ([_queue pendingAsyncCommits] == 0u);
    if (canInline && pendingWaits) {
        NSUInteger wc = [pendingWaits count];
        for (NSUInteger wi = 0u; wi + 1u < wc; wi += 2u) {
            id evObj = [pendingWaits objectAtIndex:wi];
            uint64_t waitVal = [(NSNumber *)[pendingWaits objectAtIndex:(wi + 1u)] unsignedLongLongValue];
            if ([evObj respondsToSelector:@selector(signaledValue)] &&
                [(id<MTLSharedEvent>)evObj signaledValue] < waitVal) {
                canInline = false;
                break;
            }
        }
    }

    dispatch_queue_t subQ = NULL;
    if (subQ) {
        if (isBB) {
            m2a_bb_note_commit_enter(_device);
        }
#if defined(__aarch64__)
        /* Finish WC stores on the recording CPU before a different core takes over. */
        struct m2a_plugin_device_state *pubState = m2a_plugin_device_state_for(_device);
        const struct m2a_chip_info *pubChip = pubState && pubState->core_dev
            ? m2a_device_chip_info(pubState->core_dev) : NULL;
        if (pubChip && pubChip->gen == M2A_GEN_8XX)
            __asm__ volatile("dsb sy" ::: "memory");
#endif
        [_queue incrementPendingAsyncCommits];
        [self retain];
        dispatch_async(subQ, ^{
            @autoreleasepool {
                [self _executeCommitWithPendingWaits:pendingWaits
                                      commitEntryNs:t_commit_entry
                                               isBB:isBB
                                      trackAsyncSeq:(isBB ? YES : NO)];
                [_queue decrementPendingAsyncCommits];
                [pendingWaits release];
                [self release];
            }
        });
        return;
    }

    if (isBB) {
        m2a_bb_note_commit_enter(_device);
    }
    [self _executeCommitWithPendingWaits:pendingWaits
                          commitEntryNs:t_commit_entry
                                   isBB:isBB
                          trackAsyncSeq:(isBB ? YES : NO)];
    [pendingWaits release];
}

- (BOOL)commitAndWaitUntilSubmitted {
    [self commit];
    [self waitUntilScheduled];
    pthread_mutex_lock(&_stateLock);
    MTLCommandBufferStatus st = _status;
    pthread_mutex_unlock(&_stateLock);
    return (st != MTLCommandBufferStatusError);
}

- (void)waitUntilScheduled {
    if (!_isBB && m2a_is_wallpaper()) {
        (void)atomic_fetch_add_explicit(&g_m2a_wp_wus_cnt, 1u, memory_order_relaxed);
    }
    pthread_mutex_lock(&_stateLock);
    BOOL isCommitted = _committed;
    pthread_mutex_unlock(&_stateLock);
    if (!isCommitted) {
        return;
    }
    pthread_mutex_lock(&_schedLock);
    while (!_scheduledDelivered &&
           !(_schedRunning && pthread_equal(_schedThread, pthread_self()))) {
        pthread_cond_wait(&_schedCond, &_schedLock);
    }
    pthread_mutex_unlock(&_schedLock);
}

- (void)waitUntilCompleted {
    pthread_mutex_lock(&_stateLock);
    BOOL isCommitted = _committed;
    pthread_mutex_unlock(&_stateLock);
    if (!isCommitted || !_coreCmdBuf) {
        return;
    }
    pthread_mutex_lock(&_schedLock);
    while (!_commitSubmitted &&
           !(_schedRunning && pthread_equal(_schedThread, pthread_self()))) {
        pthread_cond_wait(&_schedCond, &_schedLock);
    }
    pthread_mutex_unlock(&_schedLock);
    (void)m2a_cmdbuf_wait_completed(_coreCmdBuf, UINT64_MAX);
    bool inOwnSchedHandler = false;
    pthread_mutex_lock(&_schedLock);
    inOwnSchedHandler = (_schedRunning && pthread_equal(_schedThread, pthread_self()));
    pthread_mutex_unlock(&_schedLock);
    if (_completionGroup && !inOwnSchedHandler) {
        (void)dispatch_group_wait(_completionGroup, DISPATCH_TIME_FOREVER);
    }
    if (!_isBB && _xprocDeferredSidCount > 0u && _devState) {
        m2a_xproc_flush_sids(_devState, _xprocDeferredSids, _xprocDeferredSidCount, NO, 0ULL);
        _xprocDeferredSidCount = 0u;
    }
}

- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (!_coreCmdBuf || !event) {
        return;
    }
    if ([event isKindOfClass:[M2AEvent class]]) {
        (void)m2a_cmdbuf_add_signal(_coreCmdBuf, [(M2AEvent *)event syncID], value);
    }
    [self retainResourceForLifetime:event];
    BOOL isSharedEv = [event isKindOfClass:[M2ASharedEvent class]] ||
                      ([event respondsToSelector:@selector(signaledValue)] &&
                       [event respondsToSelector:@selector(setSignaledValue:)]);
    if (isSharedEv) {
        if (!_isBB && m2a_is_wallpaper()) {
            (void)atomic_fetch_add_explicit(&g_m2a_wp_sig_cnt, 1u, memory_order_relaxed);
        }
        id<MTLSharedEvent> sharedEv = (id<MTLSharedEvent>)event;
        [self addCompletedHandler:^(id<MTLCommandBuffer> cb) {
            (void)cb;
            if ([sharedEv signaledValue] < value) {
                [sharedEv setSignaledValue:value];
            }
        }];
    }
}

- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (!_coreCmdBuf || !event) {
        return;
    }
    if ([event isKindOfClass:[M2AEvent class]]) {
        (void)m2a_cmdbuf_add_wait(_coreCmdBuf, [(M2AEvent *)event syncID], value);
    }
    if ([event respondsToSelector:@selector(signaledValue)] &&
        [event respondsToSelector:@selector(waitUntilSignaledValue:timeoutMS:)]) {
        NSNumber *valObj = [NSNumber numberWithUnsignedLongLong:value];
        pthread_mutex_lock(&_stateLock);
        if (_pendingSharedWaits && valObj) {
            [_pendingSharedWaits addObject:event];
            [_pendingSharedWaits addObject:valObj];
        }
        pthread_mutex_unlock(&_stateLock);
    }
    [self retainResourceForLifetime:event];
}

- (void)_addPresentDrawable:(id<MTLDrawable>)drawable mode:(int)mode value:(NSTimeInterval)val {
    [self retainResourceForLifetime:drawable];
    if (!drawable) {
        return;
    }
    if (!_isBB && m2a_is_wallpaper()) {
        (void)atomic_fetch_add_explicit(&g_m2a_wp_pres_cnt, 1u, memory_order_relaxed);
    }
    [self addCompletedHandler:^(id<MTLCommandBuffer> cb) {
        (void)cb;
        if (mode == 1 && [drawable respondsToSelector:@selector(presentAtTime:)]) {
            [drawable presentAtTime:val];
        } else if (mode == 2 && [drawable respondsToSelector:@selector(presentAfterMinimumDuration:)]) {
            [drawable presentAfterMinimumDuration:val];
        } else {
            [drawable present];
        }
    }];
}

- (void)presentDrawable:(id<MTLDrawable>)drawable {
    [self _addPresentDrawable:drawable mode:0 value:0.0];
}

- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(NSTimeInterval)presentationTime {
    [self _addPresentDrawable:drawable mode:1 value:presentationTime];
}

- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(NSTimeInterval)duration {
    [self _addPresentDrawable:drawable mode:2 value:duration];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoder {
    return [self computeCommandEncoderWithDispatchType:MTLDispatchTypeSerial];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)dispatchType {
#ifdef __APPLE__
    if (atomic_load_explicit(&g_m2a_icon_post_stitch, memory_order_acquire)) {
        const char *pn = getprogname();
        if (pn && strcmp(pn, "iconservicesagent") == 0) {
            _iconPostCsCnt++;
        }
    }
#endif
    return [[[M2AComputeCommandEncoder alloc] initWithCommandBuffer:self
                                                        dispatchType:dispatchType] autorelease];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)computePassDescriptor {
    MTLDispatchType dt = computePassDescriptor ? computePassDescriptor.dispatchType : MTLDispatchTypeSerial;
    return [self computeCommandEncoderWithDispatchType:dt];
}

- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)descriptor {
    uint64_t t0 = (_profEnc || _bbProf) ? m2a_now_ticks() : 0ULL;
    uint64_t t0Ns = _bbProf ? m2a_now_ns() : 0ULL;
    if (_bbProf) {
        _bbRpCount++;
    }
    M2ARenderCommandEncoder *enc =
        [[[M2ARenderCommandEncoder alloc] initWithCommandBuffer:self
                                                     descriptor:descriptor] autorelease];
    if (t0 > 0ULL) {
        uint64_t t1 = m2a_now_ticks();
        if (t1 > t0) {
            uint64_t dt = t1 - t0;
            if (_profEnc) {
                (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.rp_begin_us,
                                                dt,
                                                memory_order_relaxed);
            }
            if (_bbProf) {
                _m2aInTicks += dt;
            }
        }
    }
    if (_bbProf) {
        uint64_t t1Ns = m2a_now_ns();
        if (t1Ns > t0Ns) {
            _bbRpInitNs += (t1Ns - t0Ns);
        }
        m2a_plugin_log_bb_stall(_device, "rp_init", t0Ns, 0ULL, 2000ULL);
    }
    return enc;
}

- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
#ifdef __APPLE__
    if (atomic_load_explicit(&g_m2a_icon_post_stitch, memory_order_acquire)) {
        const char *pn = getprogname();
        if (pn && strcmp(pn, "iconservicesagent") == 0) {
            _iconPostBlitCnt++;
        }
    }
#endif
    return [[[M2ABlitCommandEncoder alloc] initWithCommandBuffer:self] autorelease];
}

- (id<MTLBlitCommandEncoder>)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)blitPassDescriptor {
    (void)blitPassDescriptor;
    return [self blitCommandEncoder];
}

- (id<MTLParallelRenderCommandEncoder>)parallelRenderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)renderPassDescriptor {
    (void)renderPassDescriptor;
    return nil;
}

- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoder {
    return nil;
}

- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoderWithDescriptor:(MTLResourceStatePassDescriptor *)resourceStatePassDescriptor {
    (void)resourceStatePassDescriptor;
    return nil;
}

- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoder {
    return nil;
}

- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoderWithDescriptor:(MTLAccelerationStructurePassDescriptor *)descriptor {
    (void)descriptor;
    return nil;
}

- (void)pushDebugGroup:(NSString *)string {
    (void)string;
}

- (void)popDebugGroup {
}

@end

/* --------------------------------------------------------------------------
 * Encoders (Compute / Render / Blit)
 * -------------------------------------------------------------------------- */

@implementation M2ABaseEncoder
@dynamic device, label;

- (instancetype)initWithCommandBuffer:(M2ACommandBuffer *)commandBuffer {
    self = [super initWithDevice:[commandBuffer device]];
    if (self) {
        _commandBuffer = [commandBuffer retain];
        [_commandBuffer _markM2aEncStart];
    }
    return self;
}

- (void)dealloc {
    [_commandBuffer release];
    _commandBuffer = nil;
    [super dealloc];
}

- (M2ACommandBuffer *)commandBuffer {
    return _commandBuffer;
}

- (void)endEncoding {
    if (!_ended) {
        _ended = YES;
        [_commandBuffer _markM2aEncEnd];
    }
}

- (void)insertDebugSignpost:(NSString *)string { (void)string; }
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)barrierAfterQueueStages:(MTLStages)afterQueueStages beforeStages:(MTLStages)beforeStages {
    (void)afterQueueStages;
    (void)beforeStages;
}

- (void)useResidencySet:(id<MTLResidencySet>)residencySet {
    [_commandBuffer useResidencySet:residencySet];
}

- (void)useResidencySets:(const id<MTLResidencySet> *)residencySets count:(NSUInteger)count {
    [_commandBuffer useResidencySets:residencySets count:count];
}

- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage {
    [_commandBuffer retainResourceForLifetime:resource];
    struct m2a_cmdbuf *coreCB = _commandBuffer ? [_commandBuffer coreCmdBuf] : NULL;
    if (coreCB && resource) {
        if ([resource isKindOfClass:[M2ABuffer class]]) {
            M2ABuffer *m2aBuf = (M2ABuffer *)resource;
            if ([m2aBuf isMirrored] && (usage & 2u) != 0u) {
                [_commandBuffer trackMirroredReadbackBuffer:m2aBuf];
            }
            struct m2a_bo *bo = [_commandBuffer bindMirroredInputBuffer:m2aBuf cmdBuf:coreCB];
            if (bo) {
                (void)m2a_cmdbuf_attach_bo(coreCB, bo);
                if ((usage & 2u) != 0u) {
                    m2a_plugin_note_gpu_write_bo(_device, bo);
                    if (![m2aBuf isMirrored] && m2a_bo_needs_host_dcache_sync(bo)) {
                        [_commandBuffer trackHostImportBO:bo isWrite:YES];
                    }
                }
            }
        } else if ([resource isKindOfClass:[M2ATexture class]]) {
            M2ATexture *mtex = (M2ATexture *)resource;
            M2ABuffer *bbuf = mtex->_backingBuffer;
            if (bbuf) {
                (void)[bbuf maybePromoteToHostImportForCmdBuf:coreCB];
                [mtex rebindBackingBufferBO:[bbuf coreBO] cmdBuf:coreCB];
            }
            struct m2a_bo *bo = mtex->_bo;
            if (bo) {
                (void)m2a_cmdbuf_attach_bo(coreCB, bo);
                if ((usage & 2u) != 0u) {
                    m2a_plugin_note_gpu_write_bo(_device, bo);
                }
                if (m2a_bo_needs_host_dcache_sync(bo)) {
                    [_commandBuffer trackHostImportBO:bo isWrite:((usage & 2u) != 0u)];
                }
            }
            if (mtex->_unalignedIosShadow) {
                if ((usage & 1u) != 0u || usage == 0u) {
                    [_commandBuffer trackUnalignedIOSurfaceTexture:mtex isWrite:NO];
                }
                if ((usage & 2u) != 0u) {
                    [_commandBuffer trackUnalignedIOSurfaceTexture:mtex isWrite:YES];
                }
            }
            if (bbuf && [bbuf isMirrored]) {
                [_commandBuffer trackMirroredBuffer:bbuf];
                if ((usage & 2u) != 0u) {
                    [_commandBuffer trackMirroredReadbackBuffer:bbuf];
                }
            }
        }
    }
}

- (void)useResources:(const id<MTLResource> *)resources
               count:(NSUInteger)count
               usage:(MTLResourceUsage)usage {
    if (!resources) {
        return;
    }
    for (NSUInteger i = 0u; i < count; i++) {
        [self useResource:resources[i] usage:usage];
    }
}

- (void)useResource:(id<MTLResource>)resource
              usage:(MTLResourceUsage)usage
             stages:(MTLRenderStages)stages {
    (void)stages;
    [self useResource:resource usage:usage];
}

- (void)useResources:(const id<MTLResource> *)resources
               count:(NSUInteger)count
               usage:(MTLResourceUsage)usage
              stages:(MTLRenderStages)stages {
    (void)stages;
    [self useResources:resources count:count usage:usage];
}

- (void)useHeap:(id<MTLHeap>)heap {
    [_commandBuffer retainResourceForLifetime:heap];
}

- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)count {
    if (!heaps) {
        return;
    }
    for (NSUInteger i = 0u; i < count; i++) {
        [self useHeap:heaps[i]];
    }
}

- (void)useHeap:(id<MTLHeap>)heap stages:(MTLRenderStages)stages {
    (void)stages;
    [self useHeap:heap];
}

- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)count stages:(MTLRenderStages)stages {
    (void)stages;
    [self useHeaps:heaps count:count];
}

@end

static void m2a_note_transient_oom(id<MTLDevice> dev,
                                   struct m2a_device *coreDev,
                                   uint64_t bytes,
                                   m2a_status_t st) {
    struct m2a_bo_pool_stats ps;
    memset(&ps, 0, sizeof(ps));
    if (coreDev) {
        m2a_bo_pool_get_stats(coreDev, &ps);
    }
    char oomKey[32];
    char oomLine[192];
    snprintf(oomKey, sizeof(oomKey), "trans:%llu", (unsigned long long)bytes);
    snprintf(oomLine, sizeof(oomLine),
             "M2A_OOM pid=%d kind=trans len=%llu st=%d pool=%u/%lluMB",
             (int)getpid(), (unsigned long long)bytes, (int)st,
             (unsigned)ps.pooled_count,
             (unsigned long long)(ps.pooled_bytes >> 20));
    m2a_plugin_diag_note(dev, "OOM", "Transient", oomKey, oomLine);
}

static BOOL m2a_alloc_transient_or_bo_min_off(struct m2a_cmdbuf *coreCB,
                                              struct m2a_device *coreDev,
                                              uint64_t bytes,
                                              uint64_t minOff,
                                              uint32_t boFlags,
                                              struct m2a_bo **outBO,
                                              uint64_t *outOffset,
                                              void **outMap,
                                              BOOL *outFromSlab,
                                              m2a_status_t *outStatus) {
    *outBO = NULL;
    *outOffset = 0ULL;
    *outMap = NULL;
    *outFromSlab = NO;
    if (outStatus) {
        *outStatus = M2A_ERR_INVALID_ARG;
    }
    if (coreCB) {
        m2a_status_t st = m2a_cmdbuf_alloc_transient_min_off(coreCB, bytes, 64ULL, minOff,
                                                             boFlags, outBO, outOffset, outMap);
        if (outStatus) {
            *outStatus = st;
        }
        if (st == M2A_OK && *outBO && *outMap) {
            *outFromSlab = YES;
            return YES;
        }
        return NO;
    }
    if (minOff != 0ULL) {
        return NO;
    }
    if (coreDev) {
        m2a_status_t st = m2a_bo_alloc(coreDev, bytes, boFlags, true, outBO);
        if (outStatus) {
            *outStatus = st;
        }
        if (st == M2A_OK && *outBO) {
            *outMap = m2a_bo_cpu_map(*outBO);
            if (!*outMap) {
                m2a_bo_release(*outBO);
                *outBO = NULL;
                if (outStatus) {
                    *outStatus = M2A_ERR_NO_MEM;
                }
                return NO;
            }
            return YES;
        }
    }
    return NO;
}

static BOOL m2a_alloc_transient_or_bo(struct m2a_cmdbuf *coreCB,
                                      struct m2a_device *coreDev,
                                      uint64_t bytes,
                                      uint32_t boFlags,
                                      struct m2a_bo **outBO,
                                      uint64_t *outOffset,
                                      void **outMap,
                                      BOOL *outFromSlab,
                                      m2a_status_t *outStatus) {
    return m2a_alloc_transient_or_bo_min_off(coreCB, coreDev, bytes, 0ULL, boFlags,
                                             outBO, outOffset, outMap, outFromSlab, outStatus);
}

@implementation M2AComputeCommandEncoder

- (instancetype)initWithCommandBuffer:(M2ACommandBuffer *)commandBuffer
                         dispatchType:(MTLDispatchType)dispatchType {
    self = [super initWithCommandBuffer:commandBuffer];
    if (self) {
        _dispatchType = dispatchType;
    }
    return self;
}

- (void)_releaseBoundComputeResources {
    for (uint32_t i = 0u; i < 31u; i++) {
        [_boundBuffers[i] release];
        _boundBuffers[i] = nil;
        if (_inlineBOs[i]) {
            m2a_bo_release(_inlineBOs[i]);
            _inlineBOs[i] = NULL;
        }
    }
    for (uint32_t i = 0u; i < 32u; i++) {
        [_boundTextures[i] release];
        _boundTextures[i] = nil;
    }
    for (uint32_t i = 0u; i < 16u; i++) {
        [_boundSamplers[i] release];
        _boundSamplers[i] = nil;
    }
    [_pipeline release];
    _pipeline = nil;
}

- (void)dealloc {
    [self _releaseBoundComputeResources];
    [super dealloc];
}

- (void)endEncoding {
    [self _releaseBoundComputeResources];
    [super endEncoding];
}

- (MTLDispatchType)dispatchType {
    return _dispatchType;
}

- (void)setComputePipelineState:(id<MTLComputePipelineState>)state {
    if (_pipeline != (id)state) {
        [_pipeline release];
        _pipeline = [(M2AComputePipelineState *)state retain];
    }
    [_commandBuffer retainResourceForLifetime:state];
}

- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index < 31u) {
        if (_inlineBOs[index]) {
            m2a_bo_release(_inlineBOs[index]);
            _inlineBOs[index] = NULL;
            _inlineSizes[index] = 0u;
        }
        M2ABuffer *bufObj = [buffer isKindOfClass:[M2ABuffer class]] ? (M2ABuffer *)buffer : nil;
        if (_boundBuffers[index] != bufObj) {
            [_boundBuffers[index] release];
            _boundBuffers[index] = [bufObj retain];
        }
        _boundBufferOffsets[index] = offset;
        if (bufObj) {
            _boundBufferMask |= (1u << index);
        } else {
            _boundBufferMask &= ~(1u << index);
        }
    }
    [self useResource:buffer usage:3u];
}

- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index < 31u) {
        _boundBufferOffsets[index] = offset;
    }
}

- (void)setBuffers:(const id<MTLBuffer> *)buffers
           offsets:(const NSUInteger *)offsets
         withRange:(NSRange)range {
    if (!buffers) {
        return;
    }
    for (NSUInteger i = 0u; i < range.length; i++) {
        NSUInteger off = offsets ? offsets[i] : 0u;
        [self setBuffer:buffers[i] offset:off atIndex:range.location + i];
    }
}

- (void)setBuffer:(id<MTLBuffer>)buffer
           offset:(NSUInteger)offset
  attributeStride:(NSUInteger)stride
          atIndex:(NSUInteger)index {
    (void)stride;
    [self setBuffer:buffer offset:offset atIndex:index];
}

- (void)setBuffers:(const id<MTLBuffer> *)buffers
           offsets:(const NSUInteger *)offsets
  attributeStrides:(const NSUInteger *)strides
         withRange:(NSRange)range {
    (void)strides;
    [self setBuffers:buffers offsets:offsets withRange:range];
}

- (void)setBufferOffset:(NSUInteger)offset
        attributeStride:(NSUInteger)stride
                atIndex:(NSUInteger)index {
    (void)stride;
    [self setBufferOffset:offset atIndex:index];
}

- (void)setBytes:(void const *)bytes
          length:(NSUInteger)length
 attributeStride:(NSUInteger)stride
         atIndex:(NSUInteger)index {
    (void)stride;
    [self setBytes:bytes length:length atIndex:index];
}

- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)visibleFunctionTable
                  atBufferIndex:(NSUInteger)bufferIndex {
    (void)visibleFunctionTable;
    (void)bufferIndex;
}

- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> *)visibleFunctionTables
                 withBufferRange:(NSRange)range {
    (void)visibleFunctionTables;
    (void)range;
}

- (void)setIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)intersectionFunctionTable
                       atBufferIndex:(NSUInteger)bufferIndex {
    (void)intersectionFunctionTable;
    (void)bufferIndex;
}

- (void)setIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> *)intersectionFunctionTables
                      withBufferRange:(NSRange)range {
    (void)intersectionFunctionTables;
    (void)range;
}

- (void)setAccelerationStructure:(id<MTLAccelerationStructure>)accelerationStructure
                   atBufferIndex:(NSUInteger)bufferIndex {
    (void)accelerationStructure;
    (void)bufferIndex;
}

- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (index >= 31u || !bytes || length == 0u) {
        return;
    }
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
    if (!st || !st->core_dev) {
        return;
    }
    [_boundBuffers[index] release];
    _boundBuffers[index] = nil;
    if (_inlineBOs[index]) {
        m2a_bo_release(_inlineBOs[index]);
        _inlineBOs[index] = NULL;
    }
    struct m2a_cmdbuf *coreCB = _commandBuffer ? [_commandBuffer coreCmdBuf] : NULL;
    struct m2a_bo *bo = NULL;
    uint64_t off = 0ULL;
    void *dst = NULL;
    BOOL fromSlab = NO;
    m2a_status_t allocSt = M2A_OK;
    if (m2a_alloc_transient_or_bo(coreCB, st->core_dev, (uint64_t)length,
                                  M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                  &bo, &off, &dst, &fromSlab, &allocSt)) {
        memcpy(dst, bytes, (size_t)length);
        if (!fromSlab) {
            m2a_bo_sync_cache(bo, 0ULL, (uint64_t)length, M2A_CACHE_CLEAN);
            if (coreCB) {
                (void)m2a_cmdbuf_attach_bo(coreCB, bo);
            }
            _inlineBOs[index] = bo;
        } else {
            _inlineBOs[index] = m2a_bo_retain(bo);
        }
        _inlineSizes[index] = length;
        _boundBufferOffsets[index] = (NSUInteger)off;
        _boundBufferMask |= (1u << index);
    } else {
        m2a_note_transient_oom(_device, st->core_dev, (uint64_t)length, allocSt);
        _encodingFailed = YES;
    }
}

- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (index < 32u) {
        M2ATexture *texObj = [texture isKindOfClass:[M2ATexture class]] ? (M2ATexture *)texture : nil;
        if (_boundTextures[index] != texObj) {
            [_boundTextures[index] release];
            _boundTextures[index] = [texObj retain];
        }
    }
    [self useResource:texture usage:1u];
}

- (void)setTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    if (!textures) {
        return;
    }
    for (NSUInteger i = 0u; i < range.length; i++) {
        [self setTexture:textures[i] atIndex:range.location + i];
    }
}

- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    if (index < 16u) {
        M2ASamplerState *sObj =
            [sampler isKindOfClass:[M2ASamplerState class]] ? (M2ASamplerState *)sampler : nil;
        if (_boundSamplers[index] != sObj) {
            [_boundSamplers[index] release];
            _boundSamplers[index] = [sObj retain];
        }
    }
    [_commandBuffer retainResourceForLifetime:sampler];
}

- (void)setSamplerState:(id<MTLSamplerState>)sampler
            lodMinClamp:(float)lodMinClamp
            lodMaxClamp:(float)lodMaxClamp
                atIndex:(NSUInteger)index {
    (void)lodMinClamp;
    (void)lodMaxClamp;
    [self setSamplerState:sampler atIndex:index];
}

- (void)setSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    if (!samplers) {
        return;
    }
    for (NSUInteger i = 0u; i < range.length; i++) {
        [self setSamplerState:samplers[i] atIndex:range.location + i];
    }
}

- (void)setSamplerStates:(const id<MTLSamplerState> *)samplers
            lodMinClamps:(const float *)lodMinClamps
            lodMaxClamps:(const float *)lodMaxClamps
               withRange:(NSRange)range {
    (void)lodMinClamps;
    (void)lodMaxClamps;
    [self setSamplerStates:samplers withRange:range];
}

- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    if (index < 31u) {
        _tgMemLengths[index] = length;
        uint32_t total = 0u;
        for (uint32_t i = 0u; i < 31u; i++) {
            total += (uint32_t)_tgMemLengths[i];
        }
        _tgMemTotal = total;
    }
}

- (void)_dispatchWorkgroups:(MTLSize)workgroups threadsPerThreadgroup:(MTLSize)tpg {
    if (_ended || _encodingFailed || !_commandBuffer || ![_commandBuffer coreCmdBuf] || !_pipeline) {
        return;
    }
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
    if (!st || !st->core_dev) {
        return;
    }

    struct m2a_compute_dispatch disp;
    [_pipeline fillComputeDispatch:&disp];
    if (!disp.shader_bo || disp.shader_bytes == 0u) {
        return;
    }

    disp.local_size[0] = tpg.width > 0u ? (uint32_t)tpg.width : disp.local_size[0];
    disp.local_size[1] = tpg.height > 0u ? (uint32_t)tpg.height : disp.local_size[1];
    disp.local_size[2] = tpg.depth > 0u ? (uint32_t)tpg.depth : disp.local_size[2];
    disp.workgroups[0] = workgroups.width > 0u ? (uint32_t)workgroups.width : 1u;
    disp.workgroups[1] = workgroups.height > 0u ? (uint32_t)workgroups.height : 1u;
    disp.workgroups[2] = workgroups.depth > 0u ? (uint32_t)workgroups.depth : 1u;
    if (_tgMemTotal > disp.shared_bytes) {
        disp.shared_bytes = _tgMemTotal;
    }

    uint32_t csSubgroupSize = disp.double_threadsize ? 128u : 64u;
    uint32_t csSubgroupShift = disp.double_threadsize ? 7u : 6u;
    uint32_t csDp[16] = {
        disp.workgroups[0], disp.workgroups[1], disp.workgroups[2], 3u,
        0u, 0u, 0u, csSubgroupSize,
        disp.local_size[0], disp.local_size[1], disp.local_size[2], csSubgroupShift,
        0u, 0u, 0u, 0u
    };
    struct m2a_bo *dpBO = NULL;
    BOOL dpFromSlab = NO;
    if (disp.has_driver_params_ubo && disp.driver_params_ubo_size > 0u) {
        struct m2a_cmdbuf *coreCB = [_commandBuffer coreCmdBuf];
        uint64_t dpOff = 0ULL;
        void *dpMap = NULL;
        m2a_status_t dpSt = M2A_OK;
        if (m2a_alloc_transient_or_bo(coreCB, st->core_dev, 64ULL,
                                      M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                      &dpBO, &dpOff, &dpMap, &dpFromSlab, &dpSt)) {
            memcpy(dpMap, csDp, sizeof(csDp));
            if (!dpFromSlab) {
                m2a_bo_sync_cache(dpBO, 0ULL, 64ULL, M2A_CACHE_CLEAN);
                (void)m2a_cmdbuf_attach_bo(coreCB, dpBO);
            }
            disp.driver_params_bo = dpBO;
            disp.driver_params_offset = dpOff;
        } else {
            m2a_note_transient_oom(_device, st->core_dev, 64ULL, dpSt);
            _encodingFailed = YES;
            return;
        }
    } else if ([_pipeline numDriverParams] > 0u) {
        uint32_t dpCnt = [_pipeline numDriverParams];
        if (dpCnt > 16u) {
            dpCnt = 16u;
        }
        disp.driver_params_dwords = csDp;
        disp.driver_params_dword_count = dpCnt;
        disp.driver_params_dst_vec4 = [_pipeline driverParamsDstVec4];
    }

    disp.texture_heap = st->tex_heap;
    disp.sampler_heap = st->samp_heap;
    if (st->tex_heap) {
        disp.uses_bindless_tex = true;
    }
    if (st->samp_heap) {
        disp.uses_bindless_samp = true;
    }

    struct m2a_compute_buf_binding bindings[94];
    uint32_t bcount = 0u;
    for (uint32_t i = 0u; i < 31u; i++) {
        if ((_boundBufferMask & (1u << i)) == 0u) {
            continue;
        }
        struct m2a_bo *bo = NULL;
        uint64_t span = 0ULL;
        if (_inlineBOs[i]) {
            bo = _inlineBOs[i];
            span = (uint64_t)_inlineSizes[i];
            disp.uses_bindless_ubo = true;
        } else if (_boundBuffers[i]) {
            bo = [_commandBuffer bindMirroredInputBuffer:_boundBuffers[i]
                                                  cmdBuf:[_commandBuffer coreCmdBuf]];
            span = 0ULL;
            if (bo) {
                disp.uses_bindless_ibo = true;
                if ([_boundBuffers[i] isMirrored]) {
                    [_commandBuffer trackMirroredReadbackBuffer:_boundBuffers[i]];
                } else if (m2a_bo_needs_host_dcache_sync(bo)) {
                    [_commandBuffer trackHostImportBO:bo isWrite:YES];
                }
            }
        }
        if (bo && _boundBufferOffsets[i] <= bo->logical_size && bcount + 2u <= 94u) {
            bindings[bcount].set = 0u;
            bindings[bcount].slot = M2A_STAGE_BUF_UBO_BASE_VS + i;
            bindings[bcount].kind = M2A_BINDLESS_BUF_UBO;
            bindings[bcount].bo = bo;
            bindings[bcount].offset = (uint64_t)_boundBufferOffsets[i];
            bindings[bcount].size_bytes = span;
            bindings[bcount].elem_bytes = 4u;
            bcount++;

            bindings[bcount].set = 0u;
            bindings[bcount].slot = M2A_STAGE_BUF_IBO_BASE_VS + i;
            bindings[bcount].kind = M2A_BINDLESS_BUF_IBO_RW;
            bindings[bcount].bo = bo;
            bindings[bcount].offset = (uint64_t)_boundBufferOffsets[i];
            bindings[bcount].size_bytes = span;
            bindings[bcount].elem_bytes = 4u;
            bcount++;
        }
    }
    /* Stage textures (Set 1) BEFORE storage-image bindings so read-only unaligned
     * IOSurface inputs upload before any writable storage-image tracking. */
    uint32_t cTexMask = 0u;
    for (uint32_t i = 0u; i < 32u; i++) {
        if (_boundTextures[i]) {
            cTexMask |= (1u << i);
        }
    }
    int32_t cNullTex = [_pipeline nullTexIdx];
    uint32_t cNumTex = [_pipeline numTextures];
    if (cTexMask != 0u || cNumTex > 0u || [_pipeline usesBindlessTex] || cNullTex >= 0) {
        uint32_t maxSlot = 31u;
        struct m2a_bo *nullTexBO = NULL;
        uint32_t nullConst[16];
        memset(nullConst, 0, sizeof(nullConst));
        BOOL hasNull = m2a_plugin_ensure_null_tex(st, &nullTexBO, nullConst);
        uint64_t tblBytes = (uint64_t)(maxSlot + 1u) * 64ULL;
        struct m2a_cmdbuf *coreCB = [_commandBuffer coreCmdBuf];
        struct m2a_bo *tblBO = NULL;
        uint64_t tblOff = 0ULL;
        uint8_t *map = NULL;
        BOOL fromSlab = NO;
        m2a_status_t allocSt = M2A_OK;
        if (m2a_alloc_transient_or_bo(coreCB, st->core_dev, tblBytes,
                                      M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                      &tblBO, &tblOff, (void **)&map, &fromSlab, &allocSt)) {
            BOOL checkShadowTex = (m2a_is_backboardd() ||
                                   atomic_load_explicit(&st->bb_shadow_count, memory_order_acquire) > 0u);
            for (uint32_t s = 0u; s <= maxSlot; s++) {
                uint32_t desc[16];
                M2ATexture *ct = _boundTextures[s];
                struct m2a_bo *shBO = NULL;
                uint32_t shConst[16];
                if (ct && checkShadowTex &&
                    m2a_bb_shadow_lookup_tex(st, ct, &shBO, NULL, shConst)) {
                    (void)m2a_cmdbuf_attach_bo(coreCB, shBO);
                    memcpy(map + (size_t)s * 64u, shConst, sizeof(shConst));
                } else if (ct && [ct packHwTexConst64:desc]) {
                    struct m2a_bo *tbo = [ct coreBO];
                    if (m2a_bo_needs_host_dcache_sync(tbo)) {
                        [_commandBuffer trackHostImportBO:tbo isWrite:NO];
                    }
                    [_commandBuffer trackUnalignedIOSurfaceTexture:_boundTextures[s] isWrite:NO];
                    memcpy(map + (size_t)s * 64u, desc, sizeof(desc));
                } else if (hasNull) {
                    memcpy(map + (size_t)s * 64u, nullConst, sizeof(nullConst));
                } else {
                    memset(map + (size_t)s * 64u, 0, 64u);
                }
            }
            if (hasNull && nullTexBO) {
                (void)m2a_cmdbuf_attach_bo(coreCB, nullTexBO);
            }
            if (!fromSlab) {
                m2a_bo_sync_cache(tblBO, 0ULL, tblBytes, M2A_CACHE_CLEAN);
                (void)m2a_cmdbuf_attach_bo(coreCB, tblBO);
                m2a_bo_release(tblBO);
            }
            disp.set_iova_override[M2A_PLUGIN_SET_STAGE_TEX] = tblBO->iova + tblOff;
        } else {
            if (dpBO && !dpFromSlab) {
                m2a_bo_release(dpBO);
            }
            m2a_note_transient_oom(_device, st->core_dev, tblBytes, allocSt);
            _encodingFailed = YES;
            return;
        }
    }

    uint32_t cImgMask = 0u;
    if ([_pipeline numImages] > 0u) {
        BOOL isBBImg = m2a_is_backboardd();
        for (uint32_t s = 0u; s < 32u && bcount < 94u; s++) {
            uint32_t desc[16];
            if (_boundTextures[s] && [_boundTextures[s] coreBO] &&
                [_boundTextures[s] packHwStorageConst64:desc]) {
                if ((isBBImg || atomic_load_explicit(&st->bb_shadow_count, memory_order_acquire) > 0u) &&
                    _boundTextures[s]->_iosurface != NULL) {
                    [_commandBuffer resolveBbDirtyShadowsBeforeCommit];
                    m2a_bb_shadow_invalidate_sid(st, (uint32_t)IOSurfaceGetID(_boundTextures[s]->_iosurface));
                }
                memset(&bindings[bcount], 0, sizeof(bindings[bcount]));
                bindings[bcount].set = 0u;
                bindings[bcount].slot = M2A_STAGE_BUF_IMG_BASE_VS + s;
                bindings[bcount].kind = M2A_BINDLESS_BUF_RAW_64B;
                bindings[bcount].bo = [_boundTextures[s] coreBO];
                m2a_plugin_note_gpu_write_bo(_device, bindings[bcount].bo);
                if (m2a_bo_needs_host_dcache_sync(bindings[bcount].bo)) {
                    [_commandBuffer trackHostImportBO:bindings[bcount].bo isWrite:YES];
                }
                if ([_boundTextures[s] usage] == 0u ||
                    (([_boundTextures[s] usage] & MTLTextureUsageShaderWrite) != 0u)) {
                    [_commandBuffer trackUnalignedIOSurfaceTexture:_boundTextures[s] isWrite:YES];
                }
                memcpy(bindings[bcount].raw_desc, desc, sizeof(desc));
                bcount++;
                cImgMask |= (1u << s);
            }
        }
        if (cImgMask != 0u) {
            disp.uses_bindless_ibo = true;
            m2a_plugin_diag_hit(_device, M2A_DIAG_CS_STORAGE_IMAGE,
                                "CS_STORAGE_IMAGE",
                                (uint64_t)[_pipeline numImages],
                                (uint64_t)cImgMask);
        }
    }
#ifdef __APPLE__
    {
        const char *pn = getprogname();
        if (pn && strcmp(pn, "iconservicesagent") == 0) {
            static atomic_uint s_icon_cs_large = 0u;
            static atomic_uint s_icon_cs_small = 0u;
            M2ATexture *t0 = _boundTextures[0], *t1 = _boundTextures[1], *t2 = _boundTextures[2];
            bool isSmall = (t0 != nil && [t0 width] <= 200u);
            uint32_t idx = isSmall
                ? atomic_fetch_add_explicit(&s_icon_cs_small, 1u, memory_order_relaxed)
                : atomic_fetch_add_explicit(&s_icon_cs_large, 1u, memory_order_relaxed);
            bool wantLog = isSmall ? (idx < 4u) : (idx < 2u);
            if (wantLog) {
                char tag = isSmall ? 'S' : 'L';
                M2AFunction *fnObj = [_pipeline computeFunction];
                const char *fnName = (fnObj && [fnObj name]) ? [[fnObj name] UTF8String] : "-";
                uint32_t in_nz = 0u, in_tot = 0u, in_px0 = 0u, in_pxm = 0u;
                if (t1 != nil) {
                    struct m2a_bo *ibo = [t1 coreBO];
                    if (ibo && ibo->alloc_size > 0ULL) {
                        m2a_bo_sync_cache(ibo, 0ULL, ibo->alloc_size, M2A_CACHE_INVALIDATE);
                        m2a_scan_bo_dwords(ibo, ibo->alloc_size, &in_nz, &in_tot, &in_px0, &in_pxm);
                    }
                }
                char ilog[118];
                snprintf(ilog, sizeof(ilog),
                         "M2A_ICON_CS_%c#%u fn=%.16s g=%ux%ux%u l=%ux%ux%u dp=%u/%u m=0x%x",
                         tag, idx, fnName ? fnName : "-",
                         disp.workgroups[0], disp.workgroups[1], disp.workgroups[2],
                         disp.local_size[0], disp.local_size[1], disp.local_size[2],
                         disp.has_driver_params_ubo ? 1u : 0u,
                         disp.driver_params_dword_count, cImgMask);
                m2a_plugin_send_log_note_async(_device, ilog);
                if (t0 || t1) {
                    char tlog[118];
                    snprintf(tlog, sizeof(tlog),
                             "M2A_ICON_T_%c#%u s0=%ux%u:%u:%u:%u s1=%ux%u:%u:%u in=%u/%u:0x%x",
                             tag, idx,
                             t0 ? (unsigned)[t0 width] : 0u, t0 ? (unsigned)[t0 height] : 0u,
                             t0 ? (unsigned)[t0 bufferBytesPerRow] : 0u,
                             (t0 && t0->_unalignedIosShadow) ? 1u : 0u,
                             t0 ? (unsigned)[t0 pixelFormat] : 0u,
                             t1 ? (unsigned)[t1 width] : 0u, t1 ? (unsigned)[t1 height] : 0u,
                             (t1 && t1->_unalignedIosShadow) ? 1u : 0u,
                             t1 ? (unsigned)[t1 pixelFormat] : 0u,
                             in_nz, in_tot, in_px0);
                    m2a_plugin_send_log_note_async(_device, tlog);
                }
                if (t2) {
                    char tlog2[118];
                    snprintf(tlog2, sizeof(tlog2),
                             "M2A_ICON_T2_%c#%u s2=%ux%u:%u:%u:%u:%u",
                             tag, idx,
                             (unsigned)[t2 width], (unsigned)[t2 height],
                             (unsigned)[t2 bufferBytesPerRow],
                             t2->_unalignedIosShadow ? 1u : 0u,
                             [t2 hwLayout] ? (unsigned)[t2 hwLayout]->tile_mode : 9u,
                             (unsigned)[t2 pixelFormat]);
                    m2a_plugin_send_log_note_async(_device, tlog2);
                }
                if (t0 != nil && _commandBuffer) {
                    M2ATexture *outTex = t0;
                    id<MTLDevice> outDev = _device;
                    [_commandBuffer addCompletedHandler:^(id<MTLCommandBuffer> cb) {
                        (void)cb;
                        struct m2a_bo *obo = [outTex coreBO];
                        if (!obo || obo->alloc_size == 0ULL) {
                            return;
                        }
                        m2a_bo_sync_cache(obo, 0ULL, obo->alloc_size, M2A_CACHE_INVALIDATE);
                        uint32_t nz = 0u, tot = 0u, px0 = 0u, pxm = 0u;
                        m2a_scan_bo_dwords(obo, obo->alloc_size, &nz, &tot, &px0, &pxm);
                        char olog[118];
                        snprintf(olog, sizeof(olog),
                                 "M2A_ICON_CS_OUT_%c#%u %ux%u f=%u nz=%u/%u px0=0x%x pxm=0x%x",
                                 tag, idx, (unsigned)[outTex width], (unsigned)[outTex height],
                                 (unsigned)[outTex pixelFormat], nz, tot, px0, pxm);
                        m2a_plugin_send_log_note_async(outDev, olog);
                    }];
                }
            }
        }
    }
#endif
    if (bcount > 0u) {
        disp.bindings = bindings;
        disp.binding_count = bcount;
        if (disp.num_ibo < bcount) {
            disp.num_ibo = bcount;
        }
    }
    if (bcount > 0u || [_pipeline numImages] > 0u || [_pipeline usesBindlessBuf]) {
        disp.min_stage_buf_slots = M2A_STAGE_BUF_SLOT_COUNT;
    }

    uint32_t cSampMask = 0u;
    for (uint32_t i = 0u; i < 16u; i++) {
        if (_boundSamplers[i]) {
            cSampMask |= (1u << i);
        }
    }
    const struct m2a_inline_sampler *cInlineSamps = NULL;
    uint32_t cInlineCnt = [_pipeline inlineSamplers:&cInlineSamps];
    if (cSampMask != 0u || cInlineCnt > 0u || [_pipeline usesBindlessSamp]) {
        uint32_t maxSlot = (cSampMask != 0u) ? (31u - (uint32_t)__builtin_clz(cSampMask)) : 0u;
        for (uint32_t k = 0u; k < cInlineCnt; k++) {
            if (cInlineSamps[k].slot > maxSlot) {
                maxSlot = cInlineSamps[k].slot;
            }
        }
        if (maxSlot < 15u) {
            maxSlot = 15u;
        }
        if (maxSlot >= 32u) {
            maxSlot = 31u;
        }
        uint32_t defSamp[4];
        m2a_plugin_ensure_default_samp(st, defSamp);
        uint64_t tblBytes = (uint64_t)(maxSlot + 1u) * 16ULL;
        if (tblBytes < 64ULL) {
            tblBytes = 64ULL;
        }
        struct m2a_cmdbuf *coreCB = [_commandBuffer coreCmdBuf];
        struct m2a_bo *tblBO = NULL;
        uint64_t tblOff = 0ULL;
        uint8_t *map = NULL;
        BOOL fromSlab = NO;
        m2a_status_t allocSt = M2A_OK;
        if (m2a_alloc_transient_or_bo(coreCB, st->core_dev, tblBytes,
                                      M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                      &tblBO, &tblOff, (void **)&map, &fromSlab, &allocSt)) {
            memset(map, 0, (size_t)tblBytes);
            for (uint32_t s = 0u; s <= maxSlot; s++) {
                uint32_t desc[4];
                if (s < 16u && _boundSamplers[s]) {
                    [_boundSamplers[s] packHwSamp16:desc];
                    memcpy(map + (size_t)s * 16u, desc, sizeof(desc));
                } else {
                    memcpy(map + (size_t)s * 16u, defSamp, sizeof(defSamp));
                }
            }
#ifdef M2A_ENABLE_COMPILER
            for (uint32_t k = 0u; k < cInlineCnt; k++) {
                if (cInlineSamps[k].slot <= maxSlot) {
                    uint32_t desc[4];
                    m2a_plugin_pack_inline_sampler(st ? st->core_dev : NULL, &cInlineSamps[k], desc);
                    memcpy(map + (size_t)cInlineSamps[k].slot * 16u, desc, sizeof(desc));
                }
            }
#endif
            if (!fromSlab) {
                m2a_bo_sync_cache(tblBO, 0ULL, tblBytes, M2A_CACHE_CLEAN);
                (void)m2a_cmdbuf_attach_bo(coreCB, tblBO);
                m2a_bo_release(tblBO);
            }
            disp.set_iova_override[M2A_PLUGIN_SET_STAGE_SAMP] = tblBO->iova + tblOff;
        } else {
            if (dpBO && !dpFromSlab) {
                m2a_bo_release(dpBO);
            }
            m2a_note_transient_oom(_device, st->core_dev, tblBytes, allocSt);
            _encodingFailed = YES;
            return;
        }
    }

    a7xx_prof_emit_cb_start([_commandBuffer coreCmdBuf]);
    a7xx_hw_emit_compute([_commandBuffer coreCmdBuf], &disp);
    if (dpBO && !dpFromSlab) {
        m2a_bo_release(dpBO);
    }
    a7xx_cb_ensure_end_flush([_commandBuffer coreCmdBuf]);
    [_commandBuffer markHasGpuWork];
}

- (void)dispatchThreadgroups:(MTLSize)threadgroupsPerGrid
       threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    [self _dispatchWorkgroups:threadgroupsPerGrid threadsPerThreadgroup:threadsPerThreadgroup];
}

- (void)dispatchThreads:(MTLSize)threadsPerGrid
  threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    NSUInteger lx = threadsPerThreadgroup.width > 0u ? threadsPerThreadgroup.width : 1u;
    NSUInteger ly = threadsPerThreadgroup.height > 0u ? threadsPerThreadgroup.height : 1u;
    NSUInteger lz = threadsPerThreadgroup.depth > 0u ? threadsPerThreadgroup.depth : 1u;
    MTLSize wgs = {
        (threadsPerGrid.width + lx - 1u) / lx,
        (threadsPerGrid.height + ly - 1u) / ly,
        (threadsPerGrid.depth + lz - 1u) / lz,
    };
    [self _dispatchWorkgroups:wgs threadsPerThreadgroup:threadsPerThreadgroup];
}

- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer
                          indirectBufferOffset:(NSUInteger)indirectBufferOffset
                         threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    (void)indirectBufferOffset;
    [self useResource:indirectBuffer usage:1u];
    MTLSize oneWg = { 1u, 1u, 1u };
    [self _dispatchWorkgroups:oneWg threadsPerThreadgroup:threadsPerThreadgroup];
}

- (void)updateFence:(id<MTLFence>)fence {
    [_commandBuffer retainResourceForLifetime:fence];
}

- (void)waitForFence:(id<MTLFence>)fence {
    [_commandBuffer retainResourceForLifetime:fence];
}

- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height {
    (void)width;
    (void)height;
}

- (void)setStageInRegion:(MTLRegion)region {
    (void)region;
}

- (void)setStageInRegionWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer
                      indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    (void)indirectBufferOffset;
    [self useResource:indirectBuffer usage:1u];
}

- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer
                      withRange:(NSRange)executionRange {
    (void)indirectCommandBuffer;
    (void)executionRange;
}

- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandbuffer
                 indirectBuffer:(id<MTLBuffer>)indirectRangeBuffer
           indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    (void)indirectCommandbuffer;
    (void)indirectBufferOffset;
    [self useResource:indirectRangeBuffer usage:1u];
}

- (void)memoryBarrierWithScope:(MTLBarrierScope)scope {
    (void)scope;
}

- (void)memoryBarrierWithResources:(const id<MTLResource> *)resources count:(NSUInteger)count {
    (void)resources;
    (void)count;
}

- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier {
    (void)sampleBuffer;
    (void)sampleIndex;
    (void)barrier;
}

@end

static enum a7xx_load_op m2a_a7xx_load_from_mtl(NSUInteger action) {
    switch (action) {
    case MTLLoadActionLoad:
        return A7XX_LOAD_LOAD;
    case MTLLoadActionClear:
        return A7XX_LOAD_CLEAR;
    default:
        return A7XX_LOAD_DONT_CARE;
    }
}

static enum a7xx_store_op m2a_a7xx_store_from_mtl(NSUInteger action) {
    switch (action) {
    case MTLStoreActionStore:
    case MTLStoreActionStoreAndMultisampleResolve:
        return A7XX_STORE_STORE;
    default:
        return A7XX_STORE_DONT_CARE;
    }
}

static void m2a_fill_color_resolve(struct a7xx_color_attachment *dstCa,
                                   M2ATexture *rtex,
                                   uint32_t level,
                                   uint32_t slice) {
    if (!dstCa || !rtex) {
        return;
    }
    dstCa->resolve_bo = [rtex coreBO];
    dstCa->resolve_offset = (uint64_t)[rtex bufferOffset];
    dstCa->resolve_layout = [rtex hwLayout];
    dstCa->resolve_format = [rtex hwPixelFormat];
    dstCa->resolve_pitch = (uint32_t)[rtex bufferBytesPerRow];
    dstCa->resolve_mip_level = level;
    dstCa->resolve_array_layer = slice;
}

static void m2a_clear_color_resolve(struct a7xx_color_attachment *dstCa) {
    if (!dstCa) {
        return;
    }
    dstCa->resolve_bo = NULL;
    dstCa->resolve_offset = 0ULL;
    dstCa->resolve_layout = NULL;
    dstCa->resolve_format = M2A_FMT_NONE;
    dstCa->resolve_pitch = 0u;
    dstCa->resolve_mip_level = 0u;
    dstCa->resolve_array_layer = 0u;
}

static void m2a_redirect_color_to_resolve(struct a7xx_color_attachment *dstCa,
                                        M2ATexture *rtex,
                                        uint32_t level,
                                        uint32_t slice) {
    if (!dstCa || !rtex) {
        return;
    }
    dstCa->bo = [rtex coreBO];
    dstCa->offset = (uint64_t)[rtex bufferOffset];
    dstCa->layout = [rtex hwLayout];
    dstCa->format = [rtex hwPixelFormat];
    dstCa->pitch = (uint32_t)[rtex bufferBytesPerRow];
    dstCa->mip_level = level;
    dstCa->array_layer = slice;
    dstCa->store_op = A7XX_STORE_STORE;
    dstCa->samples = 1u;
    dstCa->memoryless = false;
    m2a_clear_color_resolve(dstCa);
}

static void m2a_attach_redirect_color0_shadow(M2ACommandBuffer *commandBuffer,
                                              struct m2a_cmdbuf *coreCB,
                                              struct m2a_plugin_device_state *st,
                                              BOOL isBB,
                                              M2ATexture *rtex,
                                              struct a7xx_color_attachment *dstCa,
                                              struct m2a_bo **outShadowBO,
                                              struct a7xx_tex_layout *outShadowLayout,
                                              BOOL *outHasShadow,
                                              uint32_t *outShadowSid,
                                              BOOL *outShadowStore) {
    if (isBB || !commandBuffer || !coreCB || !st || !st->core_dev || !rtex || !dstCa ||
        !outHasShadow || *outHasShadow || !m2a_bb_tex_shadow_eligible(rtex)) {
        return;
    }
    struct m2a_bo *shBO = NULL;
    struct a7xx_tex_layout shLayout;
    BOOL needSyncIn = NO;
    uint32_t shSid = 0u;
    if (!m2a_bb_shadow_prepare_rt(st, rtex, isBB, &shBO, &shLayout, &needSyncIn, &shSid) ||
        !shBO) {
        return;
    }
    (void)needSyncIn;
    *outShadowBO = shBO;
    *outShadowLayout = shLayout;
    *outHasShadow = YES;
    dstCa->bo = shBO;
    dstCa->offset = 0ULL;
    dstCa->layout = outShadowLayout;
    dstCa->format = rtex->_hwFormat;
    dstCa->pitch = shLayout.pitch0;
    (void)m2a_cmdbuf_attach_bo(coreCB, shBO);
    if (dstCa->store_op == A7XX_STORE_STORE) {
        *outShadowSid = shSid;
        *outShadowStore = YES;
        [commandBuffer markBbShadowDirtySid:shSid
                                   shadowBO:shBO
                               shadowLayout:outShadowLayout
                                  linearTex:rtex];
        [commandBuffer expandBbShadowDirtySid:shSid
                                           x0:0u
                                           y0:0u
                                           x1:(uint32_t)rtex->_width
                                           y1:(uint32_t)rtex->_height];
    }
}

@implementation M2ARenderCommandEncoder

- (void)_syncDepthStencilStoreOp {
    _passDesc.ds.separate_ds_store_ops = true;
    _passDesc.ds.depth_store_op = _hasDepthAttachment ? _depthStoreOp : A7XX_STORE_DONT_CARE;
    _passDesc.ds.stencil_store_op = _hasStencilAttachment ? _stencilStoreOp : A7XX_STORE_DONT_CARE;
    if ((_hasDepthAttachment && _depthStoreOp == A7XX_STORE_STORE) ||
        (_hasStencilAttachment && _stencilStoreOp == A7XX_STORE_STORE)) {
        _passDesc.ds.store_op = A7XX_STORE_STORE;
    } else {
        _passDesc.ds.store_op = A7XX_STORE_DONT_CARE;
    }
}

- (BOOL)_deviceSupportsFramebufferRead {
    if (_device && [_device respondsToSelector:@selector(isFramebufferReadSupported)]) {
        return [(M2ADeviceMethods *)_device isFramebufferReadSupported];
    }
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
    const struct m2a_gpu_caps *caps =
        (st && st->core_dev) ? m2a_device_caps(st->core_dev) : NULL;
    return (!caps || caps->gmem_bytes > 0u) ? YES : NO;
}

static void m2a_pre_begin_consume_read_bo(struct m2a_flush_state *fst,
                                          const struct m2a_bo *bo,
                                          uint32_t inval_bits,
                                          bool add_wait_mem,
                                          uint32_t *hoisted_cnt) {
    if (!fst || !bo || fst->hazard_write_union == 0u) {
        return;
    }
    uint32_t haz = m2a_flush_consume_read(fst, bo, inval_bits);
    if (haz == M2A_FLUSH_NONE) {
        return;
    }
    if (add_wait_mem) {
        fst->pending_flush_bits |= M2A_WAIT_MEM_WRITES;
        haz |= M2A_WAIT_MEM_WRITES;
    }
    if ((haz & (M2A_FLUSH_BLIT_CACHE | M2A_WAIT_MEM_WRITES)) != 0u) {
        fst->pending_flush_bits |= M2A_WAIT_FOR_IDLE;
    }
    if (hoisted_cnt) {
        (*hoisted_cnt)++;
    }
}

- (BOOL)_ensureHwEncoderStarted {
    if (_ended || _passDesc.width == 0u || _passDesc.height == 0u) {
        return NO;
    }
    if (_hwEnc) {
        return _hwEnc->active ? YES : NO;
    }
    struct m2a_cmdbuf *coreCB = _coreCB ? _coreCB : [_commandBuffer coreCmdBuf];
    if (!coreCB) {
        return NO;
    }
    struct m2a_plugin_device_state *st =
        _devState ? _devState : m2a_plugin_device_state_for(_device);
    if (_passDesc.uses_fb_fetch && ![self _deviceSupportsFramebufferRead]) {
        _passDesc.uses_fb_fetch = false;
    }
    if (_passDesc.mode_pref == A7XX_RP_MODE_AUTO) {
        bool mustGmemHw = false;
        for (uint32_t i = 0u; i < _passDesc.color_count; i++) {
            const struct a7xx_color_attachment *c = &_passDesc.colors[i];
            if (!c->bo && !c->memoryless) {
                continue;
            }
            uint32_t s = c->samples > 0u ? c->samples
                                         : ((c->layout && c->layout->samples > 0u) ? c->layout->samples : 1u);
            if (c->memoryless || c->resolve_bo != NULL || s > 1u) {
                mustGmemHw = true;
                break;
            }
        }
        if (!mustGmemHw && _passDesc.has_ds) {
            uint32_t dsS = _passDesc.ds.samples > 0u
                               ? _passDesc.ds.samples
                               : ((_passDesc.ds.layout && _passDesc.ds.layout->samples > 0u)
                                      ? _passDesc.ds.layout->samples : 1u);
            if (_passDesc.ds.memoryless || dsS > 1u) {
                mustGmemHw = true;
            }
        }
        bool mustForceGmem = mustGmemHw || _passDesc.uses_fb_fetch;

        bool unbouncedOdd = false;
        uint32_t ax = (_passDesc.width + 15u) & ~15u;
        uint32_t ay = (_passDesc.height + 3u) & ~3u;
        for (uint32_t i = 0u; i < _passDesc.color_count; i++) {
            struct a7xx_color_attachment *c = &_passDesc.colors[i];
            if (!c->bo && !c->memoryless) {
                continue;
            }
            bool isLin = (c->layout == NULL) ||
                         (a7xx_tex_mip_tile_mode(c->layout, c->mip_level) == A7XX_TILE_LINEAR);
            if (!c->memoryless && c->bo && isLin &&
                (c->store_op == A7XX_STORE_STORE || c->load_op == A7XX_LOAD_LOAD)) {
                enum a7xx_pixel_format cfmt = (c->format != M2A_FMT_NONE)
                                                  ? c->format
                                                  : (c->layout ? c->layout->format : M2A_FMT_NONE);
                const struct a7xx_format_hw_info *fi = a7xx_get_format_info(cfmt);
                uint32_t cpp = (fi && fi->cpp > 0u) ? fi->cpp : 4u;
                uint64_t pitch = (uint64_t)(c->layout ? a7xx_tex_mip_pitch(c->layout, c->mip_level)
                                                      : c->pitch);
                uint64_t sliceOff = c->layout
                                        ? a7xx_tex_surface_offset(c->layout, c->mip_level, c->array_layer)
                                        : 0ULL;
                uint64_t minRow = (uint64_t)ax * (uint64_t)cpp;
                if (pitch == 0ULL) {
                    pitch = minRow;
                }
                uint64_t rowSpan = (pitch > minRow) ? pitch : minRow;
                uint64_t endBytes = c->offset + sliceOff + (uint64_t)(ay - 1u) * pitch + rowSpan;
                bool isStore = (c->store_op == A7XX_STORE_STORE);
                bool pitchWrap = isStore && (pitch < minRow);
                bool mipYOverlap = isStore && (c->layout != NULL) &&
                                   ((_passDesc.height & 3u) != 0u) &&
                                   ((c->mip_level + 1u) < c->layout->mip_levels);
                bool oobEnd = (c->bo->alloc_size > 0ULL) &&
                              (endBytes < c->offset + sliceOff || endBytes > c->bo->alloc_size);
                if (oobEnd || pitchWrap || mipYOverlap) {
                    bool bounced = false;
                    if (mustGmemHw && st && st->core_dev) {
                        _pendingOobMask |= (uint8_t)(1u << i);
                        _pendingOobReason |= (uint8_t)((oobEnd ? 1u : 0u) |
                                                       (pitchWrap ? 2u : 0u) |
                                                       (mipYOverlap ? 4u : 0u) |
                                                       (((_colorIosMask & (1u << i)) != 0u) ? 8u : 0u) |
                                                       (_passDesc.uses_fb_fetch ? 16u : 0u) |
                                                       (mustGmemHw ? 32u : 0u));
                        bounced = true;
                    }
                    if (!bounced) {
                        unbouncedOdd = true;
                    }
                }
            }
            if (c->resolve_bo && c->resolve_bo->alloc_size > 0ULL) {
                bool rLin = (c->resolve_layout == NULL) ||
                            (a7xx_tex_mip_tile_mode(c->resolve_layout, c->resolve_mip_level) == A7XX_TILE_LINEAR);
                if (rLin) {
                    enum a7xx_pixel_format rfmt = c->resolve_format != M2A_FMT_NONE
                                                      ? c->resolve_format
                                                      : (c->resolve_layout ? c->resolve_layout->format : c->format);
                    const struct a7xx_format_hw_info *rfi = a7xx_get_format_info(rfmt);
                    uint32_t rcpp = (rfi && rfi->cpp > 0u) ? rfi->cpp : 4u;
                    uint64_t rpitch = (uint64_t)(c->resolve_layout
                                                     ? a7xx_tex_mip_pitch(c->resolve_layout, c->resolve_mip_level)
                                                     : c->resolve_pitch);
                    uint64_t rslice = c->resolve_layout
                                          ? a7xx_tex_surface_offset(c->resolve_layout,
                                                                    c->resolve_mip_level,
                                                                    c->resolve_array_layer)
                                          : 0ULL;
                    uint64_t rmin = (uint64_t)ax * (uint64_t)rcpp;
                    if (rpitch == 0ULL) rpitch = rmin;
                    uint64_t rspan = (rpitch > rmin) ? rpitch : rmin;
                    uint64_t rend = c->resolve_offset + rslice + (uint64_t)(ay - 1u) * rpitch + rspan;
                    if (rpitch < rmin || rend > c->resolve_bo->alloc_size) {
                        unbouncedOdd = true;
                    }
                }
            }
        }
        if (_passDesc.has_ds && !_passDesc.ds.memoryless && _passDesc.ds.bo &&
            _passDesc.ds.bo->alloc_size > 0ULL) {
            bool dsStore = (_passDesc.ds.depth_store_op == A7XX_STORE_STORE ||
                            _passDesc.ds.stencil_store_op == A7XX_STORE_STORE ||
                            (!_passDesc.ds.separate_ds_store_ops && _passDesc.ds.store_op == A7XX_STORE_STORE));
            bool dsLoad = (_passDesc.ds.depth_load_op == A7XX_LOAD_LOAD ||
                           _passDesc.ds.stencil_load_op == A7XX_LOAD_LOAD);
            bool dsLin = (_passDesc.ds.layout == NULL) ||
                         (a7xx_tex_mip_tile_mode(_passDesc.ds.layout, 0u) == A7XX_TILE_LINEAR);
            if ((dsStore || dsLoad) && dsLin) {
                enum a7xx_pixel_format dfmt = _passDesc.ds.layout
                                                  ? _passDesc.ds.layout->format
                                                  : _passDesc.ds.format;
                const struct a7xx_format_hw_info *dfi = a7xx_get_format_info(dfmt);
                uint32_t dcpp = (dfi && dfi->cpp > 0u) ? dfi->cpp : 4u;
                uint64_t dpitch = (uint64_t)(_passDesc.ds.layout
                                                 ? a7xx_tex_mip_pitch(_passDesc.ds.layout, 0u)
                                                 : _passDesc.ds.pitch);
                uint64_t dmin = (uint64_t)ax * (uint64_t)dcpp;
                if (dpitch == 0ULL) dpitch = dmin;
                uint64_t dspan = (dpitch > dmin) ? dpitch : dmin;
                uint64_t dend = _passDesc.ds.offset + (uint64_t)(ay - 1u) * dpitch + dspan;
                if ((dsStore && dpitch < dmin) || dend > _passDesc.ds.bo->alloc_size) {
                    unbouncedOdd = true;
                }
            }
        }
        if (unbouncedOdd && !mustForceGmem) {
            _passDesc.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;
        } else if (!mustForceGmem && !_passDesc.has_ds &&
                   (uint64_t)_passDesc.width * (uint64_t)_passDesc.height < 1500000ULL) {
            bool allStoreDirect = true;
            uint32_t presentCnt = 0u;
            for (uint32_t k = 0u; k < 8u; k++) {
                if (_colorResolveTextures[k] != nil) {
                    allStoreDirect = false;
                    break;
                }
            }
            if (allStoreDirect) {
                for (uint32_t i = 0u; i < _passDesc.color_count; i++) {
                    const struct a7xx_color_attachment *c = &_passDesc.colors[i];
                    if (!c->bo && !c->memoryless) {
                        continue;
                    }
                    presentCnt++;
                    if (c->memoryless || !c->bo || c->resolve_bo != NULL ||
                        c->store_op != A7XX_STORE_STORE ||
                        (!c->layout && c->load_op == A7XX_LOAD_CLEAR)) {
                        allStoreDirect = false;
                        break;
                    }
                }
            }
            if (presentCnt > 0u && allStoreDirect) {
                _passDesc.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;
            }
        }
    }
    _passDesc.auto_hw_binning =
        ((uint64_t)_passDesc.width * (uint64_t)_passDesc.height >= 1500000ULL);
    _passDesc.tracked_read_hazards =
        (![_commandBuffer usedResidencySet] && !_usedHeap) ? true : false;
    {
        struct m2a_flush_state *fst = m2a_cmdbuf_flush_state(coreCB);
        if (fst && fst->hazard_write_union != 0u) {
            uint32_t hoisted = 0u;
            uint32_t hFt = 0u, hVt = 0u, hFb = 0u, hVb = 0u, hVtx = 0u;
            BOOL isBBHaz = m2a_is_backboardd();
            BOOL checkShadowHaz = (isBBHaz || (st && atomic_load_explicit(&st->bb_shadow_count, memory_order_acquire) > 0u));
            uint32_t fm = _fsTexMask;
            while (fm != 0u) {
                uint32_t s = (uint32_t)__builtin_ctz(fm);
                fm &= (fm - 1u);
                M2ATexture *t = _fsTexs[s];
                if (t) {
                    struct m2a_bo *readBO = t->_bo;
                    if (checkShadowHaz) {
                        struct m2a_bo *shBO = NULL;
                        if (m2a_bb_shadow_lookup_tex(st, t, &shBO, NULL, NULL) && shBO) {
                            readBO = shBO;
                        }
                    }
                    m2a_pre_begin_consume_read_bo(fst, readBO, M2A_INVAL_UCHE, false, &hFt);
                }
            }
            uint32_t vm = _vsTexMask;
            while (vm != 0u) {
                uint32_t s = (uint32_t)__builtin_ctz(vm);
                vm &= (vm - 1u);
                M2ATexture *t = _vsTexs[s];
                if (t) {
                    struct m2a_bo *readBO = t->_bo;
                    if (checkShadowHaz) {
                        struct m2a_bo *shBO = NULL;
                        if (m2a_bb_shadow_lookup_tex(st, t, &shBO, NULL, NULL) && shBO) {
                            readBO = shBO;
                        }
                    }
                    m2a_pre_begin_consume_read_bo(fst, readBO, M2A_INVAL_UCHE, false, &hVt);
                }
            }
            uint32_t fb = _fsBufMask;
            while (fb != 0u) {
                uint32_t s = (uint32_t)__builtin_ctz(fb);
                fb &= (fb - 1u);
                if (s < 31u && _fsBufBOs[s]) {
                    m2a_pre_begin_consume_read_bo(fst, _fsBufBOs[s], M2A_INVAL_UCHE, false, &hFb);
                }
            }
            uint32_t vb = _vsBufMask;
            while (vb != 0u) {
                uint32_t s = (uint32_t)__builtin_ctz(vb);
                vb &= (vb - 1u);
                if (s < 31u && _vsBufBOs[s]) {
                    m2a_pre_begin_consume_read_bo(fst, _vsBufBOs[s], M2A_INVAL_UCHE, false, &hVb);
                }
            }
            uint32_t vbm = _vbMask;
            while (vbm != 0u) {
                uint32_t s = (uint32_t)__builtin_ctz(vbm);
                vbm &= (vbm - 1u);
                if (s < 31u && _vbBOs[s]) {
                    m2a_pre_begin_consume_read_bo(fst, _vbBOs[s],
                                                  M2A_FLUSH_UCHE | M2A_INVAL_UCHE | M2A_FLUSH_CCU_COLOR,
                                                  true, &hVtx);
                }
            }
            hoisted = hFt + hVt + hFb + hVb + hVtx;
            if (hoisted > 0u && _bbProf) {
                (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.hoisted_haz, hoisted, memory_order_relaxed);
                if (hFt) (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.hf_fstex, hFt, memory_order_relaxed);
                if (hVt) (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.hf_vstex, hVt, memory_order_relaxed);
                if (hFb) (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.hf_fsbuf, hFb, memory_order_relaxed);
                if (hVb) (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.hf_vsbuf, hVb, memory_order_relaxed);
                if (hVtx) (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.hf_vb, hVtx, memory_order_relaxed);
            }
        }
    }
    if (a7xx_render_pass_begin(coreCB, &_passDesc, &_hwEnc) != M2A_OK ||
        !_hwEnc) {
        return NO;
    }
    _g24Track = (m2a_is_display_swapchain_dims(_passDesc.width, _passDesc.height) && m2a_is_backboardd());
    _shHistActive = _g24Track;
    _wpTrack = (!_g24Track && (m2a_is_wallpaper() || m2a_is_backboardd()) && coreCB && m2a_cmdbuf_prof_is_enabled(coreCB));
    _wpMaxCode = 0u;
    _wpTopFn[0] = '\0';
    if (_color0IosId != 0u && m2a_is_display_swapchain_dims(_passDesc.width, _passDesc.height) &&
        m2a_is_backboardd()) {
        m2a_bb_record_sid(_color0IosId);
    }

    if (st && !atomic_load_explicit(&st->default_csos_ready, memory_order_acquire)) {
        m2a_plugin_ensure_default_csos(_device, st);
    }
    BOOL hasDefs = (st && atomic_load_explicit(&st->default_csos_ready, memory_order_acquire));
    const struct a7xx_depth_stencil_cso *ds =
        _depthStencil ? [_depthStencil hwDepthStencilCSO] : NULL;
    if (!ds && hasDefs) {
        ds = &st->default_ds_cso;
    }
    if (ds) {
        a7xx_render_bind_depth_stencil(_hwEnc, ds);
    }

    const struct a7xx_graphics_pipeline *hp = _pipeline ? [_pipeline hwPipeline] : NULL;
    const struct a7xx_blend_cso *hb = _pipeline ? [_pipeline hwBlend] : NULL;
    const struct a7xx_vertex_input_cso *hvi = _pipeline ? [_pipeline hwVertexInput] : NULL;
    if (hp) {
        a7xx_render_bind_pipeline(_hwEnc, hp);
    }
    if (!hb && hasDefs) {
        hb = &st->default_blend_cso;
    }
    if (hb) {
        a7xx_render_bind_blend(_hwEnc, hb);
    }
    if (!hvi && hasDefs) {
        hvi = &st->default_vi_cso;
    }
    if (hvi) {
        a7xx_render_bind_vertex_input(_hwEnc, hvi);
    }
    if (_blendColorSet) {
        a7xx_render_set_blend_constants(_hwEnc, _blendColor[0], _blendColor[1],
                                        _blendColor[2], _blendColor[3]);
    }
    if (_stencilRefSet) {
        a7xx_render_set_stencil_ref(_hwEnc, (uint8_t)(_stencilRefFront & 0xffu),
                                    (uint8_t)(_stencilRefBack & 0xffu));
    }

    if (_vbMask != 0u) {
        [self _syncVertexBuffersToHw];
    }

    if (st && st->tex_heap) {
        (void)m2a_cmdbuf_use_desc_heap(coreCB, st->tex_heap);
        a7xx_gfx_state_bind_bindless(&_hwEnc->gfx, M2A_PLUGIN_SET_HEAP_TEX,
                                     m2a_desc_heap_base_iova(st->tex_heap),
                                     M2A_BINDLESS_DESCRIPTOR_64B);
    }
    if (st && st->samp_heap) {
        (void)m2a_cmdbuf_use_desc_heap(coreCB, st->samp_heap);
        a7xx_gfx_state_bind_bindless(&_hwEnc->gfx, M2A_PLUGIN_SET_HEAP_SAMP,
                                     m2a_desc_heap_base_iova(st->samp_heap),
                                     M2A_BINDLESS_DESCRIPTOR_16B);
    }
    _heapsBound = YES;
    [_commandBuffer markHasGpuWork];
    return YES;
}

static struct m2a_rp_trace_state *m2a_enc_ensure_trace_state(struct m2a_rp_trace_state **slot) {
    if (!*slot) {
        *slot = (struct m2a_rp_trace_state *)calloc(1u, sizeof(**slot));
    }
    return *slot;
}

- (instancetype)initWithCommandBuffer:(M2ACommandBuffer *)commandBuffer
                           descriptor:(MTLRenderPassDescriptor *)descriptor {
    self = [super initWithCommandBuffer:commandBuffer];
    if (self) {
        for (uint32_t i = 0u; i < M2A_A7XX_MAX_MRTS; i++) {
            _colorSlotMap[i] = -1;
        }
        _depthStoreOp = A7XX_STORE_DONT_CARE;
        _stencilStoreOp = A7XX_STORE_DONT_CARE;
        _rastDesc.front_cw = true; /* Metal default frontFacingWinding is MTLWindingClockwise. */
        _rastDesc.cull_mode = A7XX_CULL_NONE;
        _rastDesc.polygon_mode = A7XX_POLY_FILL;
        _rastDesc.depth_clip_enable = true;
        _rastDesc.line_width = 1.0f;
        _rastIsDefault = YES;
        _rastDirty = YES;
        _packedTexVsMax = -1;
        _packedTexFsMax = -1;

        _vpDesc.viewport_count = 1u;
        _vpDirty = YES;

        struct m2a_plugin_device_state *st =
            (commandBuffer && commandBuffer->_devState)
                ? commandBuffer->_devState
                : m2a_plugin_device_state_for(_device);
        _devState = st;
        _coreCB = commandBuffer ? [commandBuffer coreCmdBuf] : NULL;
        _profEnc = commandBuffer ? [commandBuffer profEnc] : NO;
        _stageObjsRetainedByCB = (commandBuffer != nil && commandBuffer->_retainedReferences != NO);
        BOOL isBB = commandBuffer ? commandBuffer->_isBB : m2a_is_backboardd();
        BOOL bbProf = commandBuffer ? commandBuffer->_bbProf : (isBB && m2a_plugin_bb_prof_enabled());
        BOOL singleSample = commandBuffer ? commandBuffer->_singleSample : m2a_plugin_single_sample_enabled();
        _isBB = isBB;
        _bbProf = bbProf;
        if (st && !atomic_load_explicit(&st->default_csos_ready, memory_order_acquire)) {
            m2a_plugin_ensure_default_csos(_device, st);
        }
        _passDesc.chip = (st && st->core_dev) ? m2a_device_chip_info(st->core_dev) : NULL;
        _passDesc.mode_pref = A7XX_RP_MODE_AUTO;

        struct m2a_rp_trace_state *ts = M2A_TRACE_ENABLED()
                                            ? m2a_enc_ensure_trace_state(&_traceState)
                                            : NULL;

        uint32_t rtW = 0u;
        uint32_t rtH = 0u;
        if (descriptor) {
            if (descriptor.renderTargetWidth > 0u) {
                rtW = (uint32_t)descriptor.renderTargetWidth;
            }
            if (descriptor.renderTargetHeight > 0u) {
                rtH = (uint32_t)descriptor.renderTargetHeight;
            }
            MTLRenderPassColorAttachmentDescriptorArray *colorArr = descriptor.colorAttachments;
            if (colorArr) {
                BOOL hasFastCaLookup = m2a_ca_arr_has_fast_lookup(colorArr);
                uint32_t maxColorCount = 0u;
                uint32_t colorMask = 0u;
                for (uint32_t i = 0u; i < M2A_A7XX_MAX_MRTS; i++) {
                    MTLRenderPassColorAttachmentDescriptor *ca =
                        hasFastCaLookup ? [colorArr _descriptorAtIndex:i]
                                        : [colorArr objectAtIndexedSubscript:i];
                    id caTex = ca ? ca.texture : nil;
                    if (!caTex || !m2a_is_m2a_tex(caTex)) {
                        continue;
                    }
                    M2ATexture *tex = (M2ATexture *)caTex;
                    if (tex->_backingBuffer) {
                        (void)[tex->_backingBuffer maybePromoteToHostImportForCmdBuf:_coreCB];
                        [tex rebindBackingBufferBO:[tex->_backingBuffer coreBO] cmdBuf:_coreCB];
                    }
                    if (tex->_iosurface != NULL) {
                        _colorIosMask |= (uint8_t)(1u << i);
                        if (!isBB) {
                            [commandBuffer markWroteCrossProcIOSurface];
                        }
                        if (i == 0u && isBB) {
                            uint32_t sid = (uint32_t)IOSurfaceGetID(tex->_iosurface);
                            _color0IosId = (sid != 0u) ? sid : 0xffffu;
                        }
                    }
                    if (rtW == 0u) {
                        rtW = (uint32_t)tex->_width;
                    }
                    if (rtH == 0u) {
                        rtH = (uint32_t)tex->_height;
                    }
                    MTLStorageMode texStorageMode =
                        (MTLStorageMode)((tex->_options & MTLResourceStorageModeMask) >>
                                         MTLResourceStorageModeShift);
                    BOOL isMemless = (texStorageMode == MTLStorageModeMemoryless);
                    const struct a7xx_tex_layout *texLayout =
                        tex->_hasHwLayout ? &tex->_hwLayout : NULL;
                    struct a7xx_color_attachment *dstCa = &_passDesc.colors[i];
                    MTLLoadAction caLoad = ca.loadAction;
                    MTLStoreAction caStore = ca.storeAction;
                    dstCa->bo = isMemless ? NULL : tex->_bo;
                    dstCa->offset = (uint64_t)tex->_bufferOffset;
                    dstCa->layout = texLayout;
                    dstCa->format = tex->_hwFormat;
                    dstCa->pitch = (uint32_t)tex->_bufferBytesPerRow;
                    dstCa->mip_level = (uint32_t)ca.level + (uint32_t)tex->_parentRelativeLevel;
                    dstCa->array_layer = (uint32_t)ca.slice + (uint32_t)tex->_parentRelativeSlice;
                    dstCa->load_op = m2a_a7xx_load_from_mtl(caLoad);
                    dstCa->store_op = m2a_a7xx_store_from_mtl(caStore);
                    if (dstCa->load_op == A7XX_LOAD_CLEAR) {
                        MTLClearColor cc = ca.clearColor;
                        dstCa->clear_color[0] = (float)cc.red;
                        dstCa->clear_color[1] = (float)cc.green;
                        dstCa->clear_color[2] = (float)cc.blue;
                        dstCa->clear_color[3] = (float)cc.alpha;
                    }
                    dstCa->samples = (tex->_sampleCount > 0u) ? (uint32_t)tex->_sampleCount : 1u;
                    dstCa->memoryless = isMemless ? true : false;
                    id caRes = ca.resolveTexture;
                    if (i == 0u && !isMemless && caRes == nil &&
                        st && st->core_dev && _coreCB &&
                        m2a_bb_tex_shadow_eligible(tex)) {
                        struct m2a_bo *shBO = NULL;
                        struct a7xx_tex_layout shLayout;
                        BOOL needSyncIn = NO;
                        uint32_t shSid = 0u;
                        if (m2a_bb_shadow_prepare_rt(st, tex, isBB, &shBO, &shLayout, &needSyncIn, &shSid) &&
                            shBO) {
                            _color0ShadowBO = shBO;
                            _color0ShadowLayout = shLayout;
                            _hasColor0Shadow = YES;
                            if (needSyncIn && dstCa->load_op == A7XX_LOAD_LOAD) {
                                struct m2a_blit_op syncOp;
                                memset(&syncOp, 0, sizeof(syncOp));
                                syncOp.kind = A7XX_BLIT_COPY_TEX;
                                syncOp.chip = m2a_device_chip_info(st->core_dev);
                                syncOp.src_bo = tex->_bo;
                                syncOp.src_offset = (uint64_t)tex->_bufferOffset;
                                syncOp.src_layout = &tex->_hwLayout;
                                uint32_t syncFmt = m2a_bb_shadow_base_fmt(tex->_hwFormat);
                                if (syncFmt == 0u) {
                                    syncFmt = M2A_FMT_BGRA8_UNORM;
                                }
                                syncOp.src_format = syncFmt;
                                syncOp.src_pitch = (uint32_t)tex->_hwLayout.pitch0;
                                syncOp.dst_bo = _color0ShadowBO;
                                syncOp.dst_offset = 0ULL;
                                syncOp.dst_layout = &_color0ShadowLayout;
                                syncOp.dst_format = syncFmt;
                                syncOp.dst_pitch = _color0ShadowLayout.pitch0;
                                syncOp.width = (uint32_t)tex->_width;
                                syncOp.height = (uint32_t)tex->_height;
                                syncOp.flush_after = false;
                                a7xx_hw_emit_blit(_coreCB, &syncOp);
                                [commandBuffer markHasGpuWork];
                                (void)atomic_fetch_add_explicit(&st->bb_sh_sync_in, 1u, memory_order_relaxed);
                            }
                            dstCa->bo = _color0ShadowBO;
                            dstCa->offset = 0ULL;
                            dstCa->layout = &_color0ShadowLayout;
                            dstCa->format = tex->_hwFormat;
                            dstCa->pitch = _color0ShadowLayout.pitch0;
                            (void)m2a_cmdbuf_attach_bo(_coreCB, _color0ShadowBO);
                            if (dstCa->store_op == A7XX_STORE_STORE) {
                                _color0ShadowSid = shSid;
                                _color0ShadowStore = YES;
                                [commandBuffer markBbShadowDirtySid:shSid
                                                           shadowBO:_color0ShadowBO
                                                       shadowLayout:&_color0ShadowLayout
                                                          linearTex:tex];
                                if (dstCa->load_op == A7XX_LOAD_CLEAR) {
                                    [commandBuffer expandBbShadowDirtySid:shSid
                                                                       x0:0u
                                                                       y0:0u
                                                                       x1:(uint32_t)tex->_width
                                                                       y1:(uint32_t)tex->_height];
                                }
                            }
                        }
                    }
                    if (caRes && m2a_is_m2a_tex(caRes)) {
                        M2ATexture *rtex = (M2ATexture *)caRes;
                        if (rtex->_backingBuffer) {
                            (void)[rtex->_backingBuffer maybePromoteToHostImportForCmdBuf:_coreCB];
                            [rtex rebindBackingBufferBO:[rtex->_backingBuffer coreBO] cmdBuf:_coreCB];
                        }
                        if (rtex->_iosurface != NULL) {
                            _colorIosMask |= (uint8_t)(1u << i);
                            if (!isBB) {
                                [commandBuffer markWroteCrossProcIOSurface];
                            }
                            if (i == 0u && _color0IosId == 0u && isBB) {
                                uint32_t rsid = (uint32_t)IOSurfaceGetID(rtex->_iosurface);
                                _color0IosId = (rsid != 0u) ? rsid : 0xffffu;
                            }
                        }
                        _colorResolveTextures[i] = [rtex retain];
                        _colorResolveMask |= (uint8_t)(1u << i);
                        _colorResolveLevels[i] =
                            (uint16_t)((uint32_t)ca.resolveLevel + (uint32_t)rtex->_parentRelativeLevel);
                        _colorResolveSlices[i] =
                            (uint16_t)((uint32_t)ca.resolveSlice + (uint32_t)rtex->_parentRelativeSlice);
                        [commandBuffer retainResourceForLifetime:rtex];
                        BOOL canRedirectResolve =
                            (caStore == MTLStoreActionMultisampleResolve) ||
                            (isMemless && caStore == MTLStoreActionUnknown);
                        if (singleSample &&
                            caLoad != MTLLoadActionLoad &&
                            canRedirectResolve &&
                            rtex->_bo != NULL) {
                            m2a_redirect_color_to_resolve(dstCa, rtex,
                                                          _colorResolveLevels[i],
                                                          _colorResolveSlices[i]);
                            _singleSampleRedirectMask |= (1u << i);
                            if (i == 0u && _colorResolveLevels[i] == 0u &&
                                _colorResolveSlices[i] == 0u) {
                                m2a_attach_redirect_color0_shadow(commandBuffer, _coreCB, st, isBB, rtex, dstCa,
                                                                  &_color0ShadowBO, &_color0ShadowLayout,
                                                                  &_hasColor0Shadow, &_color0ShadowSid,
                                                                  &_color0ShadowStore);
                            }
                        } else if (caStore == MTLStoreActionMultisampleResolve ||
                                   caStore == MTLStoreActionStoreAndMultisampleResolve) {
                            if (singleSample && tex->_bo != NULL) {
                                dstCa->store_op = A7XX_STORE_STORE;
                                dstCa->samples = 1u;
                                _colorSrcTextures[i] = [tex retain];
                                _colorSrcMask |= (uint8_t)(1u << i);
                                _colorSrcLevels[i] = (uint16_t)dstCa->mip_level;
                                _colorSrcSlices[i] = (uint16_t)dstCa->array_layer;
                                _singleSampleResolveMask |= (1u << i);
                            } else {
                                m2a_fill_color_resolve(dstCa, rtex,
                                                       _colorResolveLevels[i],
                                                       _colorResolveSlices[i]);
                                if (singleSample) {
                                    dstCa->samples = 1u;
                                }
                            }
                        }
                        if (rtex->_backingBuffer && [rtex->_backingBuffer isMirrored]) {
                            [commandBuffer trackMirroredReadbackBuffer:rtex->_backingBuffer];
                        }
                    }
                    if (tex->_backingBuffer && [tex->_backingBuffer isMirrored]) {
                        if (dstCa->load_op == A7XX_LOAD_LOAD) {
                            [commandBuffer trackMirroredBuffer:tex->_backingBuffer];
                        }
                        if (dstCa->store_op == A7XX_STORE_STORE) {
                            [commandBuffer trackMirroredReadbackBuffer:tex->_backingBuffer];
                        }
                    }
                    if (dstCa->store_op == A7XX_STORE_STORE) {
                        m2a_plugin_note_gpu_write_bo(_device, dstCa->bo);
                    }
                    if (dstCa->resolve_bo) {
                        m2a_plugin_note_gpu_write_bo(_device, dstCa->resolve_bo);
                    } else if (_colorResolveTextures[i]) {
                        m2a_plugin_note_gpu_write_bo(_device, _colorResolveTextures[i]->_bo);
                    }
                    if (m2a_bo_needs_host_dcache_sync(dstCa->bo)) {
                        [commandBuffer trackHostImportBO:dstCa->bo
                                                 isWrite:(dstCa->store_op == A7XX_STORE_STORE)];
                    }
                    if (m2a_bo_needs_host_dcache_sync(dstCa->resolve_bo)) {
                        [commandBuffer trackHostImportBO:dstCa->resolve_bo isWrite:YES];
                    } else if (_colorResolveTextures[i] &&
                               m2a_bo_needs_host_dcache_sync(_colorResolveTextures[i]->_bo)) {
                        [commandBuffer trackHostImportBO:_colorResolveTextures[i]->_bo isWrite:YES];
                    }
                    if (!isMemless) {
                        if (dstCa->load_op == A7XX_LOAD_LOAD) {
                            [commandBuffer trackUnalignedIOSurfaceTexture:tex isWrite:NO];
                        }
                        if (dstCa->store_op == A7XX_STORE_STORE) {
                            [commandBuffer trackUnalignedIOSurfaceTexture:tex isWrite:YES];
                        }
                    }
                    if (_colorResolveTextures[i]) {
                        [commandBuffer trackUnalignedIOSurfaceTexture:_colorResolveTextures[i] isWrite:YES];
                    }
                    _colorSlotMap[i] = (int8_t)i;
                    if (ts) {
                        ts->color_mips[i] = (uint32_t)tex->_mipmapLevelCount;
                        ts->color_ubwc[i] = (texLayout && texLayout->ubwc_enabled) ? 1u : 0u;
                    }
                    colorMask |= (1u << i);
                    maxColorCount = i + 1u;
                    [commandBuffer retainResourceForLifetime:tex];
                }
                _passDesc.color_count = maxColorCount;
                if ((colorMask & (colorMask + 1u)) != 0u) {
                    m2a_plugin_diag_hit(_device, M2A_DIAG_SPARSE_COLOR_ATTACH,
                                        "SPARSE_COLOR_ATTACH",
                                        (uint64_t)colorMask, (uint64_t)maxColorCount);
                }
            }
            MTLRenderPassDepthAttachmentDescriptor *da = descriptor.depthAttachment;
            id daTex = da ? da.texture : nil;
            if (daTex && m2a_is_m2a_tex(daTex)) {
                M2ATexture *dtex = (M2ATexture *)daTex;
                if (rtW == 0u) {
                    rtW = (uint32_t)dtex->_width;
                }
                if (rtH == 0u) {
                    rtH = (uint32_t)dtex->_height;
                }
                MTLStorageMode dStorageMode =
                    (MTLStorageMode)((dtex->_options & MTLResourceStorageModeMask) >>
                                     MTLResourceStorageModeShift);
                BOOL dMemless = (dStorageMode == MTLStorageModeMemoryless);
                const struct a7xx_tex_layout *dl = dtex->_hasHwLayout ? &dtex->_hwLayout : NULL;
                _hasDepthAttachment = YES;
                _passDesc.has_ds = true;
                _passDesc.ds.bo = dMemless ? NULL : dtex->_bo;
                _passDesc.ds.offset = (uint64_t)dtex->_bufferOffset;
                _passDesc.ds.layout = dl;
                _passDesc.ds.format = dtex->_hwFormat;
                _passDesc.ds.pitch = (uint32_t)dtex->_bufferBytesPerRow;
                _passDesc.ds.depth_load_op = m2a_a7xx_load_from_mtl(da.loadAction);
                _passDesc.ds.stencil_load_op = A7XX_LOAD_DONT_CARE;
                _depthStoreOp = m2a_a7xx_store_from_mtl(da.storeAction);
                [self _syncDepthStencilStoreOp];
                if (_passDesc.ds.depth_load_op == A7XX_LOAD_CLEAR) {
                    _passDesc.ds.clear_depth = (float)da.clearDepth;
                }
                _passDesc.ds.samples = (dtex->_sampleCount > 0u) ? (uint32_t)dtex->_sampleCount : 1u;
                _passDesc.ds.memoryless = dMemless ? true : false;
                if (ts) {
                    ts->ds_ubwc = (dl && dl->ubwc_enabled) ? YES : NO;
                }
                [commandBuffer retainResourceForLifetime:dtex];
            }
            MTLRenderPassStencilAttachmentDescriptor *sa = descriptor.stencilAttachment;
            id saTex = sa ? sa.texture : nil;
            if (saTex && m2a_is_m2a_tex(saTex)) {
                M2ATexture *stex = (M2ATexture *)saTex;
                MTLStorageMode sStorageMode =
                    (MTLStorageMode)((stex->_options & MTLResourceStorageModeMask) >>
                                     MTLResourceStorageModeShift);
                BOOL sMemless = (sStorageMode == MTLStorageModeMemoryless);
                _hasStencilAttachment = YES;
                if (_passDesc.has_ds && daTex && daTex != stex) {
                    m2a_plugin_diag_hit(_device, M2A_DIAG_SEP_DEPTH_STENCIL_DROP,
                                        "SEP_DEPTH_STENCIL_DROP",
                                        (uint64_t)((M2ATexture *)daTex)->_pixelFormat,
                                        (uint64_t)stex->_pixelFormat);
                }
                if (!_passDesc.has_ds) {
                    if (rtW == 0u) {
                        rtW = (uint32_t)stex->_width;
                    }
                    if (rtH == 0u) {
                        rtH = (uint32_t)stex->_height;
                    }
                    const struct a7xx_tex_layout *sl = stex->_hasHwLayout ? &stex->_hwLayout : NULL;
                    _passDesc.has_ds = true;
                    _passDesc.ds.bo = sMemless ? NULL : stex->_bo;
                    _passDesc.ds.offset = (uint64_t)stex->_bufferOffset;
                    _passDesc.ds.layout = sl;
                    _passDesc.ds.format = stex->_hwFormat;
                    _passDesc.ds.pitch = (uint32_t)stex->_bufferBytesPerRow;
                    _passDesc.ds.depth_load_op = A7XX_LOAD_DONT_CARE;
                    _passDesc.ds.samples = (stex->_sampleCount > 0u) ? (uint32_t)stex->_sampleCount : 1u;
                    _passDesc.ds.memoryless = sMemless ? true : false;
                    if (ts) {
                        ts->ds_ubwc = (sl && sl->ubwc_enabled) ? YES : NO;
                    }
                    [commandBuffer retainResourceForLifetime:stex];
                }
                _passDesc.ds.stencil_load_op = m2a_a7xx_load_from_mtl(sa.loadAction);
                _passDesc.ds.clear_stencil = (uint8_t)sa.clearStencil;
                _stencilStoreOp = m2a_a7xx_store_from_mtl(sa.storeAction);
                [self _syncDepthStencilStoreOp];
            }
        }

        if (rtW > 0u && rtH > 0u) {
            _passDesc.width = rtW;
            _passDesc.height = rtH;
            _shHistCnt = 0u;
            _g24InitLoadOp = (_passDesc.color_count > 0u)
                                 ? (uint8_t)_passDesc.colors[0].load_op
                                 : (uint8_t)A7XX_LOAD_DONT_CARE;
            _passDesc.emit_draw_breadcrumbs =
                (M2A_TRACE_ENABLED() || m2a_draw_breadcrumbs_enabled()) ? true : false;
            /* Metal NDC +Y maps to top (originY); pass Vulkan-equivalent negative height. */
            _vpDesc.viewports[0].y = (float)rtH;
            _vpDesc.viewports[0].width = (float)rtW;
            _vpDesc.viewports[0].height = -(float)rtH;
            _vpDesc.viewports[0].max_depth = 1.0f;
            _vpDesc.scissors[0].width = rtW;
            _vpDesc.scissors[0].height = rtH;
            if (ts && commandBuffer && [commandBuffer traceRecorder]) {
                ts->rp_idx = m2a_cb_recorder_begin_rp(
                    [commandBuffer traceRecorder], &_passDesc, ts->color_mips,
                    ts->color_ubwc, ts->ds_ubwc ? true : false, NULL, false);
                ts->has_rp = (ts->rp_idx != UINT32_MAX);
            }
#ifdef __APPLE__
            {
                const char *pn = getprogname();
                if (pn && strcmp(pn, "iconservicesagent") == 0 &&
                    atomic_load_explicit(&g_m2a_icon_post_stitch, memory_order_acquire)) {
                    commandBuffer->_iconPostRpCnt++;
                    if (commandBuffer->_iconPostW == 0u) {
                        commandBuffer->_iconPostW = rtW;
                        commandBuffer->_iconPostH = rtH;
                    }
                    static atomic_uint s_icon_rp_post = 0u;
                    uint32_t pidx = atomic_fetch_add_explicit(&s_icon_rp_post, 1u, memory_order_relaxed);
                    if (pidx < 8u) {
                        const struct a7xx_color_attachment *ca0 = (_passDesc.color_count > 0u) ? &_passDesc.colors[0] : NULL;
                        char rlog[118];
                        snprintf(rlog, sizeof(rlog),
                                 "M2A_ICON_RP_POST#%u %ux%u cc=%u fmt=%u tile=%u ios=0x%x",
                                 pidx, rtW, rtH, _passDesc.color_count,
                                 ca0 ? (unsigned)ca0->format : 0u,
                                 (ca0 && ca0->layout) ? (unsigned)ca0->layout->tile_mode : 9u,
                                 (unsigned)_colorIosMask);
                        m2a_plugin_send_log_note_async(_device, rlog);
                    }
                    if (rtW >= 72u && rtW <= 96u && rtH >= 72u && rtH <= 96u) {
                        static atomic_uint s_icon_86_rp = 0u;
                        uint32_t idx86 = atomic_fetch_add_explicit(&s_icon_86_rp, 1u, memory_order_relaxed);
                        if (idx86 < 12u) {
                            const struct a7xx_color_attachment *ca0 = (_passDesc.color_count > 0u) ? &_passDesc.colors[0] : NULL;
                            id ca0Tex = (descriptor && descriptor.colorAttachments)
                                            ? [descriptor.colorAttachments objectAtIndexedSubscript:0].texture
                                            : nil;
                            M2ATexture *mtex0 = (ca0Tex && m2a_is_m2a_tex(ca0Tex)) ? (M2ATexture *)ca0Tex : nil;
                            unsigned un0 = (mtex0 && mtex0->_unalignedIosShadow) ? 1u : 0u;
                            if (!un0 && _colorResolveTextures[0] && _colorResolveTextures[0]->_unalignedIosShadow) {
                                un0 = 2u;
                            }
                            char rlog86[118];
                            snprintf(rlog86, sizeof(rlog86),
                                     "M2A_ICON_86_RP#%u %ux%u cc=%u fmt=%u tile=%u p=%u l=%u s=%u ios=0x%x un=%u",
                                     idx86, rtW, rtH, _passDesc.color_count,
                                     ca0 ? (unsigned)ca0->format : 0u,
                                     (ca0 && ca0->layout) ? (unsigned)ca0->layout->tile_mode : 9u,
                                     (ca0 && ca0->layout) ? (unsigned)ca0->layout->pitch0 : 0u,
                                     ca0 ? (unsigned)ca0->load_op : 9u,
                                     ca0 ? (unsigned)ca0->store_op : 9u,
                                     (unsigned)_colorIosMask, un0);
                            m2a_plugin_send_log_note_async(_device, rlog86);
                        }
                    }
                }
                BOOL isIcon = (pn && strcmp(pn, "iconservicesagent") == 0 && rtW <= 116u && rtH <= 116u);
                BOOL isPrefIcon = (pn && strcmp(pn, "Preferences") == 0 && rtW <= 256u && rtH <= 256u);
                if (isIcon || isPrefIcon) {
                    static atomic_uint s_icon_rp_logs = 0u;
                    uint32_t ridx = atomic_fetch_add_explicit(&s_icon_rp_logs, 1u, memory_order_relaxed);
                    if (ridx < 12u) {
                        const struct a7xx_color_attachment *ca0 = (_passDesc.color_count > 0u) ? &_passDesc.colors[0] : NULL;
                        char rlog[118];
                        snprintf(rlog, sizeof(rlog),
                                 "M2A_ICON_RP#%u %.8s %ux%u cc=%u fmt=%u tile=%u l=%u s=%u ios=0x%x",
                                 ridx, pn, rtW, rtH, _passDesc.color_count,
                                 ca0 ? (unsigned)ca0->format : 0u,
                                 (ca0 && ca0->layout) ? (unsigned)ca0->layout->tile_mode : 9u,
                                 ca0 ? (unsigned)ca0->load_op : 9u,
                                 ca0 ? (unsigned)ca0->store_op : 9u,
                                 (unsigned)_colorIosMask);
                        m2a_plugin_send_log_note_async(_device, rlog);
                    }
                }
            }
#endif
        }
    }
    return self;
}

- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage {
    [super useResource:resource usage:usage];
    if (!resource) {
        return;
    }
    struct m2a_bo *bo = NULL;
    if ([resource isKindOfClass:[M2ATexture class]]) {
        bo = [(M2ATexture *)resource coreBO];
    } else if ([resource isKindOfClass:[M2ABuffer class]]) {
        bo = [(M2ABuffer *)resource coreBO];
    }
    if (!bo) {
        return;
    }
    if (_hwEnc && _hwEnc->active) {
        a7xx_render_note_read_bo(_hwEnc, bo);
    } else if (_coreCB) {
        struct m2a_flush_state *fst = m2a_cmdbuf_flush_state(_coreCB);
        if (fst && fst->hazard_write_union != 0u) {
            uint32_t haz = m2a_flush_consume_read(fst, bo, M2A_INVAL_UCHE);
            if ((haz & (M2A_FLUSH_BLIT_CACHE | M2A_WAIT_MEM_WRITES)) != 0u) {
                fst->pending_flush_bits |= M2A_WAIT_FOR_IDLE;
            }
        }
    }
}

- (void)useHeap:(id<MTLHeap>)heap {
    [super useHeap:heap];
    _usedHeap = YES;
    if (_hwEnc && _hwEnc->active && !_hwEnc->use_gmem && _hwEnc->flush_st &&
        _hwEnc->flush_st->hazard_write_union != 0u && m2a_cs_reserve(_hwEnc->cs, 32u)) {
        a7xx_hw_emit_flush(_hwEnc->cs, _hwEnc->flush_st, M2A_FLUSH_CCU_COLOR | M2A_INVAL_UCHE);
    }
}

- (void)_releaseBoundStageResources {
    uint32_t m = _vbMask;
    while (m != 0u) {
        uint32_t i = (uint32_t)__builtin_ctz(m);
        m &= (m - 1u);
        if (_vbBOs[i]) {
            if ((_vbSlabMask & (1u << i)) == 0u) {
                m2a_bo_release(_vbBOs[i]);
            }
            _vbBOs[i] = NULL;
        }
    }
    _vbMask = 0u;
    _vbSlabMask = 0u;
    m = _vsBufMask;
    while (m != 0u) {
        uint32_t i = (uint32_t)__builtin_ctz(m);
        m &= (m - 1u);
        if (_vsBufBOs[i]) {
            if ((_vsBufSlabMask & (1u << i)) == 0u) {
                m2a_bo_release(_vsBufBOs[i]);
            }
            _vsBufBOs[i] = NULL;
        }
    }
    _vsBufMask = 0u;
    _vsBufSlabMask = 0u;
    m = _fsBufMask;
    while (m != 0u) {
        uint32_t i = (uint32_t)__builtin_ctz(m);
        m &= (m - 1u);
        if (_fsBufBOs[i]) {
            if ((_fsBufSlabMask & (1u << i)) == 0u) {
                m2a_bo_release(_fsBufBOs[i]);
            }
            _fsBufBOs[i] = NULL;
        }
    }
    _fsBufMask = 0u;
    _fsBufSlabMask = 0u;
    m = _vsTexMask;
    while (m != 0u) {
        uint32_t i = (uint32_t)__builtin_ctz(m);
        m &= (m - 1u);
        if (_vsTexs[i]) {
            if (!_stageObjsRetainedByCB) {
                [_vsTexs[i] release];
            }
            _vsTexs[i] = nil;
        }
    }
    _vsTexMask = 0u;
    m = _fsTexMask;
    while (m != 0u) {
        uint32_t i = (uint32_t)__builtin_ctz(m);
        m &= (m - 1u);
        if (_fsTexs[i]) {
            if (!_stageObjsRetainedByCB) {
                [_fsTexs[i] release];
            }
            _fsTexs[i] = nil;
        }
    }
    _fsTexMask = 0u;
    m = _vsSampMask;
    while (m != 0u) {
        uint32_t i = (uint32_t)__builtin_ctz(m);
        m &= (m - 1u);
        if (_vsSamps[i]) {
            if (!_stageObjsRetainedByCB) {
                [_vsSamps[i] release];
            }
            _vsSamps[i] = nil;
        }
    }
    _vsSampMask = 0u;
    m = _fsSampMask;
    while (m != 0u) {
        uint32_t i = (uint32_t)__builtin_ctz(m);
        m &= (m - 1u);
        if (_fsSamps[i]) {
            if (!_stageObjsRetainedByCB) {
                [_fsSamps[i] release];
            }
            _fsSamps[i] = nil;
        }
    }
    _fsSampMask = 0u;
    m = _colorResolveMask;
    while (m != 0u) {
        uint32_t i = (uint32_t)__builtin_ctz(m);
        m &= (m - 1u);
        if (_colorResolveTextures[i]) {
            [_colorResolveTextures[i] release];
            _colorResolveTextures[i] = nil;
        }
    }
    _colorResolveMask = 0u;
    m = _colorSrcMask;
    while (m != 0u) {
        uint32_t i = (uint32_t)__builtin_ctz(m);
        m &= (m - 1u);
        if (_colorSrcTextures[i]) {
            [_colorSrcTextures[i] release];
            _colorSrcTextures[i] = nil;
        }
    }
    _colorSrcMask = 0u;
    _singleSampleResolveMask = 0u;
    if (_oobBounce) {
        uint32_t om = _oobBounce->bounce_mask;
        while (om != 0u) {
            uint32_t i = (uint32_t)__builtin_ctz(om);
            om &= (om - 1u);
            if (_oobBounce->bounce_bos[i]) {
                m2a_bo_release(_oobBounce->bounce_bos[i]);
                _oobBounce->bounce_bos[i] = NULL;
            }
            _oobBounce->orig_bos[i] = NULL;
        }
        free(_oobBounce);
        _oobBounce = NULL;
    }
}

- (void)dealloc {
    if (_traceState) {
        uint32_t tm = _traceState->vs_buf_mask;
        while (tm != 0u) {
            uint32_t i = (uint32_t)__builtin_ctz(tm);
            tm &= (tm - 1u);
            if (_traceState->vs_buf_bos[i]) {
                m2a_bo_release(_traceState->vs_buf_bos[i]);
            }
        }
        tm = _traceState->fs_buf_mask;
        while (tm != 0u) {
            uint32_t i = (uint32_t)__builtin_ctz(tm);
            tm &= (tm - 1u);
            if (_traceState->fs_buf_bos[i]) {
                m2a_bo_release(_traceState->fs_buf_bos[i]);
            }
        }
        for (uint32_t i = 0u; i < 32u; i++) {
            [_traceState->vs_textures[i] release];
            [_traceState->fs_textures[i] release];
        }
        for (uint32_t i = 0u; i < 16u; i++) {
            [_traceState->vs_samplers[i] release];
            [_traceState->fs_samplers[i] release];
        }
        free(_traceState);
        _traceState = NULL;
    }
    if (_hwEnc && _hwEnc->active) {
        (void)a7xx_render_pass_end(_hwEnc);
        _hwEnc = NULL;
    }
    _pendingOobMask = 0u;
    _pendingOobReason = 0u;
    [self _releaseBoundStageResources];
    if (_color0ShadowBO) {
        m2a_bo_release(_color0ShadowBO);
        _color0ShadowBO = NULL;
    }
    _hasColor0Shadow = NO;
    if (!_stageObjsRetainedByCB) {
        [_pipeline release];
        [_depthStencil release];
    }
    _pipeline = nil;
    _depthStencil = nil;
    [super dealloc];
}

- (void)_materializePendingOobBounce {
    struct m2a_plugin_device_state *st =
        _devState ? _devState : m2a_plugin_device_state_for(_device);
    struct m2a_cmdbuf *coreCB = _coreCB ? _coreCB : [_commandBuffer coreCmdBuf];
    if (!st || !st->core_dev || !coreCB || !_hwEnc || !_hwEnc->active || !_hwEnc->use_gmem) {
        return;
    }
    uint32_t ax = (_passDesc.width + 15u) & ~15u;
    uint32_t ay = (_passDesc.height + 3u) & ~3u;
    for (uint32_t i = 0u; i < _passDesc.color_count; i++) {
        if ((_pendingOobMask & (1u << i)) == 0u) {
            continue;
        }
        struct a7xx_color_attachment *c = &_passDesc.colors[i];
        if (!c->bo || c->memoryless ||
            (c->store_op != A7XX_STORE_STORE && c->load_op != A7XX_LOAD_LOAD)) {
            continue;
        }
        enum a7xx_pixel_format cfmt = (c->format != M2A_FMT_NONE)
                                          ? c->format
                                          : (c->layout ? c->layout->format : M2A_FMT_NONE);
        const struct a7xx_format_hw_info *fi = a7xx_get_format_info(cfmt);
        uint32_t cpp = (fi && fi->cpp > 0u) ? fi->cpp : 4u;
        uint64_t pitch = (uint64_t)(c->layout ? a7xx_tex_mip_pitch(c->layout, c->mip_level)
                                              : c->pitch);
        uint64_t minRow = (uint64_t)ax * (uint64_t)cpp;
        if (pitch == 0ULL) {
            pitch = minRow;
        }
        uint64_t rowSpan = (pitch > minRow) ? pitch : minRow;
        uint64_t bouncePitch64 = (rowSpan + 63ULL) & ~63ULL;
        uint32_t bouncePitch = (uint32_t)bouncePitch64;
        uint64_t bounceRaw = (uint64_t)ay * bouncePitch64;
        uint64_t bounceBytes = (bounceRaw + 4095ULL) & ~4095ULL;
        if (!_oobBounce) {
            _oobBounce = (struct m2a_rp_oob_bounce *)calloc(1u, sizeof(*_oobBounce));
        }
        struct m2a_bo *bbo = NULL;
        if (!_oobBounce ||
            m2a_bo_alloc(st->core_dev, bounceBytes, M2A_BO_GPU_READ_WRITE, true, &bbo) != M2A_OK || !bbo) {
            continue;
        }
        (void)m2a_cmdbuf_attach_bo(coreCB, bbo);
        _oobBounce->bounce_bos[i] = bbo;
        _oobBounce->orig_bos[i] = c->bo;
        _oobBounce->orig_offsets[i] = c->offset;
        _oobBounce->orig_layouts[i] = c->layout;
        _oobBounce->orig_formats[i] = cfmt;
        _oobBounce->orig_pitches[i] = c->pitch;
        _oobBounce->orig_mips[i] = c->mip_level;
        _oobBounce->orig_layers[i] = c->array_layer;
        memset(&_oobBounce->bounce_layouts[i], 0, sizeof(_oobBounce->bounce_layouts[i]));
        _oobBounce->bounce_layouts[i].format = cfmt;
        _oobBounce->bounce_layouts[i].type = A7XX_TEX_TYPE_2D;
        _oobBounce->bounce_layouts[i].tile_mode = A7XX_TILE_LINEAR;
        _oobBounce->bounce_layouts[i].width0 = _passDesc.width;
        _oobBounce->bounce_layouts[i].height0 = _passDesc.height;
        _oobBounce->bounce_layouts[i].depth0 = 1u;
        _oobBounce->bounce_layouts[i].mip_levels = 1u;
        _oobBounce->bounce_layouts[i].array_layers = 1u;
        _oobBounce->bounce_layouts[i].samples = 1u;
        _oobBounce->bounce_layouts[i].cpp = (uint8_t)cpp;
        _oobBounce->bounce_layouts[i].pitchalign = 6u;
        _oobBounce->bounce_layouts[i].pitch0 = bouncePitch;
        _oobBounce->bounce_layouts[i].total_size = bounceBytes;
        _oobBounce->bounce_layouts[i].base_align = 64u;
        _oobBounce->bounce_layouts[i].slices[0].offset = 0u;
        _oobBounce->bounce_layouts[i].slices[0].pitch = bouncePitch;
        _oobBounce->bounce_layouts[i].slices[0].size0 = (uint32_t)bounceRaw;
        if (c->load_op == A7XX_LOAD_LOAD) {
            struct m2a_blit_op preOp;
            memset(&preOp, 0, sizeof(preOp));
            preOp.kind = A7XX_BLIT_COPY_TEX;
            preOp.chip = _passDesc.chip;
            preOp.src_bo = _oobBounce->orig_bos[i];
            preOp.src_offset = _oobBounce->orig_offsets[i];
            preOp.src_layout = _oobBounce->orig_layouts[i];
            preOp.src_format = _oobBounce->orig_formats[i];
            preOp.src_mip = _oobBounce->orig_mips[i];
            preOp.src_layer = _oobBounce->orig_layers[i];
            preOp.src_pitch = _oobBounce->orig_pitches[i];
            preOp.dst_bo = bbo;
            preOp.dst_offset = 0ULL;
            preOp.dst_layout = &_oobBounce->bounce_layouts[i];
            preOp.dst_format = _oobBounce->orig_formats[i];
            preOp.dst_mip = 0u;
            preOp.dst_layer = 0u;
            preOp.dst_pitch = bouncePitch;
            preOp.width = _passDesc.width;
            preOp.height = _passDesc.height;
            preOp.flush_after = false;
            (void)a7xx_render_emit_pre_gmem_blit(_hwEnc, &preOp);
        }
        c->bo = bbo;
        c->offset = 0ULL;
        c->layout = &_oobBounce->bounce_layouts[i];
        c->format = _oobBounce->orig_formats[i];
        c->pitch = bouncePitch;
        c->mip_level = 0u;
        c->array_layer = 0u;
        _oobBounce->bounce_mask |= (1u << i);
        if (c->store_op == A7XX_STORE_STORE) {
            _oobBounce->store_mask |= (1u << i);
        }
        _oobBounce->reason |= (uint8_t)(_pendingOobReason | (_passDesc.uses_fb_fetch ? 16u : 0u));
    }
}

- (void)endEncoding {
    uint64_t t0 = (_profEnc || _bbProf) ? m2a_now_ticks() : 0ULL;
    uint64_t t0Ns = _bbProf ? m2a_now_ns() : 0ULL;
    if (!_ended && !_hwEnc && _passDesc.width > 0u && _passDesc.height > 0u) {
        (void)[self _ensureHwEncoderStarted];
    }
    if (_hwEnc && _hwEnc->active) {
        enum a7xx_demote_reject dr = a7xx_render_demote_reason(_hwEnc);
        bool finalGmem = _hwEnc->use_gmem && (dr != A7XX_DEMOTE_OK);
        if (_pendingOobMask != 0u && finalGmem && !a7xx_render_is_noop_discard(_hwEnc)) {
            [self _materializePendingOobBounce];
        }
        _pendingOobMask = 0u;
        _pendingOobReason = 0u;
        uint32_t draws = _hwEnc->gmem_draw_count;
        uint32_t fbDraws = _hwEnc->fb_fetch_draw_count;
        uint8_t mmMask = 0u;
        uint32_t rpW = _passDesc.width;
        uint32_t rpH = _passDesc.height;
        uint32_t rpCc = _passDesc.color_count;
        uint32_t mmCause = 0u; /* 1=res, 2=mem, 3=oth */
        for (uint32_t ci = 0u; ci < rpCc; ci++) {
            const struct a7xx_color_attachment *mc = &_passDesc.colors[ci];
            if (!mc->bo && !mc->memoryless) {
                continue;
            }
            if (mc->memoryless) {
                mmMask |= (uint8_t)(1u << ci);
            }
            if (mmCause == 0u) {
                if (mc->resolve_bo != NULL) {
                    mmCause = 1u;
                } else if (mc->memoryless) {
                    mmCause = 2u;
                } else if (!mc->bo || mc->samples > 1u) {
                    mmCause = 3u;
                }
            }
        }
        if (M2A_TRACE_ENABLED() && _traceState && _traceState->has_rp &&
            _commandBuffer && [_commandBuffer traceRecorder]) {
            if (_hwEnc->use_gmem && finalGmem && !_hwEnc->gmem_planned) {
                (void)a7xx_render_ensure_gmem_plan(_hwEnc, _passDesc.chip);
            }
            m2a_cb_recorder_end_rp([_commandBuffer traceRecorder], _traceState->rp_idx,
                                   &_hwEnc->gmem, finalGmem, _passDesc.uses_fb_fetch);
        }
        if (_g24Track && _coreCB && m2a_cmdbuf_prof_is_enabled(_coreCB)) {
            struct m2a_prof_rp_meta meta;
            memset(&meta, 0, sizeof(meta));
            uint32_t fbCnt = _hwEnc->fb_fetch_draw_count;
            meta.fb_draws = (fbCnt > (uint32_t)UINT16_MAX) ? UINT16_MAX : (uint16_t)fbCnt;
            uint8_t rtFlags = ((_colorIosMask & 1u) != 0u) ? 1u : 0u;
            if (_passDesc.color_count > 0u && _passDesc.colors[0].layout) {
                const struct a7xx_tex_layout *l0 = _passDesc.colors[0].layout;
                if (l0->tile_mode != A7XX_TILE_LINEAR) {
                    rtFlags |= 2u;
                }
                if (l0->ubwc_enabled) {
                    rtFlags |= 4u;
                }
            }
            if (_g24InitLoadOp == (uint8_t)A7XX_LOAD_LOAD) {
                rtFlags |= 8u;
            } else if (_g24InitLoadOp == (uint8_t)A7XX_LOAD_CLEAR) {
                rtFlags |= 16u;
            }
            meta.rt_flags = rtFlags;
            if (_shHistActive && _shHistCnt > 0u) {
                uint8_t bestIdx = 0u;
                uint64_t bestWork = _shHist[0].work;
                for (uint8_t hi = 1u; hi < _shHistCnt && hi < 4u; hi++) {
                    if (_shHist[hi].work > bestWork) {
                        bestWork = _shHist[hi].work;
                        bestIdx = hi;
                    }
                }
                const struct m2a_rp_sh_bin *tb = &_shHist[bestIdx];
                meta.top_draws = (tb->draws > 255u) ? 255u : (uint8_t)tb->draws;
                meta.top_code_kb = tb->code_kb;
                uint32_t kpxD10 = (tb->kpx + 50u) / 100u;
                meta.top_kpx_d10 = (kpxD10 > (uint32_t)UINT16_MAX) ? UINT16_MAX : (uint16_t)kpxD10;
                snprintf(meta.top_fn, sizeof(meta.top_fn), "%s", tb->fn);
            } else if (_g24TopFn[0] != '\0') {
                meta.top_draws = (draws > 255u) ? 255u : (uint8_t)draws;
                meta.top_code_kb = (uint16_t)((_g24MaxCode + 512u) >> 10);
                snprintf(meta.top_fn, sizeof(meta.top_fn), "%.15s", _g24TopFn);
            }
            m2a_cmdbuf_prof_rp_set_meta(_coreCB, &meta);
        } else if (_wpTrack && _coreCB && m2a_cmdbuf_prof_is_enabled(_coreCB)) {
            struct m2a_prof_rp_meta meta;
            memset(&meta, 0, sizeof(meta));
            uint8_t rtFlags = ((_colorIosMask & 1u) != 0u) ? 1u : 0u;
            if (_passDesc.color_count > 0u && _passDesc.colors[0].layout) {
                const struct a7xx_tex_layout *l0 = _passDesc.colors[0].layout;
                if (l0->tile_mode != A7XX_TILE_LINEAR) {
                    rtFlags |= 2u;
                }
                if (l0->ubwc_enabled) {
                    rtFlags |= 4u;
                }
            }
            if (_g24InitLoadOp == (uint8_t)A7XX_LOAD_LOAD) {
                rtFlags |= 8u;
            } else if (_g24InitLoadOp == (uint8_t)A7XX_LOAD_CLEAR) {
                rtFlags |= 16u;
            }
            meta.rt_flags = rtFlags;
            meta.top_code_kb = (uint16_t)((_wpMaxCode + 512u) >> 10);
            if (_wpTopFn[0]) {
                snprintf(meta.top_fn, sizeof(meta.top_fn), "%.15s", _wpTopFn);
            }
            m2a_cmdbuf_prof_rp_set_meta(_coreCB, &meta);
        }
        struct a7xx_rp_end_stats rpStats;
        memset(&rpStats, 0, sizeof(rpStats));
        (void)a7xx_render_pass_end_with_stats(_hwEnc, &rpStats);
        bool wasHwBin = rpStats.used_hw_binning;
        _hwEnc = NULL;
        if (_bbProf) {
            (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.draws, draws, memory_order_relaxed);
            (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.fb_draws, fbDraws, memory_order_relaxed);
            if (rpStats.fb_raw_barriers > 0u) {
                (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.fb_raw_bar,
                                                rpStats.fb_raw_barriers, memory_order_relaxed);
                if (rpStats.used_gmem) {
                    (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.fb_raw_gm,
                                                    rpStats.fb_raw_barriers, memory_order_relaxed);
                } else if (rpStats.demoted_sysmem) {
                    (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.fb_raw_dm,
                                                    rpStats.fb_raw_barriers, memory_order_relaxed);
                } else {
                    (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.fb_raw_fs,
                                                    rpStats.fb_raw_barriers, memory_order_relaxed);
                }
            }
            if (rpStats.fb_war_barriers > 0u) {
                (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.fb_war_bar,
                                                rpStats.fb_war_barriers, memory_order_relaxed);
            }
            if (_oobBounce && _oobBounce->bounce_mask != 0u) {
                (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.oob_cnt, 1u, memory_order_relaxed);
                pthread_mutex_lock(&g_m2a_rp_top_lock);
                g_m2a_oob_w = rpW;
                g_m2a_oob_h = rpH;
                g_m2a_oob_r = _oobBounce->reason ? _oobBounce->reason : 1u;
                pthread_mutex_unlock(&g_m2a_rp_top_lock);
            }
            if (rpStats.pruned_memless_count > 0u) {
                (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.pruned_cnt,
                                                rpStats.pruned_memless_count,
                                                memory_order_relaxed);
            }
            if (rpStats.noop_skipped) {
                (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.noop_cnt, 1u, memory_order_relaxed);
            } else if (rpStats.used_gmem) {
                if (_g24Track && (rpStats.final_nbins >= 16u || rpStats.final_nbins == 8u)) {
                    struct m2a_g24_prof_snap curSnap;
                    memset(&curSnap, 0, sizeof(curSnap));
                    curSnap.nb = rpStats.final_nbins;
                    curSnap.draws = draws;
                    curSnap.fb_draws = fbDraws;
                    curSnap.sw = _g24PipeSwitches;
                    curSnap.fr = _g24MaxFr;
                    curSnap.hr = _g24MaxHr;
                    curSnap.pvt = _g24MaxPvt;
                    curSnap.pvt_draws = _g24PvtDraws;
                    curSnap.s64_draws = _g24S64Draws;
                    curSnap.ep_draws = _g24EpDraws;
                    curSnap.code = _g24MaxCode;
                    curSnap.ti = rpStats.tile_init_fbfetch_mask;
                    curSnap.cm = rpStats.color_clear_mask;
                    curSnap.ov = rpStats.gmem_overlap_active ? 1u : 0u;
                    curSnap.hb = wasHwBin ? 1u : 0u;
                    curSnap.stx_cnt = _g24StxCnt;
                    curSnap.stx_lin = _g24StxLin;
                    curSnap.stx_ubwc = _g24StxUbwc;
                    curSnap.stx_ios = _g24StxIos;
                    curSnap.ltx_slot = _g24LtxSlot;
                    curSnap.ltx_fmt = _g24LtxFmt;
                    curSnap.ltx_sm = _g24LtxSm;
                    curSnap.ltx_buf = _g24LtxBuf;
                    curSnap.ltx_u = _g24LtxU;
                    curSnap.ltx_w = _g24LtxW;
                    curSnap.ltx_h = _g24LtxH;
                    curSnap.ov_draws = rpStats.gmem_ov_draws;
                    curSnap.nf_draws = rpStats.gmem_nf_draws;
                    curSnap.fb_war = rpStats.fb_war_barriers;
                    memcpy(curSnap.fn, _g24TopFn, sizeof(curSnap.fn));
                    memcpy(curSnap.fbfn, _g24FbFn, sizeof(curSnap.fbfn));
                    pthread_mutex_lock(&g_m2a_rp_top_lock);
                    if (rpStats.final_nbins >= 16u) {
                        g_m2a_g24_cnt++;
                        if (_g24InitLoadOp == (uint8_t)A7XX_LOAD_LOAD) {
                            g_m2a_g24_l_load++;
                        } else if (_g24InitLoadOp == (uint8_t)A7XX_LOAD_CLEAR) {
                            g_m2a_g24_l_clear++;
                        } else {
                            g_m2a_g24_l_dc++;
                        }
                        if (_g24D0Recorded && _g24D0L0 == 0u && !_passDesc.has_ds &&
                            _g24D0Fb == 0u && _g24D0Bl == 0u && _g24D0Wm == 0xfu &&
                            _g24D0Kill == 0u && _g24D0Sc == 1u) {
                            g_m2a_g24_cand++;
                            if (!_g24D0Elided && _g24D0Rej != 0u) {
                                g_m2a_g24_cand_rej = _g24D0Rej;
                            }
                        }
                        if (_g24D0Elided) {
                            g_m2a_g24_elided++;
                        } else if (_g24D0TilesElided > 0u) {
                            g_m2a_g24_part_elided++;
                        }
                        curSnap.d0_l0 = _g24D0L0;
                        curSnap.d0_f1 = _g24D0F1;
                        curSnap.d0_fb = _g24D0Fb;
                        curSnap.d0_bl = _g24D0Bl;
                        curSnap.d0_wm = _g24D0Wm;
                        curSnap.d0_kill = _g24D0Kill;
                        curSnap.d0_sc = _g24D0Sc;
                        curSnap.d0_ios = _g24D0Ios;
                        curSnap.d0_tm = _g24D0Tm;
                        curSnap.d0_ub = _g24D0Ub;
                        curSnap.d0_pt = _g24D0Pt;
                        curSnap.d0_va = _g24D0Va;
                        curSnap.d0_af = _g24D0Af;
                        curSnap.d0_as = _g24D0As;
                        curSnap.d0_vb_idx = _g24D0VbIdx;
                        curSnap.d0_vb_mask = _g24D0VbMask;
                        curSnap.d0_pitch = _g24D0Pitch;
                        curSnap.d0_vb_sz = _g24D0VbSz;
                        curSnap.d0_has_floats = _g24D0HasFloats;
                        curSnap.d0_elided = _g24D0Elided;
                        curSnap.d0_rej = _g24D0Rej;
                        curSnap.d0_indexed = _g24D0Indexed;
                        curSnap.d0_stride = _g24D0Stride;
                        memcpy(curSnap.d0_vb2, _g24D0Vb2, sizeof(curSnap.d0_vb2));
                        curSnap.d0_vb2_sz = _g24D0Vb2Sz;
                        memcpy(curSnap.d0_floats, _g24D0Floats, sizeof(curSnap.d0_floats));
                        curSnap.d0_vc = _g24D0Vc;
                        memcpy(curSnap.d0_fn, _g24D0Fn, sizeof(curSnap.d0_fn));
                        memcpy(curSnap.d0_vfn, _g24D0Vfn, sizeof(curSnap.d0_vfn));
                        if (draws >= g_m2a_g24_snap.draws) {
                            g_m2a_g24_snap = curSnap;
                        }
                        if (draws >= 12u && draws <= 24u &&
                            (g_m2a_g24_lo_snap.draws == 0u || draws <= g_m2a_g24_lo_snap.draws)) {
                            g_m2a_g24_lo_snap = curSnap;
                        }
                    } else if (curSnap.code > g_m2a_g8_snap.code ||
                               (curSnap.code == g_m2a_g8_snap.code &&
                                draws >= g_m2a_g8_snap.draws)) {
                        g_m2a_g8_snap = curSnap;
                    }
                    pthread_mutex_unlock(&g_m2a_rp_top_lock);
                    if (_shHistActive && _shHistCnt > 0u) {
                        m2a_record_sh_hist((rpStats.final_nbins >= 16u), draws, _shHist, _shHistCnt);
                    }
                }
                (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.gm_bins, rpStats.final_nbins,
                                                memory_order_relaxed);
                if (wasHwBin) {
                    (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.rp_bin, 1u, memory_order_relaxed);
                } else {
                    (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.rp_gm, 1u, memory_order_relaxed);
                }
                if (dr == A7XX_DEMOTE_HAS_DS) {
                    (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.dr_ds, 1u, memory_order_relaxed);
                } else if (dr == A7XX_DEMOTE_FB_FETCH) {
                    (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.dr_fb, 1u, memory_order_relaxed);
                    pthread_mutex_lock(&g_m2a_rp_top_lock);
                    if (rpStats.orig_nbins >= g_m2a_top_fb.ob) {
                        g_m2a_top_fb.w = rpW;
                        g_m2a_top_fb.h = rpH;
                        g_m2a_top_fb.cc = rpCc;
                        g_m2a_top_fb.d = draws;
                        g_m2a_top_fb.fbd = fbDraws;
                        g_m2a_top_fb.ob = rpStats.orig_nbins;
                        g_m2a_top_fb.nb = rpStats.final_nbins;
                        g_m2a_top_fb.mmask = mmMask;
                        g_m2a_top_fb.wmask = rpStats.used_mrt_mask;
                        g_m2a_top_fb.rmask = rpStats.fbfetch_mrt_mask;
                    }
                    pthread_mutex_unlock(&g_m2a_rp_top_lock);
                    if (_shHistActive && _shHistCnt > 0u) {
                        m2a_record_sh_hist((rpStats.final_nbins >= 16u), draws, _shHist, _shHistCnt);
                    }
                } else if (dr == A7XX_DEMOTE_DRAWS) {
                    (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.dr_dc, 1u, memory_order_relaxed);
                } else if (dr == A7XX_DEMOTE_LOAD_STORE) {
                    (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.dr_ls, 1u, memory_order_relaxed);
                } else if (dr == A7XX_DEMOTE_MSAA_MEMLESS) {
                    (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.dr_mm, 1u, memory_order_relaxed);
                    if (mmCause == 1u) {
                        (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.mm_res, 1u,
                                                        memory_order_relaxed);
                    } else if (mmCause == 2u) {
                        (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.mm_mem, 1u,
                                                        memory_order_relaxed);
                    } else {
                        (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.mm_oth, 1u,
                                                        memory_order_relaxed);
                    }
                    pthread_mutex_lock(&g_m2a_rp_top_lock);
                    if (rpStats.final_nbins >= g_m2a_top_mm.nb) {
                        g_m2a_top_mm.w = rpW;
                        g_m2a_top_mm.h = rpH;
                        g_m2a_top_mm.cc = rpCc;
                        g_m2a_top_mm.d = draws;
                        g_m2a_top_mm.fbd = fbDraws;
                        g_m2a_top_mm.ob = rpStats.orig_nbins;
                        g_m2a_top_mm.nb = rpStats.final_nbins;
                        g_m2a_top_mm.mmask = mmMask;
                        g_m2a_top_mm.wmask = rpStats.used_mrt_mask;
                        g_m2a_top_mm.rmask = rpStats.fbfetch_mrt_mask;
                        g_m2a_top_mm.load_op = (uint8_t)_passDesc.colors[0].load_op;
                        g_m2a_top_mm.hb = wasHwBin ? 1u : 0u;
                        for (uint32_t k = 0u; k < 3u; k++) {
                            uint8_t cpp_k = 0u;
                            if (k < _passDesc.color_count) {
                                const struct a7xx_color_attachment *ca = &_passDesc.colors[k];
                                if (ca->bo || ca->resolve_bo || ca->memoryless) {
                                    enum a7xx_pixel_format cfmt =
                                        (ca->format != M2A_FMT_NONE)
                                            ? ca->format
                                            : (ca->layout ? ca->layout->format : M2A_FMT_NONE);
                                    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(cfmt);
                                    cpp_k = (fi && fi->cpp > 0u) ? (uint8_t)fi->cpp : 0u;
                                }
                            }
                            g_m2a_top_mm.cpp[k] = cpp_k;
                        }
                    }
                    pthread_mutex_unlock(&g_m2a_rp_top_lock);
                    if (_shHistActive && _shHistCnt > 0u) {
                        m2a_record_sh_hist((rpStats.final_nbins >= 16u), draws, _shHist, _shHistCnt);
                    }
                } else {
                    (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.dr_ot, 1u, memory_order_relaxed);
                }
            } else {
                uint32_t szBucket = (rpW <= 64u && rpH <= 64u) ? 0u
                                  : ((rpW <= 256u && rpH <= 256u) ? 1u
                                     : ((rpW <= 1024u && rpH <= 1024u) ? 2u : 3u));
                (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.sys_sz[szBucket], 1u, memory_order_relaxed);
                (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.rp_sys, 1u, memory_order_relaxed);
                if (_g24Track && draws > 0u) {
                    pthread_mutex_lock(&g_m2a_rp_top_lock);
                    if (_g24MaxCode > g_m2a_smx_snap.code ||
                        (_g24MaxCode == g_m2a_smx_snap.code && draws >= g_m2a_smx_snap.draws)) {
                        memset(&g_m2a_smx_snap, 0, sizeof(g_m2a_smx_snap));
                        g_m2a_smx_snap.draws = draws;
                        g_m2a_smx_snap.fb_draws = fbDraws;
                        g_m2a_smx_snap.fr = _g24MaxFr;
                        g_m2a_smx_snap.code = _g24MaxCode;
                        g_m2a_smx_snap.stx_cnt = _g24StxCnt;
                        g_m2a_smx_snap.stx_lin = _g24StxLin;
                        g_m2a_smx_snap.stx_ubwc = _g24StxUbwc;
                        g_m2a_smx_snap.stx_ios = _g24StxIos;
                        memcpy(g_m2a_smx_snap.fn, _g24TopFn, sizeof(g_m2a_smx_snap.fn));
                    }
                    pthread_mutex_unlock(&g_m2a_rp_top_lock);
                    if (_shHistActive && _shHistCnt > 0u) {
                        m2a_record_sh_hist((rpStats.final_nbins >= 16u), draws, _shHist, _shHistCnt);
                    }
                }
                bool sysClear = false;
                for (uint32_t ci = 0u; ci < rpCc; ci++) {
                    const struct a7xx_color_attachment *sc = &_passDesc.colors[ci];
                    if ((sc->bo || sc->memoryless) && sc->load_op == A7XX_LOAD_CLEAR) {
                        sysClear = true;
                        break;
                    }
                }
                if (sysClear) {
                    (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.rp_sys_clr, 1u,
                                                    memory_order_relaxed);
                    if (rpStats.used_clear3d) {
                        (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.rp_sys_clr3d, 1u,
                                                        memory_order_relaxed);
                        if (_c3D0SnapSampled && _isBB) {
                            pthread_mutex_lock(&g_m2a_rp_top_lock);
                            g_m2a_c3_d0_snap.w = _passDesc.width;
                            g_m2a_c3_d0_snap.h = _passDesc.height;
                            g_m2a_c3_d0_snap.rej = _c3D0Rej;
                            g_m2a_c3_d0_snap.vc = _c3D0Vc;
                            g_m2a_c3_d0_snap.vbm = _c3D0Vbm;
                            g_m2a_c3_d0_snap.st = _c3D0St;
                            g_m2a_c3_d0_snap.bl = _c3D0Bl;
                            g_m2a_c3_d0_snap.wm = _c3D0Wm;
                            g_m2a_c3_d0_snap.kill = _c3D0Kill;
                            g_m2a_c3_d0_snap.sc = _c3D0Sc;
                            g_m2a_c3_d0_snap.pt = _c3D0Pt;
                            g_m2a_c3_d0_snap.ix = _c3D0Ix;
                            memcpy(g_m2a_c3_d0_snap.fl, _c3D0Fl, sizeof(g_m2a_c3_d0_snap.fl));
                            memcpy(g_m2a_c3_d0_snap.fn, _c3D0Fn, sizeof(g_m2a_c3_d0_snap.fn));
                            memcpy(g_m2a_c3_d0_snap.vf, _c3D0Vf, sizeof(g_m2a_c3_d0_snap.vf));
                            pthread_mutex_unlock(&g_m2a_rp_top_lock);
                        }
                    }
                }
                if (_c3D0Elided && _isBB) {
                    (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.c3_elided, 1u,
                                                    memory_order_relaxed);
                }
            }
        }
        if (_oobBounce && _oobBounce->bounce_mask != 0u &&
            (_coreCB || (_commandBuffer && [_commandBuffer coreCmdBuf]))) {
            struct m2a_plugin_device_state *st =
                _devState ? _devState : m2a_plugin_device_state_for(_device);
            const struct m2a_chip_info *chip =
                (st && st->core_dev) ? m2a_device_chip_info(st->core_dev) : NULL;
            struct m2a_cmdbuf *coreCB = _coreCB ? _coreCB : [_commandBuffer coreCmdBuf];
            for (uint32_t i = 0u; i < M2A_A7XX_MAX_MRTS; i++) {
                if ((_oobBounce->bounce_mask & (1u << i)) == 0u || !_oobBounce->bounce_bos[i]) {
                    continue;
                }
                if ((_oobBounce->store_mask & (1u << i)) != 0u && _oobBounce->orig_bos[i]) {
                    struct m2a_blit_op op;
                    memset(&op, 0, sizeof(op));
                    op.kind = A7XX_BLIT_COPY_TEX;
                    op.chip = chip;
                    op.src_bo = _oobBounce->bounce_bos[i];
                    op.src_offset = 0ULL;
                    op.src_layout = &_oobBounce->bounce_layouts[i];
                    op.src_format = _oobBounce->orig_formats[i];
                    op.src_mip = 0u;
                    op.src_layer = 0u;
                    op.src_pitch = _oobBounce->bounce_layouts[i].pitch0;
                    op.dst_bo = _oobBounce->orig_bos[i];
                    op.dst_offset = _oobBounce->orig_offsets[i];
                    op.dst_layout = _oobBounce->orig_layouts[i];
                    op.dst_format = _oobBounce->orig_formats[i];
                    op.dst_mip = _oobBounce->orig_mips[i];
                    op.dst_layer = _oobBounce->orig_layers[i];
                    op.dst_pitch = _oobBounce->orig_pitches[i];
                    op.width = _passDesc.width;
                    op.height = _passDesc.height;
                    op.flush_after = false;
                    a7xx_hw_emit_blit(coreCB, &op);
                }
                m2a_bo_release(_oobBounce->bounce_bos[i]);
                _oobBounce->bounce_bos[i] = NULL;
                _oobBounce->orig_bos[i] = NULL;
            }
            _oobBounce->bounce_mask = 0u;
            _oobBounce->store_mask = 0u;
        }
        if (_singleSampleResolveMask != 0u && (_coreCB || (_commandBuffer && [_commandBuffer coreCmdBuf]))) {
            struct m2a_plugin_device_state *st =
                _devState ? _devState : m2a_plugin_device_state_for(_device);
            const struct m2a_chip_info *chip =
                (st && st->core_dev) ? m2a_device_chip_info(st->core_dev) : NULL;
            struct m2a_cmdbuf *coreCB = _coreCB ? _coreCB : [_commandBuffer coreCmdBuf];
            for (uint32_t i = 0u; i < M2A_A7XX_MAX_MRTS; i++) {
                if ((_singleSampleResolveMask & (1u << i)) == 0u) {
                    continue;
                }
                M2ATexture *stex = _colorSrcTextures[i];
                M2ATexture *rtex = _colorResolveTextures[i];
                if (stex && rtex && [stex coreBO] && [rtex coreBO]) {
                    struct m2a_blit_op op;
                    memset(&op, 0, sizeof(op));
                    op.kind = A7XX_BLIT_COPY_TEX;
                    op.chip = chip;
                    op.src_bo = [stex coreBO];
                    op.src_offset = (uint64_t)[stex bufferOffset];
                    op.src_layout = [stex hwLayout];
                    op.src_format = [stex hwPixelFormat];
                    op.src_mip = _colorSrcLevels[i];
                    op.src_layer = _colorSrcSlices[i];
                    op.dst_bo = [rtex coreBO];
                    op.dst_offset = (uint64_t)[rtex bufferOffset];
                    op.dst_layout = [rtex hwLayout];
                    op.dst_format = [rtex hwPixelFormat];
                    op.dst_mip = _colorResolveLevels[i];
                    op.dst_layer = _colorResolveSlices[i];
                    op.width = _passDesc.width;
                    op.height = _passDesc.height;
                    op.flush_after = false;
                    a7xx_hw_emit_blit(coreCB, &op);
                }
            }
            _singleSampleResolveMask = 0u;
        }
        struct m2a_cmdbuf *endCB = _coreCB ? _coreCB : (_commandBuffer ? [_commandBuffer coreCmdBuf] : NULL);
        if (endCB) {
            a7xx_cb_ensure_end_flush(endCB);
            [_commandBuffer markHasGpuWork];
        }
    }
    [self _releaseBoundStageResources];
    [super endEncoding];
    if (t0 > 0ULL) {
        uint64_t t1 = m2a_now_ticks();
        if (t1 > t0) {
            uint64_t dt = t1 - t0;
            if (_profEnc) {
                (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.rp_end_us,
                                                dt,
                                                memory_order_relaxed);
            }
            if (_bbProf && _commandBuffer) {
                [_commandBuffer _addM2aInTicks:dt];
            }
        }
    }
    if (_bbProf) {
        uint64_t t1Ns = m2a_now_ns();
        if (t1Ns > t0Ns && _commandBuffer) {
            [_commandBuffer _addBbRpEndNs:(t1Ns - t0Ns)];
        }
        m2a_plugin_log_bb_stall(_device, "rp_end", t0Ns, 0ULL, 2000ULL);
    }
}

- (void)_syncVertexBuffersToHw {
    if (!_hwEnc || !_hwEnc->active) {
        return;
    }
    const struct a7xx_vertex_input_cso *hvi =
        (_pipeline && _pipeline->_hasHwVertexInput) ? &_pipeline->_hwVertexInput : NULL;
    if (hvi && hvi->binding_count == 0u && hvi->attrib_count == 0u) {
        _vbDirty = NO;
        return;
    }
    BOOL hasExplicitBindings = (hvi && hvi->binding_count > 0u);
    uint32_t vm = _vbMask;
    while (vm != 0u) {
        uint32_t i = (uint32_t)__builtin_ctz(vm);
        vm &= (vm - 1u);
        if (i >= 31u || !_vbBOs[i]) {
            continue;
        }
        int8_t vfdSlot = _pipeline ? _pipeline->_mtlVbToVfd[i] : -1;
        if (vfdSlot < 0) {
            if (!hasExplicitBindings && i < M2A_A7XX_MAX_VERTEX_ATTRS) {
                vfdSlot = (int8_t)i;
            } else {
                continue;
            }
        }
        uint32_t stride = ((_vbDynStrideMask & (1u << i)) != 0u)
                              ? _vbStrides[i]
                              : (_pipeline ? _pipeline->_mtlVbStrides[i] : _vbStrides[i]);
        a7xx_render_bind_vb(_hwEnc, (uint32_t)vfdSlot, _vbBOs[i],
                            _vbOffsets[i], _vbSizes[i], stride);
    }
    _vbDirty = NO;
}

static void m2a_pack_stage_buf_slots(struct m2a_cmdbuf *coreCB,
                                     struct a7xx_render_encoder *hwEnc,
                                     uint8_t *map,
                                     uint32_t baseSlot,
                                     uint32_t mask,
                                     struct m2a_bo *const *bos,
                                     const uint64_t *offsets,
                                     const uint64_t *sizes,
                                     uint32_t uboBase,
                                     uint32_t iboBase,
                                     BOOL packUbo,
                                     BOOL packIbo) {
    uint32_t m = mask;
    while (m != 0u) {
        uint32_t s = (uint32_t)__builtin_ctz(m);
        m &= (m - 1u);
        if (s >= 31u || !bos[s]) {
            continue;
        }
        a7xx_render_note_read_bo(hwEnc, bos[s]);
        uint64_t span = sizes[s];
        if (span == 0ULL && offsets[s] < bos[s]->logical_size) {
            span = bos[s]->logical_size - offsets[s];
        }
        uint64_t iova = bos[s]->iova + offsets[s];
        if (packUbo) {
            uint64_t uboIova = iova;
            uint64_t uboSpan = span;
            (void)m2a_cmdbuf_stage_aligned_ubo(coreCB, bos[s], offsets[s], span, &uboIova, &uboSpan);
            uint32_t *dst = (uint32_t *)(map + (size_t)(uboBase - baseSlot + s) * M2A_BINDLESS_BUF_DESC_SIZE);
            a7xx_pack_ubo_desc64(dst, uboIova, uboSpan);
        }
        if (packIbo) {
            uint32_t *dst = (uint32_t *)(map + (size_t)(iboBase - baseSlot + s) * M2A_BINDLESS_BUF_DESC_SIZE);
            const struct m2a_chip_info *iboChip =
                bos[s]->owner_dev ? m2a_device_chip_info(bos[s]->owner_dev) : NULL;
            adreno_gen_ops_for_chip(iboChip)->pack_ibo_buf_desc64(dst, iova, span, 4u);
        }
    }
}

- (void)_noteColor0ShadowDrawRect {
    if (!_color0ShadowStore || _color0ShadowSid == 0u || !_commandBuffer ||
        _passDesc.width == 0u || _passDesc.height == 0u) {
        return;
    }
    uint32_t rtW = _passDesc.width;
    uint32_t rtH = _passDesc.height;
    uint32_t n = (_vpDesc.viewport_count > 0u) ? _vpDesc.viewport_count : 1u;
    for (uint32_t i = 0u; i < n && i < M2A_A7XX_MAX_VIEWPORTS; i++) {
        const struct a7xx_scissor *sc = &_vpDesc.scissors[i];
        const struct a7xx_viewport *vp = &_vpDesc.viewports[i];
        uint32_t sx0 = (sc->x < rtW) ? sc->x : rtW;
        uint32_t sy0 = (sc->y < rtH) ? sc->y : rtH;
        uint32_t sx1 = (sc->width > rtW - sx0) ? rtW : (sx0 + sc->width);
        uint32_t sy1 = (sc->height > rtH - sy0) ? rtH : (sy0 + sc->height);
        /* Intersect with viewport bounds (+1px conservative guard for rounding/AA). */
        float vMinX = (vp->width >= 0.0f) ? vp->x : (vp->x + vp->width);
        float vMaxX = (vp->width >= 0.0f) ? (vp->x + vp->width) : vp->x;
        float vMinY = (vp->height >= 0.0f) ? vp->y : (vp->y + vp->height);
        float vMaxY = (vp->height >= 0.0f) ? (vp->y + vp->height) : vp->y;
        uint32_t vx0 = (vMinX > 1.0f) ? (uint32_t)(vMinX - 1.0f) : 0u;
        uint32_t vy0 = (vMinY > 1.0f) ? (uint32_t)(vMinY - 1.0f) : 0u;
        uint32_t vx1 = (vMaxX > 0.0f) ? ((uint32_t)(vMaxX + 1.999f)) : 0u;
        uint32_t vy1 = (vMaxY > 0.0f) ? ((uint32_t)(vMaxY + 1.999f)) : 0u;
        if (vx1 > rtW) vx1 = rtW;
        if (vy1 > rtH) vy1 = rtH;
        uint32_t x0 = (sx0 > vx0) ? sx0 : vx0;
        uint32_t y0 = (sy0 > vy0) ? sy0 : vy0;
        uint32_t x1 = (sx1 < vx1) ? sx1 : vx1;
        uint32_t y1 = (sy1 < vy1) ? sy1 : vy1;
        if (x1 > x0 && y1 > y0) {
            [_commandBuffer expandBbShadowDirtySid:_color0ShadowSid x0:x0 y0:y0 x1:x1 y1:y1];
        }
    }
}

- (void)_flushPendingState {
    if (__builtin_expect(_color0ShadowStore, 0)) {
        [self _noteColor0ShadowDrawRect];
    }
    if (!_hwEnc || !_hwEnc->active) {
        return;
    }
    if (_rastDirty) {
        if (_rastIsDefault && _devState &&
            atomic_load_explicit(&_devState->default_csos_ready, memory_order_acquire)) {
            a7xx_render_bind_rasterizer(_hwEnc, &_devState->default_rast_cso);
        } else {
            _rastCSOSlot ^= 1u;
            if (a7xx_rasterizer_cso_bake(&_rastCSO[_rastCSOSlot], &_rastDesc) == M2A_OK) {
                a7xx_render_bind_rasterizer(_hwEnc, &_rastCSO[_rastCSOSlot]);
            }
        }
        _rastDirty = NO;
    }
    if (_vpDirty) {
        _vpCSOSlot ^= 1u;
        if (a7xx_viewport_scissor_cso_bake(&_vpCSO[_vpCSOSlot], &_vpDesc) == M2A_OK) {
            a7xx_render_bind_viewport_scissor(_hwEnc, &_vpCSO[_vpCSOSlot]);
        }
        _vpDirty = NO;
    }
    if (_vbDirty && _vbMask != 0u) {
        [self _syncVertexBuffersToHw];
    }
    struct m2a_plugin_device_state *st =
        _devState ? _devState : m2a_plugin_device_state_for(_device);
    struct m2a_cmdbuf *coreCB =
        _coreCB ? _coreCB : (_commandBuffer ? [_commandBuffer coreCmdBuf] : NULL);
    BOOL vsUsesUbo = (!_pipeline || _pipeline->_vsUsesUbo);
    BOOL vsUsesIbo = (!_pipeline || _pipeline->_vsUsesIbo);
    BOOL fsUsesUbo = (!_pipeline || _pipeline->_fsUsesUbo);
    BOOL fsUsesIbo = (!_pipeline || _pipeline->_fsUsesIbo);
    BOOL needVsUbo = vsUsesUbo && (_vsBufMask != 0u || (_pipeline && _pipeline->_vsUsesUbo));
    BOOL needVsIbo = vsUsesIbo && (_vsBufMask != 0u || (_pipeline && _pipeline->_vsUsesIbo));
    BOOL needFsUbo = fsUsesUbo && (_fsBufMask != 0u || (_pipeline && _pipeline->_fsUsesUbo));
    BOOL needFsIbo = fsUsesIbo && (_fsBufMask != 0u || (_pipeline && _pipeline->_fsUsesIbo));
    BOOL needVsBuf = needVsUbo || needVsIbo;
    BOOL needFsBuf = needFsUbo || needFsIbo;
    uint32_t vsNumImg = _pipeline ? _pipeline->_vsNumImages : 0u;
    uint32_t fsNumImg = _pipeline ? _pipeline->_fsNumImages : 0u;
    BOOL needVsImg = (vsNumImg > 0u);
    BOOL needFsImg = (fsNumImg > 0u);
    if (_vsStageBufDirty && (needVsBuf || needVsImg)) {
        if (st && st->core_dev) {
            uint32_t vsBufEnd = (_vsBufMask != 0u) ? (32u - (uint32_t)__builtin_clz(_vsBufMask)) : 1u;
            uint32_t vsUboSlots = 0u;
            if (needVsUbo) {
                uint32_t vsUboDecl = !_pipeline
                                         ? 32u
                                         : ((_pipeline->_vsNumUbos > 0u) ? _pipeline->_vsNumUbos : 32u);
                vsUboSlots = (vsBufEnd > vsUboDecl) ? vsBufEnd : vsUboDecl;
                if (vsUboSlots > 32u) vsUboSlots = 32u;
            }
            uint32_t vsIboSlots = 0u;
            if (needVsIbo) {
                uint32_t vsIboDecl = !_pipeline
                                         ? 32u
                                         : ((_pipeline->_vsNumSsbos > 0u) ? _pipeline->_vsNumSsbos : 32u);
                vsIboSlots = (vsBufEnd > vsIboDecl) ? vsBufEnd : vsIboDecl;
                if (vsIboSlots > 32u) vsIboSlots = 32u;
            }
            uint32_t viSlots = 0u;
            if (needVsImg) {
                uint32_t viEnd = (_vsTexMask != 0u) ? (32u - (uint32_t)__builtin_clz(_vsTexMask)) : 0u;
                viSlots = (viEnd > vsNumImg) ? viEnd : vsNumImg;
                if (viSlots > 32u) viSlots = 32u;
            }

            uint32_t minSlot = 0u;
            if (coreCB != NULL) {
                if (needVsUbo) {
                    minSlot = M2A_STAGE_BUF_UBO_BASE_VS;
                } else if (needVsIbo) {
                    minSlot = M2A_STAGE_BUF_IBO_BASE_VS;
                } else if (needVsImg) {
                    minSlot = M2A_STAGE_BUF_IMG_BASE_VS;
                }
            }
            uint32_t maxSlot = minSlot;
            if (needVsUbo && vsUboSlots > 0u) {
                uint32_t hi = M2A_STAGE_BUF_UBO_BASE_VS + vsUboSlots - 1u;
                if (hi > maxSlot) maxSlot = hi;
            }
            if (needVsIbo && vsIboSlots > 0u) {
                uint32_t hi = M2A_STAGE_BUF_IBO_BASE_VS + vsIboSlots - 1u;
                if (hi > maxSlot) maxSlot = hi;
            }
            if (needVsImg && viSlots > 0u) {
                uint32_t hi = M2A_STAGE_BUF_IMG_BASE_VS + viSlots - 1u;
                if (hi > maxSlot) maxSlot = hi;
            }
            uint32_t allocSlots = maxSlot - minSlot + 1u;
            uint64_t biasBytes = (uint64_t)minSlot * M2A_BINDLESS_BUF_DESC_SIZE;
            uint64_t tblBytes = (uint64_t)allocSlots * M2A_BINDLESS_BUF_DESC_SIZE;
            if (tblBytes < 64ULL) {
                tblBytes = 64ULL;
            }
            struct m2a_bo *tblBO = NULL;
            uint64_t tblOff = 0ULL;
            uint8_t *map = NULL;
            BOOL fromSlab = NO;
            m2a_status_t allocSt = M2A_OK;
            if (m2a_alloc_transient_or_bo_min_off(coreCB, st->core_dev, tblBytes, biasBytes,
                                                  M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                                  &tblBO, &tblOff, (void **)&map, &fromSlab, &allocSt)) {
                if (needVsUbo) {
                    m2a_zero_unbound_buf_slots(map, M2A_STAGE_BUF_UBO_BASE_VS - minSlot, vsUboSlots, _vsBufMask);
                }
                if (needVsIbo) {
                    m2a_zero_unbound_buf_slots(map, M2A_STAGE_BUF_IBO_BASE_VS - minSlot, vsIboSlots, _vsBufMask);
                }
                if (needVsBuf) {
                    m2a_pack_stage_buf_slots(coreCB, _hwEnc, map, minSlot, _vsBufMask, _vsBufBOs,
                                             _vsBufOffsets, _vsBufSizes,
                                             M2A_STAGE_BUF_UBO_BASE_VS, M2A_STAGE_BUF_IBO_BASE_VS,
                                             needVsUbo, needVsIbo);
                }
                if (needVsImg) {
                    m2a_zero_unbound_buf_slots(map, M2A_STAGE_BUF_IMG_BASE_VS - minSlot, viSlots, _vsTexMask);
                    uint32_t vm = _vsTexMask;
                    while (vm != 0u) {
                        uint32_t s = (uint32_t)__builtin_ctz(vm);
                        vm &= (vm - 1u);
                        M2ATexture *t = _vsTexs[s];
                        if (t) {
                            a7xx_render_note_read_bo(_hwEnc, t->_bo);
                            [_commandBuffer trackUnalignedIOSurfaceTexture:t isWrite:YES];
                            uint32_t desc[16];
                            if ([t packHwStorageConst64:desc]) {
                                memcpy(map + (size_t)(M2A_STAGE_BUF_IMG_BASE_VS - minSlot + s) * M2A_BINDLESS_BUF_DESC_SIZE,
                                       desc, sizeof(desc));
                            }
                        }
                    }
                }
                if (!fromSlab) {
                    m2a_bo_sync_cache(tblBO, 0ULL, tblBytes, M2A_CACHE_CLEAN);
                }
                a7xx_render_bind_bindless(_hwEnc, M2A_PLUGIN_SET_STAGE_BUF,
                                          tblBO, tblOff - biasBytes, M2A_BINDLESS_DESCRIPTOR_64B);
                if (!fromSlab) {
                    m2a_bo_release(tblBO);
                }
                _vsStageBufBound = YES;
                _packedVsUboSlots = needVsUbo ? (uint8_t)vsUboSlots : 0u;
                _packedVsIboSlots = needVsIbo ? (uint8_t)vsIboSlots : 0u;
            } else {
                m2a_note_transient_oom(_device, st->core_dev, tblBytes, allocSt);
                _encodingFailed = YES;
                return;
            }
        }
        _vsStageBufDirty = NO;
    }

    if (_fsStageBufDirty && (needFsBuf || needFsImg)) {
        if (st && st->core_dev) {
            uint32_t fsBufEnd = (_fsBufMask != 0u) ? (32u - (uint32_t)__builtin_clz(_fsBufMask)) : 1u;
            uint32_t fsUboSlots = 0u;
            if (needFsUbo) {
                uint32_t fsUboDecl = !_pipeline
                                         ? 32u
                                         : ((_pipeline->_fsNumUbos > 0u) ? _pipeline->_fsNumUbos : 32u);
                fsUboSlots = (fsBufEnd > fsUboDecl) ? fsBufEnd : fsUboDecl;
                if (fsUboSlots > 32u) fsUboSlots = 32u;
            }
            uint32_t fsIboSlots = 0u;
            if (needFsIbo) {
                uint32_t fsIboDecl = !_pipeline
                                         ? 32u
                                         : ((_pipeline->_fsNumSsbos > 0u) ? _pipeline->_fsNumSsbos : 32u);
                fsIboSlots = (fsBufEnd > fsIboDecl) ? fsBufEnd : fsIboDecl;
                if (fsIboSlots > 32u) fsIboSlots = 32u;
            }
            uint32_t fiSlots = 0u;
            if (needFsImg) {
                uint32_t fiEnd = (_fsTexMask != 0u) ? (32u - (uint32_t)__builtin_clz(_fsTexMask)) : 0u;
                fiSlots = (fiEnd > fsNumImg) ? fiEnd : fsNumImg;
                if (fiSlots > 32u) fiSlots = 32u;
            }

            uint32_t minSlot = 0u;
            if (coreCB != NULL) {
                if (needFsUbo) {
                    minSlot = M2A_STAGE_BUF_UBO_BASE_FS;
                } else if (needFsIbo) {
                    minSlot = M2A_STAGE_BUF_IBO_BASE_FS;
                } else if (needFsImg) {
                    minSlot = M2A_STAGE_BUF_IMG_BASE_FS;
                }
            }
            uint32_t maxSlot = minSlot;
            if (needFsUbo && fsUboSlots > 0u) {
                uint32_t hi = M2A_STAGE_BUF_UBO_BASE_FS + fsUboSlots - 1u;
                if (hi > maxSlot) maxSlot = hi;
            }
            if (needFsIbo && fsIboSlots > 0u) {
                uint32_t hi = M2A_STAGE_BUF_IBO_BASE_FS + fsIboSlots - 1u;
                if (hi > maxSlot) maxSlot = hi;
            }
            if (needFsImg && fiSlots > 0u) {
                uint32_t hi = M2A_STAGE_BUF_IMG_BASE_FS + fiSlots - 1u;
                if (hi > maxSlot) maxSlot = hi;
            }
            uint32_t allocSlots = maxSlot - minSlot + 1u;
            uint64_t biasBytes = (uint64_t)minSlot * M2A_BINDLESS_BUF_DESC_SIZE;
            uint64_t tblBytes = (uint64_t)allocSlots * M2A_BINDLESS_BUF_DESC_SIZE;
            if (tblBytes < 64ULL) {
                tblBytes = 64ULL;
            }
            struct m2a_bo *tblBO = NULL;
            uint64_t tblOff = 0ULL;
            uint8_t *map = NULL;
            BOOL fromSlab = NO;
            m2a_status_t allocSt = M2A_OK;
            if (m2a_alloc_transient_or_bo_min_off(coreCB, st->core_dev, tblBytes, biasBytes,
                                                  M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                                  &tblBO, &tblOff, (void **)&map, &fromSlab, &allocSt)) {
                if (needFsUbo) {
                    m2a_zero_unbound_buf_slots(map, M2A_STAGE_BUF_UBO_BASE_FS - minSlot, fsUboSlots, _fsBufMask);
                }
                if (needFsIbo) {
                    m2a_zero_unbound_buf_slots(map, M2A_STAGE_BUF_IBO_BASE_FS - minSlot, fsIboSlots, _fsBufMask);
                }
                if (needFsBuf) {
                    m2a_pack_stage_buf_slots(coreCB, _hwEnc, map, minSlot, _fsBufMask, _fsBufBOs,
                                             _fsBufOffsets, _fsBufSizes,
                                             M2A_STAGE_BUF_UBO_BASE_FS, M2A_STAGE_BUF_IBO_BASE_FS,
                                             needFsUbo, needFsIbo);
                }
                if (needFsImg) {
                    m2a_zero_unbound_buf_slots(map, M2A_STAGE_BUF_IMG_BASE_FS - minSlot, fiSlots, _fsTexMask);
                    uint32_t fm = _fsTexMask;
                    while (fm != 0u) {
                        uint32_t s = (uint32_t)__builtin_ctz(fm);
                        fm &= (fm - 1u);
                        M2ATexture *t = _fsTexs[s];
                        if (t) {
                            a7xx_render_note_read_bo(_hwEnc, t->_bo);
                            [_commandBuffer trackUnalignedIOSurfaceTexture:t isWrite:YES];
                            uint32_t desc[16];
                            if ([t packHwStorageConst64:desc]) {
                                memcpy(map + (size_t)(M2A_STAGE_BUF_IMG_BASE_FS - minSlot + s) * M2A_BINDLESS_BUF_DESC_SIZE,
                                       desc, sizeof(desc));
                            }
                        }
                    }
                    m2a_plugin_diag_hit(_device, M2A_DIAG_FS_STORAGE_IMAGE,
                                        "FS_STORAGE_IMAGE",
                                        (uint64_t)fsNumImg,
                                        (uint64_t)_fsTexMask);
                }
                if (!fromSlab) {
                    m2a_bo_sync_cache(tblBO, 0ULL, tblBytes, M2A_CACHE_CLEAN);
                }
                a7xx_render_bind_bindless(_hwEnc, M2A_PLUGIN_SET_STAGE_BUF_FS,
                                          tblBO, tblOff - biasBytes, M2A_BINDLESS_DESCRIPTOR_64B);
                if (!fromSlab) {
                    m2a_bo_release(tblBO);
                }
                _fsStageBufBound = YES;
                _packedFsUboSlots = needFsUbo ? (uint8_t)fsUboSlots : 0u;
                _packedFsIboSlots = needFsIbo ? (uint8_t)fsIboSlots : 0u;
            } else {
                m2a_note_transient_oom(_device, st->core_dev, tblBytes, allocSt);
                _encodingFailed = YES;
                return;
            }
        }
        _fsStageBufDirty = NO;
    }

    int32_t vsNullTex = _pipeline ? _pipeline->_vsNullTexIdx : -1;
    int32_t fsNullTex = _pipeline ? _pipeline->_fsNullTexIdx : -1;
    uint32_t vsNumTex = _pipeline ? _pipeline->_vsNumTex : 0u;
    uint32_t fsNumTex = _pipeline ? _pipeline->_fsNumTex : 0u;
    BOOL vsNeedsTex = (_vsTexMask != 0u || (_pipeline && (_pipeline->_vsUsesTex || vsNullTex >= 0 || vsNumTex > 0u)));
    BOOL fsNeedsTex = (_fsTexMask != 0u || (_pipeline && (_pipeline->_fsUsesTex || fsNullTex >= 0 || fsNumTex > 0u)));
    if (_stageTexDirty && (vsNeedsTex || fsNeedsTex)) {
        if (st && st->core_dev) {
            uint32_t maxSlot = 0u;
            uint32_t vsMax = 0u;
            if (vsNeedsTex) {
                vsMax = (_vsTexMask != 0u) ? (31u - (uint32_t)__builtin_clz(_vsTexMask)) : 0u;
                if (vsNumTex > 0u && vsNumTex - 1u > vsMax) vsMax = vsNumTex - 1u;
                if (vsNullTex >= 0 && (uint32_t)vsNullTex > vsMax) vsMax = (uint32_t)vsNullTex;
                if (vsMax >= 32u) vsMax = 31u;
                maxSlot = M2A_STAGE_TEX_BASE_VS + vsMax;
            }
            uint32_t fsMax = 0u;
            if (fsNeedsTex) {
                fsMax = (_fsTexMask != 0u) ? (31u - (uint32_t)__builtin_clz(_fsTexMask)) : 0u;
                if (fsNumTex > 0u && fsNumTex - 1u > fsMax) fsMax = fsNumTex - 1u;
                if (fsNullTex >= 0 && (uint32_t)fsNullTex > fsMax) fsMax = (uint32_t)fsNullTex;
                if (fsMax >= 32u) fsMax = 31u;
                if (M2A_STAGE_TEX_BASE_FS + fsMax > maxSlot) {
                    maxSlot = M2A_STAGE_TEX_BASE_FS + fsMax;
                }
            }
            if (!st->has_null_tex_const) {
                (void)m2a_plugin_ensure_null_tex(st, NULL, NULL);
            }
            BOOL hasNull = st->has_null_tex_const;
            struct m2a_bo *nullTexBO = hasNull ? st->null_tex_bo : NULL;
            const uint32_t *nullConst = hasNull ? st->null_tex_const : NULL;
            uint32_t minSlot = (coreCB != NULL && !vsNeedsTex && fsNeedsTex) ? M2A_STAGE_TEX_BASE_FS : 0u;
            uint64_t biasBytes = (uint64_t)minSlot * 64ULL;
            uint64_t tblBytes = (uint64_t)(maxSlot - minSlot + 1u) * 64ULL;
            struct m2a_bo *tblBO = NULL;
            uint64_t tblOff = 0ULL;
            uint8_t *map = NULL;
            BOOL fromSlab = NO;
            m2a_status_t allocSt = M2A_OK;
            if (m2a_alloc_transient_or_bo_min_off(coreCB, st->core_dev, tblBytes, biasBytes,
                                                  M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                                  &tblBO, &tblOff, (void **)&map, &fromSlab, &allocSt)) {
                if (hasNull && nullTexBO && coreCB && !_nullTexAttached) {
                    (void)m2a_cmdbuf_attach_bo(coreCB, nullTexBO);
                    _nullTexAttached = YES;
                }
                BOOL checkShadowTex = (m2a_is_backboardd() || atomic_load_explicit(&st->bb_shadow_count, memory_order_acquire) > 0u);
                if (vsNeedsTex) {
                    for (uint32_t s = 0u; s <= vsMax; s++) {
                        uint8_t *slotPtr = map + (size_t)(M2A_STAGE_TEX_BASE_VS - minSlot + s) * 64u;
                        M2ATexture *t = ((_vsTexMask & (1u << s)) != 0u) ? _vsTexs[s] : nil;
                        if (t) {
                            struct m2a_bo *shBO = NULL;
                            uint32_t shConst[16];
                            if (checkShadowTex && m2a_bb_shadow_lookup_tex(st, t, &shBO, NULL, shConst) && shBO) {
                                if (coreCB) {
                                    (void)m2a_cmdbuf_attach_bo(coreCB, shBO);
                                }
                                a7xx_render_note_read_bo(_hwEnc, shBO);
                                memcpy(slotPtr, shConst, sizeof(shConst));
                            } else {
                                a7xx_render_note_read_bo(_hwEnc, t->_bo);
                                if (t->_hasCachedTexConst64) {
                                    memcpy(slotPtr, t->_cachedTexConst64, sizeof(t->_cachedTexConst64));
                                } else {
                                    uint32_t desc[16];
                                    if ([t packHwTexConst64:desc]) {
                                        memcpy(slotPtr, desc, sizeof(desc));
                                    } else if (hasNull) {
                                        memcpy(slotPtr, nullConst, sizeof(st->null_tex_const));
                                    } else {
                                        memset(slotPtr, 0, sizeof(desc));
                                    }
                                }
                            }
                        } else if (hasNull) {
                            memcpy(slotPtr, nullConst, sizeof(st->null_tex_const));
                        } else {
                            memset(slotPtr, 0, 64u);
                        }
                    }
                }
                if (fsNeedsTex) {
                    for (uint32_t s = 0u; s <= fsMax; s++) {
                        uint8_t *slotPtr = map + (size_t)(M2A_STAGE_TEX_BASE_FS - minSlot + s) * 64u;
                        M2ATexture *t = ((_fsTexMask & (1u << s)) != 0u) ? _fsTexs[s] : nil;
                        if (t) {
                            struct m2a_bo *shBO = NULL;
                            uint32_t shConst[16];
                            if (checkShadowTex && m2a_bb_shadow_lookup_tex(st, t, &shBO, NULL, shConst) && shBO) {
                                if (coreCB) {
                                    (void)m2a_cmdbuf_attach_bo(coreCB, shBO);
                                }
                                a7xx_render_note_read_bo(_hwEnc, shBO);
                                memcpy(slotPtr, shConst, sizeof(shConst));
                            } else {
                                a7xx_render_note_read_bo(_hwEnc, t->_bo);
                                if (t->_hasCachedTexConst64) {
                                    memcpy(slotPtr, t->_cachedTexConst64, sizeof(t->_cachedTexConst64));
                                } else {
                                    uint32_t desc[16];
                                    if ([t packHwTexConst64:desc]) {
                                        memcpy(slotPtr, desc, sizeof(desc));
                                    } else if (hasNull) {
                                        memcpy(slotPtr, nullConst, sizeof(st->null_tex_const));
                                    } else {
                                        memset(slotPtr, 0, sizeof(desc));
                                    }
                                }
                            }
                        } else if (hasNull) {
                            memcpy(slotPtr, nullConst, sizeof(st->null_tex_const));
                        } else {
                            memset(slotPtr, 0, 64u);
                        }
                    }
                }
                if (!fromSlab) {
                    m2a_bo_sync_cache(tblBO, 0ULL, tblBytes, M2A_CACHE_CLEAN);
                }
                a7xx_render_bind_bindless(_hwEnc, M2A_PLUGIN_SET_STAGE_TEX,
                                          tblBO, tblOff - biasBytes, M2A_BINDLESS_DESCRIPTOR_64B);
                if (!fromSlab) {
                    m2a_bo_release(tblBO);
                }
                _stageTexBound = YES;
                _packedTexVsMax = vsNeedsTex ? (int32_t)vsMax : -1;
                _packedTexFsMax = fsNeedsTex ? (int32_t)fsMax : -1;
            } else {
                m2a_note_transient_oom(_device, st->core_dev, tblBytes, allocSt);
                _encodingFailed = YES;
                return;
            }
        }
        _stageTexDirty = NO;
    }

#ifdef M2A_ENABLE_COMPILER
    const struct m2a_inline_sampler *vsInlines = _pipeline ? _pipeline->_vsInlineSamps : NULL;
    const struct m2a_inline_sampler *fsInlines = _pipeline ? _pipeline->_fsInlineSamps : NULL;
    uint32_t vsInlineCnt = _pipeline ? _pipeline->_vsInlineSampCount : 0u;
    uint32_t fsInlineCnt = _pipeline ? _pipeline->_fsInlineSampCount : 0u;
#else
    uint32_t vsInlineCnt = 0u;
    uint32_t fsInlineCnt = 0u;
#endif
    BOOL vsNeedsSamp = (_vsSampMask != 0u || vsInlineCnt > 0u || (_pipeline && _pipeline->_vsUsesSamp));
    BOOL fsNeedsSamp = (_fsSampMask != 0u || fsInlineCnt > 0u || (_pipeline && _pipeline->_fsUsesSamp));
    if (_stageSampDirty && (vsNeedsSamp || fsNeedsSamp)) {
        if (_vsSampMask == 0u && _fsSampMask == 0u &&
            _pipeline && _pipeline->_prebakedSampBO != NULL) {
            a7xx_render_bind_bindless(_hwEnc, M2A_PLUGIN_SET_STAGE_SAMP,
                                      _pipeline->_prebakedSampBO, _pipeline->_prebakedSampOff,
                                      M2A_BINDLESS_DESCRIPTOR_16B);
            _stageSampBound = YES;
            _boundSampPso = _pipeline;
            _boundSampHasInline = NO;
            _boundSampVsUses = (_pipeline->_vsUsesSamp != NO);
            _boundSampFsUses = (_pipeline->_fsUsesSamp != NO);
            _stageSampDirty = NO;
        } else if (st && st->core_dev) {
            uint32_t maxSlot = 0u;
            uint32_t vsMaxS = 0u;
            uint32_t fsMaxS = 0u;
            if (vsNeedsSamp) {
                vsMaxS = (_vsSampMask != 0u) ? (31u - (uint32_t)__builtin_clz(_vsSampMask)) : 0u;
#ifdef M2A_ENABLE_COMPILER
                for (uint32_t k = 0u; k < vsInlineCnt; k++) {
                    if (vsInlines[k].slot > vsMaxS) vsMaxS = vsInlines[k].slot;
                }
#endif
                if (vsMaxS < 15u) vsMaxS = 15u;
                if (vsMaxS >= 32u) vsMaxS = 31u;
                maxSlot = M2A_STAGE_SAMP_BASE_VS + vsMaxS;
            }
            if (fsNeedsSamp) {
                fsMaxS = (_fsSampMask != 0u) ? (31u - (uint32_t)__builtin_clz(_fsSampMask)) : 0u;
#ifdef M2A_ENABLE_COMPILER
                for (uint32_t k = 0u; k < fsInlineCnt; k++) {
                    if (fsInlines[k].slot > fsMaxS) fsMaxS = fsInlines[k].slot;
                }
#endif
                if (fsMaxS < 15u) fsMaxS = 15u;
                if (fsMaxS >= 32u) fsMaxS = 31u;
                if (M2A_STAGE_SAMP_BASE_FS + fsMaxS > maxSlot) {
                    maxSlot = M2A_STAGE_SAMP_BASE_FS + fsMaxS;
                }
            }
            if (!st->has_default_samp_const) {
                m2a_plugin_ensure_default_samp(st, NULL);
            }
            const uint32_t *defSamp = st->default_samp_const;
            uint32_t minSlot = (coreCB != NULL && !vsNeedsSamp && fsNeedsSamp) ? M2A_STAGE_SAMP_BASE_FS : 0u;
            uint64_t biasBytes = (uint64_t)minSlot * 16ULL;
            uint64_t tblBytes = (uint64_t)(maxSlot - minSlot + 1u) * 16ULL;
            if (tblBytes < 64ULL) {
                tblBytes = 64ULL;
            }
            struct m2a_bo *tblBO = NULL;
            uint64_t tblOff = 0ULL;
            uint8_t *map = NULL;
            BOOL fromSlab = NO;
            m2a_status_t allocSt = M2A_OK;
            if (m2a_alloc_transient_or_bo_min_off(coreCB, st->core_dev, tblBytes, biasBytes,
                                                  M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                                  &tblBO, &tblOff, (void **)&map, &fromSlab, &allocSt)) {
                if (vsNeedsSamp) {
                    for (uint32_t s = 0u; s <= vsMaxS; s++) {
                        uint8_t *slotPtr = map + (size_t)(M2A_STAGE_SAMP_BASE_VS - minSlot + s) * 16u;
                        M2ASamplerState *samp = (s < 16u && (_vsSampMask & (1u << s)) != 0u) ? _vsSamps[s] : nil;
                        if (samp) {
                            if (samp->_hasCachedSampConst16) {
                                memcpy(slotPtr, samp->_cachedSampConst16, sizeof(samp->_cachedSampConst16));
                            } else {
                                uint32_t desc[4];
                                [samp packHwSamp16:desc];
                                memcpy(slotPtr, desc, sizeof(desc));
                            }
                        } else {
                            memcpy(slotPtr, defSamp, sizeof(st->default_samp_const));
                        }
                    }
                }
                if (fsNeedsSamp) {
                    for (uint32_t s = 0u; s <= fsMaxS; s++) {
                        uint8_t *slotPtr = map + (size_t)(M2A_STAGE_SAMP_BASE_FS - minSlot + s) * 16u;
                        M2ASamplerState *samp = (s < 16u && (_fsSampMask & (1u << s)) != 0u) ? _fsSamps[s] : nil;
                        if (samp) {
                            if (samp->_hasCachedSampConst16) {
                                memcpy(slotPtr, samp->_cachedSampConst16, sizeof(samp->_cachedSampConst16));
                            } else {
                                uint32_t desc[4];
                                [samp packHwSamp16:desc];
                                memcpy(slotPtr, desc, sizeof(desc));
                            }
                        } else {
                            memcpy(slotPtr, defSamp, sizeof(st->default_samp_const));
                        }
                    }
                }
#ifdef M2A_ENABLE_COMPILER
                for (uint32_t k = 0u; k < vsInlineCnt; k++) {
                    uint32_t slot = M2A_STAGE_SAMP_BASE_VS + vsInlines[k].slot;
                    if (slot <= maxSlot && slot >= minSlot) {
                        uint32_t desc[4];
                        m2a_plugin_pack_inline_sampler(st ? st->core_dev : NULL, &vsInlines[k], desc);
                        memcpy(map + (size_t)(slot - minSlot) * 16u, desc, sizeof(desc));
                    }
                }
                for (uint32_t k = 0u; k < fsInlineCnt; k++) {
                    uint32_t slot = M2A_STAGE_SAMP_BASE_FS + fsInlines[k].slot;
                    if (slot <= maxSlot && slot >= minSlot) {
                        uint32_t desc[4];
                        m2a_plugin_pack_inline_sampler(st ? st->core_dev : NULL, &fsInlines[k], desc);
                        memcpy(map + (size_t)(slot - minSlot) * 16u, desc, sizeof(desc));
                    }
                }
#endif
                if (!fromSlab) {
                    m2a_bo_sync_cache(tblBO, 0ULL, tblBytes, M2A_CACHE_CLEAN);
                }
                a7xx_render_bind_bindless(_hwEnc, M2A_PLUGIN_SET_STAGE_SAMP,
                                          tblBO, tblOff - biasBytes, M2A_BINDLESS_DESCRIPTOR_16B);
                if (!fromSlab) {
                    m2a_bo_release(tblBO);
                }
                _stageSampBound = YES;
                _boundSampPso = _pipeline;
                _boundSampHasInline = (vsInlineCnt > 0u || fsInlineCnt > 0u);
                _boundSampVsUses = (vsNeedsSamp != NO);
                _boundSampFsUses = (fsNeedsSamp != NO);
            } else {
                m2a_note_transient_oom(_device, st->core_dev, tblBytes, allocSt);
                _encodingFailed = YES;
                return;
            }
            _stageSampDirty = NO;
        } else {
            _stageSampDirty = NO;
        }
    }
}

- (void)_setRenderPipelineStateCore:(id<MTLRenderPipelineState>)pipelineState {
    if (_pipeline == (id)pipelineState && _hwEnc && _hwEnc->active) {
        return;
    }
    m2a_enc_retain_resource(_commandBuffer, _encRetainedCache, pipelineState);
    M2ARenderPipelineState *oldPso = _pipeline;
    M2ARenderPipelineState *newPso = (M2ARenderPipelineState *)pipelineState;
    if (_pipeline != newPso) {
        if (!_stageObjsRetainedByCB) {
            [_pipeline release];
            _pipeline = [newPso retain];
        } else {
            _pipeline = newPso;
        }
    }
    if (_pipeline && _pipeline->_usesFramebufferFetch && [self _deviceSupportsFramebufferRead]) {
        _passDesc.uses_fb_fetch = true;
    }
    if (!_vbDirty && _vbMask != 0u) {
        if (!oldPso || !_pipeline) {
            _vbDirty = YES;
        } else {
            uint32_t vm = _vbMask;
            while (vm != 0u) {
                uint32_t s = (uint32_t)__builtin_ctz(vm);
                vm &= (vm - 1u);
                if (s < 31u &&
                    (oldPso->_mtlVbToVfd[s] != _pipeline->_mtlVbToVfd[s] ||
                     ((_vbDynStrideMask & (1u << s)) == 0u &&
                      oldPso->_mtlVbStrides[s] != _pipeline->_mtlVbStrides[s]))) {
                    _vbDirty = YES;
                    break;
                }
            }
        }
    }
    if (!_vsStageBufBound) {
        _vsStageBufDirty = YES;
    } else if (_pipeline) {
        uint8_t reqVsUbo = _pipeline->_vsUsesUbo
                               ? (uint8_t)((_pipeline->_vsNumUbos > 0u && _pipeline->_vsNumUbos <= 32u)
                                               ? _pipeline->_vsNumUbos
                                               : 32u)
                               : 0u;
        uint8_t reqVsIbo = _pipeline->_vsUsesIbo
                               ? (uint8_t)((_pipeline->_vsNumSsbos > 0u && _pipeline->_vsNumSsbos <= 32u)
                                               ? _pipeline->_vsNumSsbos
                                               : 32u)
                               : 0u;
        if (reqVsUbo > _packedVsUboSlots ||
            reqVsIbo > _packedVsIboSlots ||
            _pipeline->_vsNumImages > 0u) {
            _vsStageBufDirty = YES;
        }
    }
    if (!_fsStageBufBound) {
        _fsStageBufDirty = YES;
    } else if (_pipeline) {
        uint8_t reqFsUbo = _pipeline->_fsUsesUbo
                               ? (uint8_t)((_pipeline->_fsNumUbos > 0u && _pipeline->_fsNumUbos <= 32u)
                                               ? _pipeline->_fsNumUbos
                                               : 32u)
                               : 0u;
        uint8_t reqFsIbo = _pipeline->_fsUsesIbo
                               ? (uint8_t)((_pipeline->_fsNumSsbos > 0u && _pipeline->_fsNumSsbos <= 32u)
                                               ? _pipeline->_fsNumSsbos
                                               : 32u)
                               : 0u;
        if (reqFsUbo > _packedFsUboSlots ||
            reqFsIbo > _packedFsIboSlots ||
            _pipeline->_fsNumImages > 0u) {
            _fsStageBufDirty = YES;
        }
    }
    if (!_stageTexBound) {
        _stageTexDirty = YES;
    } else if (_pipeline) {
        int32_t reqVs = -1;
        if (_pipeline->_vsUsesTex || _pipeline->_vsNumTex > 0u || _pipeline->_vsNullTexIdx >= 0) {
            reqVs = 0;
            if (_pipeline->_vsNumTex > 0u && (int32_t)(_pipeline->_vsNumTex - 1u) > reqVs) {
                reqVs = (int32_t)(_pipeline->_vsNumTex - 1u);
            }
            if (_pipeline->_vsNullTexIdx > reqVs) {
                reqVs = _pipeline->_vsNullTexIdx;
            }
        }
        int32_t reqFs = -1;
        if (_pipeline->_fsUsesTex || _pipeline->_fsNumTex > 0u || _pipeline->_fsNullTexIdx >= 0) {
            reqFs = 0;
            if (_pipeline->_fsNumTex > 0u && (int32_t)(_pipeline->_fsNumTex - 1u) > reqFs) {
                reqFs = (int32_t)(_pipeline->_fsNumTex - 1u);
            }
            if (_pipeline->_fsNullTexIdx > reqFs) {
                reqFs = _pipeline->_fsNullTexIdx;
            }
        }
        if (reqVs > _packedTexVsMax || reqFs > _packedTexFsMax) {
            _stageTexDirty = YES;
        }
    }
    if (!_stageSampBound || _boundSampPso != _pipeline) {
#ifdef M2A_ENABLE_COMPILER
        uint32_t newInlineCnt = _pipeline
            ? (_pipeline->_vsInlineSampCount + _pipeline->_fsInlineSampCount)
            : 0u;
#else
        uint32_t newInlineCnt = 0u;
#endif
        if (!(_stageSampBound && _boundSampPso != nil && _pipeline != nil &&
              (_vsSampMask | _fsSampMask) != 0u &&
              !_boundSampHasInline && newInlineCnt == 0u &&
              (!_pipeline->_vsUsesSamp || _boundSampVsUses) &&
              (!_pipeline->_fsUsesSamp || _boundSampFsUses))) {
            _stageSampDirty = YES;
        }
    }
    if (_hwEnc && _pipeline) {
        const struct a7xx_graphics_pipeline *hp =
            _pipeline->_hasHwPipeline ? &_pipeline->_hwPipeline : NULL;
        const struct a7xx_blend_cso *hb =
            _pipeline->_hasHwBlend ? &_pipeline->_hwBlend : NULL;
        const struct a7xx_vertex_input_cso *hvi =
            _pipeline->_hasHwVertexInput ? &_pipeline->_hwVertexInput : NULL;
        if (hp) {
            a7xx_render_bind_pipeline(_hwEnc, hp);
        }
        if (hb) {
            a7xx_render_bind_blend(_hwEnc, hb);
        }
        if (_blendColorSet) {
            a7xx_render_set_blend_constants(_hwEnc, _blendColor[0], _blendColor[1],
                                            _blendColor[2], _blendColor[3]);
        }
        if (hvi) {
            a7xx_render_bind_vertex_input(_hwEnc, hvi);
        }
    }
}

- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipelineState {
    uint64_t t0 = (_profEnc || _bbProf) ? m2a_now_ticks() : 0ULL;
    [self _setRenderPipelineStateCore:pipelineState];
    if (t0 > 0ULL) {
        uint64_t t1 = m2a_now_ticks();
        if (t1 > t0) {
            uint64_t dt = t1 - t0;
            if (_profEnc) {
                (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.rp_set_us, dt, memory_order_relaxed);
            }
            if (_bbProf && _commandBuffer) {
                [_commandBuffer _addM2aInTicks:dt];
            }
        }
    }
}

- (void)_bindStageBuffer:(id<MTLBuffer>)buffer
                  offset:(NSUInteger)offset
                 atIndex:(NSUInteger)index
                isVertex:(BOOL)isVertex
            hasDynStride:(BOOL)hasDynStride
                  stride:(NSUInteger)stride {
    if (index >= 31u) {
        return;
    }
    M2ABuffer *m2aBuf = m2a_is_m2a_buf(buffer) ? (M2ABuffer *)buffer : nil;
    if (m2aBuf != nil && m2aBuf->_externalPtr == NULL && !M2A_TRACE_ENABLED()) {
        struct m2a_bo *bo = m2aBuf->_bo;
        if (!bo) {
            return;
        }
        uint32_t bit = (1u << (uint32_t)index);
        if (!isVertex) {
            if (_fsBufBOs[index] == bo && (_fsBufMask & bit) != 0u) {
                uint64_t avail = (bo->logical_size > offset) ? (bo->logical_size - (uint64_t)offset) : 0ULL;
                if (_fsBufOffsets[index] == (uint64_t)offset && _fsBufSizes[index] == avail) {
                    return;
                }
                _fsBufOffsets[index] = (uint64_t)offset;
                _fsBufSizes[index] = avail;
                _fsStageBufDirty = YES;
                return;
            }
        } else {
            if (_vbBOs[index] == bo && _vsBufBOs[index] == bo && ((_vbMask & _vsBufMask) & bit) != 0u) {
                uint64_t avail = (bo->logical_size > offset) ? (bo->logical_size - (uint64_t)offset) : 0ULL;
                uint32_t sz = (avail > UINT32_MAX) ? UINT32_MAX : (uint32_t)avail;
                uint32_t effStride = hasDynStride
                                         ? (uint32_t)stride
                                         : (_pipeline ? _pipeline->_mtlVbStrides[index] : 0u);
                BOOL curDynFlag = ((_vbDynStrideMask & bit) != 0u) ? YES : NO;
                BOOL dynFlag = hasDynStride ? YES : NO;
                BOOL sameVb = (_vbOffsets[index] == (uint64_t)offset && _vbSizes[index] == sz &&
                               _vbStrides[index] == effStride && curDynFlag == dynFlag);
                BOOL sameVs = (_vsBufOffsets[index] == (uint64_t)offset && _vsBufSizes[index] == avail);
                if (sameVb && sameVs) {
                    return;
                }
                if (!sameVb) {
                    _vbOffsets[index] = (uint64_t)offset;
                    _vbSizes[index] = sz;
                    if (dynFlag) {
                        _vbDynStrideMask |= bit;
                    } else {
                        _vbDynStrideMask &= ~bit;
                    }
                    _vbStrides[index] = effStride;
                    _vbDirty = YES;
                }
                if (!sameVs) {
                    _vsBufOffsets[index] = (uint64_t)offset;
                    _vsBufSizes[index] = avail;
                    _vsStageBufDirty = YES;
                }
                return;
            }
        }
    }
    if (_commandBuffer && buffer) {
        m2a_enc_retain_resource(_commandBuffer, _encRetainedCache, buffer);
    }
    uint32_t bit = (1u << (uint32_t)index);
    if (!m2aBuf) {
        if (isVertex) {
            if ((_vbMask & bit) != 0u || _vbBOs[index]) {
                if (_vbBOs[index] && (_vbSlabMask & bit) == 0u) {
                    m2a_bo_release(_vbBOs[index]);
                }
                _vbBOs[index] = NULL;
                _vbSlabMask &= ~bit;
                _vbOffsets[index] = 0ULL;
                _vbSizes[index] = 0u;
                _vbStrides[index] = 0u;
                _vbDynStrideMask &= ~bit;
                _vbMask &= ~bit;
                _vbDirty = YES;
            }
            if ((_vsBufMask & bit) != 0u || _vsBufBOs[index]) {
                if (_vsBufBOs[index] && (_vsBufSlabMask & bit) == 0u) {
                    m2a_bo_release(_vsBufBOs[index]);
                }
                _vsBufBOs[index] = NULL;
                _vsBufSlabMask &= ~bit;
                _vsBufOffsets[index] = 0ULL;
                _vsBufSizes[index] = 0ULL;
                _vsBufMask &= ~bit;
                _vsStageBufDirty = YES;
            }
        } else {
            if ((_fsBufMask & bit) != 0u || _fsBufBOs[index]) {
                if (_fsBufBOs[index] && (_fsBufSlabMask & bit) == 0u) {
                    m2a_bo_release(_fsBufBOs[index]);
                }
                _fsBufBOs[index] = NULL;
                _fsBufSlabMask &= ~bit;
                _fsBufOffsets[index] = 0ULL;
                _fsBufSizes[index] = 0ULL;
                _fsBufMask &= ~bit;
                _fsStageBufDirty = YES;
            }
        }
        if (M2A_TRACE_ENABLED()) {
            struct m2a_rp_trace_state *ts = m2a_enc_ensure_trace_state(&_traceState);
            if (ts) {
                struct m2a_bo **tarr = isVertex ? ts->vs_buf_bos : ts->fs_buf_bos;
                uint64_t *toff = isVertex ? ts->vs_buf_offsets : ts->fs_buf_offsets;
                uint64_t *tsz = isVertex ? ts->vs_buf_sizes : ts->fs_buf_sizes;
                uint32_t *tmask = isVertex ? &ts->vs_buf_mask : &ts->fs_buf_mask;
                if (tarr[index]) {
                    m2a_bo_release(tarr[index]);
                    tarr[index] = NULL;
                }
                toff[index] = 0ULL;
                tsz[index] = 0ULL;
                *tmask &= ~(1u << index);
            }
        }
        return;
    }
    struct m2a_cmdbuf *coreCB =
        _coreCB ? _coreCB : (_commandBuffer ? [_commandBuffer coreCmdBuf] : NULL);
    struct m2a_bo *bo = (coreCB && _commandBuffer && m2aBuf->_externalPtr != NULL)
        ? [_commandBuffer bindMirroredInputBuffer:m2aBuf cmdBuf:coreCB]
        : m2aBuf->_bo;
    if (!bo) {
        return;
    }
    if (coreCB) {
        (void)m2a_cmdbuf_attach_bo(coreCB, bo);
    }
    uint64_t avail = (bo->logical_size > offset) ? (bo->logical_size - (uint64_t)offset) : 0ULL;
    if (isVertex) {
        uint32_t sz = (avail > UINT32_MAX) ? UINT32_MAX : (uint32_t)avail;
        uint32_t effStride = hasDynStride
                                 ? (uint32_t)stride
                                 : (_pipeline ? _pipeline->_mtlVbStrides[index] : 0u);
        BOOL curDynFlag = ((_vbDynStrideMask & bit) != 0u) ? YES : NO;
        BOOL dynFlag = hasDynStride ? YES : NO;
        if ((_vbSlabMask & bit) != 0u || _vbBOs[index] != bo || _vbOffsets[index] != (uint64_t)offset ||
            _vbSizes[index] != sz || _vbStrides[index] != effStride ||
            curDynFlag != dynFlag || (_vbMask & bit) == 0u) {
            if ((_vbSlabMask & bit) != 0u || _vbBOs[index] != bo) {
                if (_vbBOs[index] && (_vbSlabMask & bit) == 0u) {
                    m2a_bo_release(_vbBOs[index]);
                }
                _vbBOs[index] = m2a_bo_retain(bo);
                _vbSlabMask &= ~bit;
            }
            _vbOffsets[index] = (uint64_t)offset;
            _vbSizes[index] = sz;
            if (dynFlag) {
                _vbDynStrideMask |= bit;
            } else {
                _vbDynStrideMask &= ~bit;
            }
            _vbStrides[index] = effStride;
            _vbMask |= bit;
            _vbDirty = YES;
        }

        if ((_vsBufSlabMask & bit) != 0u || _vsBufBOs[index] != bo || _vsBufOffsets[index] != (uint64_t)offset ||
            _vsBufSizes[index] != avail || (_vsBufMask & bit) == 0u) {
            if ((_vsBufSlabMask & bit) != 0u || _vsBufBOs[index] != bo) {
                if (_vsBufBOs[index] && (_vsBufSlabMask & bit) == 0u) {
                    m2a_bo_release(_vsBufBOs[index]);
                }
                _vsBufBOs[index] = m2a_bo_retain(bo);
                _vsBufSlabMask &= ~bit;
            }
            _vsBufOffsets[index] = (uint64_t)offset;
            _vsBufSizes[index] = avail;
            _vsBufMask |= bit;
            _vsStageBufDirty = YES;
        }
    } else {
        if ((_fsBufSlabMask & bit) != 0u || _fsBufBOs[index] != bo || _fsBufOffsets[index] != (uint64_t)offset ||
            _fsBufSizes[index] != avail || (_fsBufMask & bit) == 0u) {
            if ((_fsBufSlabMask & bit) != 0u || _fsBufBOs[index] != bo) {
                if (_fsBufBOs[index] && (_fsBufSlabMask & bit) == 0u) {
                    m2a_bo_release(_fsBufBOs[index]);
                }
                _fsBufBOs[index] = m2a_bo_retain(bo);
                _fsBufSlabMask &= ~bit;
            }
            _fsBufOffsets[index] = (uint64_t)offset;
            _fsBufSizes[index] = avail;
            _fsBufMask |= bit;
            _fsStageBufDirty = YES;
        }
    }
    if (M2A_TRACE_ENABLED()) {
        struct m2a_rp_trace_state *ts = m2a_enc_ensure_trace_state(&_traceState);
        if (ts) {
            struct m2a_bo **tarr = isVertex ? ts->vs_buf_bos : ts->fs_buf_bos;
            uint64_t *toff = isVertex ? ts->vs_buf_offsets : ts->fs_buf_offsets;
            uint64_t *tsz = isVertex ? ts->vs_buf_sizes : ts->fs_buf_sizes;
            uint32_t *tmask = isVertex ? &ts->vs_buf_mask : &ts->fs_buf_mask;
            if (tarr[index] != bo) {
                if (tarr[index]) {
                    m2a_bo_release(tarr[index]);
                }
                tarr[index] = m2a_bo_retain(bo);
            }
            toff[index] = (uint64_t)offset;
            tsz[index] = avail;
            *tmask |= (1u << index);
        }
    }
}

- (void)_bindStageBytes:(const void *)bytes
                 length:(NSUInteger)length
                atIndex:(NSUInteger)index
               isVertex:(BOOL)isVertex
           hasDynStride:(BOOL)hasDynStride
                 stride:(NSUInteger)stride {
    if (index >= 31u || !bytes || length == 0u) {
        return;
    }
    struct m2a_plugin_device_state *st =
        _devState ? _devState : m2a_plugin_device_state_for(_device);
    if (!st || !st->core_dev) {
        return;
    }
    struct m2a_cmdbuf *coreCB =
        _coreCB ? _coreCB : (_commandBuffer ? [_commandBuffer coreCmdBuf] : NULL);
    struct m2a_bo *bo = NULL;
    uint64_t off = 0ULL;
    void *dst = NULL;
    BOOL fromSlab = NO;
    m2a_status_t allocSt = M2A_OK;
    if (m2a_alloc_transient_or_bo(coreCB, st->core_dev, (uint64_t)length,
                                  M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                  &bo, &off, &dst, &fromSlab, &allocSt)) {
        memcpy(dst, bytes, (size_t)length);
        if (!fromSlab) {
            m2a_bo_sync_cache(bo, 0ULL, (uint64_t)length, M2A_CACHE_CLEAN);
            if (coreCB) {
                (void)m2a_cmdbuf_attach_bo(coreCB, bo);
            }
        }
        uint32_t bit = (1u << (uint32_t)index);
        if (isVertex) {
            if (fromSlab) {
                if (_vbBOs[index] && (_vbSlabMask & bit) == 0u) {
                    m2a_bo_release(_vbBOs[index]);
                }
                _vbBOs[index] = bo;
                _vbSlabMask |= bit;
            } else {
                if (_vbBOs[index] != bo || (_vbSlabMask & bit) != 0u) {
                    if (_vbBOs[index] && (_vbSlabMask & bit) == 0u) {
                        m2a_bo_release(_vbBOs[index]);
                    }
                    _vbBOs[index] = m2a_bo_retain(bo);
                    _vbSlabMask &= ~bit;
                }
            }
            _vbOffsets[index] = off;
            _vbSizes[index] = (length > UINT32_MAX) ? UINT32_MAX : (uint32_t)length;
            if (hasDynStride) {
                _vbDynStrideMask |= bit;
                _vbStrides[index] = (uint32_t)stride;
            } else {
                _vbDynStrideMask &= ~bit;
                _vbStrides[index] = _pipeline ? _pipeline->_mtlVbStrides[index] : 0u;
            }
            _vbMask |= bit;
            _vbDirty = YES;

            if (fromSlab) {
                if (_vsBufBOs[index] && (_vsBufSlabMask & bit) == 0u) {
                    m2a_bo_release(_vsBufBOs[index]);
                }
                _vsBufBOs[index] = bo;
                _vsBufSlabMask |= bit;
            } else {
                if (_vsBufBOs[index] && (_vsBufSlabMask & bit) == 0u) {
                    m2a_bo_release(_vsBufBOs[index]);
                }
                _vsBufBOs[index] = bo;
                _vsBufSlabMask &= ~bit;
            }
            _vsBufOffsets[index] = off;
            _vsBufSizes[index] = (uint64_t)length;
            _vsBufMask |= bit;
            _vsStageBufDirty = YES;
        } else {
            if (fromSlab) {
                if (_fsBufBOs[index] && (_fsBufSlabMask & bit) == 0u) {
                    m2a_bo_release(_fsBufBOs[index]);
                }
                _fsBufBOs[index] = bo;
                _fsBufSlabMask |= bit;
            } else {
                if (_fsBufBOs[index] && (_fsBufSlabMask & bit) == 0u) {
                    m2a_bo_release(_fsBufBOs[index]);
                }
                _fsBufBOs[index] = bo;
                _fsBufSlabMask &= ~bit;
            }
            _fsBufOffsets[index] = off;
            _fsBufSizes[index] = (uint64_t)length;
            _fsBufMask |= bit;
            _fsStageBufDirty = YES;
        }
        if (M2A_TRACE_ENABLED()) {
            struct m2a_rp_trace_state *ts = m2a_enc_ensure_trace_state(&_traceState);
            if (ts) {
                struct m2a_bo **tarr = isVertex ? ts->vs_buf_bos : ts->fs_buf_bos;
                uint64_t *toff = isVertex ? ts->vs_buf_offsets : ts->fs_buf_offsets;
                uint64_t *tsz = isVertex ? ts->vs_buf_sizes : ts->fs_buf_sizes;
                uint32_t *tmask = isVertex ? &ts->vs_buf_mask : &ts->fs_buf_mask;
                if (tarr[index]) {
                    m2a_bo_release(tarr[index]);
                }
                tarr[index] = m2a_bo_retain(bo);
                toff[index] = off;
                tsz[index] = (uint64_t)length;
                *tmask |= (1u << index);
            }
        }
    } else {
        m2a_note_transient_oom(_device, st->core_dev, (uint64_t)length, allocSt);
        _encodingFailed = YES;
    }
}

- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    uint64_t t0 = (_profEnc || _bbProf) ? m2a_now_ticks() : 0ULL;
    [self _bindStageBuffer:buffer offset:offset atIndex:index isVertex:YES hasDynStride:NO stride:0u];
    if (t0 > 0ULL) {
        uint64_t t1 = m2a_now_ticks();
        if (t1 > t0) {
            uint64_t dt = t1 - t0;
            if (_profEnc) {
                (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.rp_set_us, dt, memory_order_relaxed);
            }
            if (_bbProf && _commandBuffer) {
                [_commandBuffer _addM2aInTicks:dt];
            }
        }
    }
}

- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index >= 31u) {
        return;
    }
    if (_vbBOs[index]) {
        uint64_t avail = (_vbBOs[index]->logical_size > offset)
                             ? (_vbBOs[index]->logical_size - (uint64_t)offset)
                             : 0ULL;
        _vbOffsets[index] = (uint64_t)offset;
        _vbSizes[index] = (avail > UINT32_MAX) ? UINT32_MAX : (uint32_t)avail;
        _vbDirty = YES;
    }
    if (_vsBufBOs[index]) {
        uint64_t avail = (_vsBufBOs[index]->logical_size > offset)
                             ? (_vsBufBOs[index]->logical_size - (uint64_t)offset)
                             : 0ULL;
        _vsBufOffsets[index] = (uint64_t)offset;
        _vsBufSizes[index] = avail;
        _vsStageBufDirty = YES;
    }
    if (M2A_TRACE_ENABLED() && _traceState && _traceState->vs_buf_bos[index]) {
        uint64_t avail = (_traceState->vs_buf_bos[index]->logical_size > offset)
                             ? (_traceState->vs_buf_bos[index]->logical_size - (uint64_t)offset)
                             : 0ULL;
        _traceState->vs_buf_offsets[index] = (uint64_t)offset;
        _traceState->vs_buf_sizes[index] = avail;
    }
}

- (void)setVertexBuffers:(const id<MTLBuffer> *)buffers
                 offsets:(const NSUInteger *)offsets
               withRange:(NSRange)range {
    if (!buffers) {
        return;
    }
    for (NSUInteger i = 0u; i < range.length; i++) {
        NSUInteger off = offsets ? offsets[i] : 0u;
        [self setVertexBuffer:buffers[i] offset:off atIndex:range.location + i];
    }
}

- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    uint64_t t0 = (_profEnc || _bbProf) ? m2a_now_ticks() : 0ULL;
    [self _bindStageBytes:bytes length:length atIndex:index isVertex:YES hasDynStride:NO stride:0u];
    if (t0 > 0ULL) {
        uint64_t t1 = m2a_now_ticks();
        if (t1 > t0) {
            uint64_t dt = t1 - t0;
            if (_profEnc) {
                (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.rp_set_us, dt, memory_order_relaxed);
            }
            if (_bbProf && _commandBuffer) {
                [_commandBuffer _addM2aInTicks:dt];
            }
        }
    }
}

- (void)setFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    uint64_t t0 = (_profEnc || _bbProf) ? m2a_now_ticks() : 0ULL;
    [self _bindStageBuffer:buffer offset:offset atIndex:index isVertex:NO hasDynStride:NO stride:0u];
    if (t0 > 0ULL) {
        uint64_t t1 = m2a_now_ticks();
        if (t1 > t0) {
            uint64_t dt = t1 - t0;
            if (_profEnc) {
                (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.rp_set_us, dt, memory_order_relaxed);
            }
            if (_bbProf && _commandBuffer) {
                [_commandBuffer _addM2aInTicks:dt];
            }
        }
    }
}

- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index < 31u && _fsBufBOs[index]) {
        uint64_t avail = (_fsBufBOs[index]->logical_size > offset)
                             ? (_fsBufBOs[index]->logical_size - (uint64_t)offset)
                             : 0ULL;
        _fsBufOffsets[index] = (uint64_t)offset;
        _fsBufSizes[index] = avail;
        _fsStageBufDirty = YES;
    }
    if (M2A_TRACE_ENABLED() && index < 31u && _traceState && _traceState->fs_buf_bos[index]) {
        uint64_t avail = (_traceState->fs_buf_bos[index]->logical_size > offset)
                             ? (_traceState->fs_buf_bos[index]->logical_size - (uint64_t)offset)
                             : 0ULL;
        _traceState->fs_buf_offsets[index] = (uint64_t)offset;
        _traceState->fs_buf_sizes[index] = avail;
    }
}

- (void)setFragmentBuffers:(const id<MTLBuffer> *)buffers
                   offsets:(const NSUInteger *)offsets
                 withRange:(NSRange)range {
    if (!buffers) {
        return;
    }
    for (NSUInteger i = 0u; i < range.length; i++) {
        NSUInteger off = offsets ? offsets[i] : 0u;
        [self setFragmentBuffer:buffers[i] offset:off atIndex:range.location + i];
    }
}

- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    uint64_t t0 = (_profEnc || _bbProf) ? m2a_now_ticks() : 0ULL;
    [self _bindStageBytes:bytes length:length atIndex:index isVertex:NO hasDynStride:NO stride:0u];
    if (t0 > 0ULL) {
        uint64_t t1 = m2a_now_ticks();
        if (t1 > t0) {
            uint64_t dt = t1 - t0;
            if (_profEnc) {
                (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.rp_set_us, dt, memory_order_relaxed);
            }
            if (_bbProf && _commandBuffer) {
                [_commandBuffer _addM2aInTicks:dt];
            }
        }
    }
}

- (void)_bindStageTexture:(id<MTLTexture>)texture
                   atIndex:(NSUInteger)index
                    stages:(MTLRenderStages)stages {
    if (index >= 32u) {
        return;
    }
    if (stages == MTLRenderStageFragment && (id)_fsTexs[index] == (id)texture) {
        return;
    }
    if (stages == MTLRenderStageVertex && (id)_vsTexs[index] == (id)texture) {
        return;
    }
    M2ATexture *mtex = m2a_is_m2a_tex(texture) ? (M2ATexture *)texture : nil;
    if (_commandBuffer && texture) {
        m2a_enc_retain_resource(_commandBuffer, _encRetainedCache, texture);
        struct m2a_cmdbuf *coreCB = _coreCB ? _coreCB : [_commandBuffer coreCmdBuf];
        if (mtex && coreCB) {
            if (mtex->_backingBuffer) {
                (void)[mtex->_backingBuffer maybePromoteToHostImportForCmdBuf:coreCB];
                [mtex rebindBackingBufferBO:[mtex->_backingBuffer coreBO] cmdBuf:coreCB];
            }
            struct m2a_bo *tbo = mtex->_bo;
            if (tbo) {
                (void)m2a_cmdbuf_attach_bo(coreCB, tbo);
                if (m2a_bo_needs_host_dcache_sync(tbo)) {
                    [_commandBuffer trackHostImportBO:tbo isWrite:NO];
                }
            }
            if (mtex->_backingBuffer && [mtex->_backingBuffer isMirrored]) {
                [_commandBuffer trackMirroredBuffer:mtex->_backingBuffer];
            }
            [_commandBuffer trackUnalignedIOSurfaceTexture:mtex isWrite:NO];
        }
    }
    uint32_t bit = (1u << (uint32_t)index);
    BOOL changed = NO;
    if ((stages & MTLRenderStageVertex) != 0u || stages == 0u) {
        uint32_t newMask = mtex ? (_vsTexMask | bit) : (_vsTexMask & ~bit);
        if (_vsTexs[index] != mtex || newMask != _vsTexMask) {
            changed = YES;
            if (!_stageObjsRetainedByCB) {
                [_vsTexs[index] release];
                _vsTexs[index] = [mtex retain];
            } else {
                _vsTexs[index] = mtex;
            }
            _vsTexMask = newMask;
        }
    }
    if ((stages & MTLRenderStageFragment) != 0u || stages == 0u) {
        uint32_t newMask = mtex ? (_fsTexMask | bit) : (_fsTexMask & ~bit);
        if (_fsTexs[index] != mtex || newMask != _fsTexMask) {
            changed = YES;
            if (!_stageObjsRetainedByCB) {
                [_fsTexs[index] release];
                _fsTexs[index] = [mtex retain];
            } else {
                _fsTexs[index] = mtex;
            }
            _fsTexMask = newMask;
        }
    }
    if (changed) {
        _stageTexDirty = YES;
        if (!_pipeline || _pipeline->_vsNumImages > 0u) {
            _vsStageBufDirty = YES;
        }
        if (!_pipeline || _pipeline->_fsNumImages > 0u) {
            _fsStageBufDirty = YES;
        }
    }
}

- (void)_bindStageSampler:(id<MTLSamplerState>)sampler
                   atIndex:(NSUInteger)index
                    stages:(MTLRenderStages)stages {
    if (index >= 16u) {
        return;
    }
    if (stages == MTLRenderStageFragment && (id)_fsSamps[index] == (id)sampler) {
        return;
    }
    if (stages == MTLRenderStageVertex && (id)_vsSamps[index] == (id)sampler) {
        return;
    }
    m2a_enc_retain_resource(_commandBuffer, _encRetainedCache, sampler);
    M2ASamplerState *msamp = m2a_is_m2a_samp(sampler) ? (M2ASamplerState *)sampler : nil;
    uint32_t bit = (1u << (uint32_t)index);
    BOOL changed = NO;
    if ((stages & MTLRenderStageVertex) != 0u || stages == 0u) {
        uint32_t newMask = msamp ? (_vsSampMask | bit) : (_vsSampMask & ~bit);
        if (_vsSamps[index] != msamp || newMask != _vsSampMask) {
            changed = YES;
            if (!_stageObjsRetainedByCB) {
                [_vsSamps[index] release];
                _vsSamps[index] = [msamp retain];
            } else {
                _vsSamps[index] = msamp;
            }
            _vsSampMask = newMask;
        }
    }
    if ((stages & MTLRenderStageFragment) != 0u || stages == 0u) {
        uint32_t newMask = msamp ? (_fsSampMask | bit) : (_fsSampMask & ~bit);
        if (_fsSamps[index] != msamp || newMask != _fsSampMask) {
            changed = YES;
            if (!_stageObjsRetainedByCB) {
                [_fsSamps[index] release];
                _fsSamps[index] = [msamp retain];
            } else {
                _fsSamps[index] = msamp;
            }
            _fsSampMask = newMask;
        }
    }
    if (changed) {
        _stageSampDirty = YES;
    }
}

- (void)setVertexTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    [self _bindStageTexture:texture atIndex:index stages:MTLRenderStageVertex];
    if (M2A_TRACE_ENABLED() && index < 32u) {
        struct m2a_rp_trace_state *ts = m2a_enc_ensure_trace_state(&_traceState);
        if (ts) {
            M2ATexture *nt = [texture isKindOfClass:[M2ATexture class]] ? (M2ATexture *)texture : nil;
            if (ts->vs_textures[index] != nt) {
                [ts->vs_textures[index] release];
                ts->vs_textures[index] = [nt retain];
            }
        }
    }
}

- (void)setVertexTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    if (!textures) {
        return;
    }
    for (NSUInteger i = 0u; i < range.length; i++) {
        [self setVertexTexture:textures[i] atIndex:range.location + i];
    }
}

- (void)setFragmentTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    uint64_t t0 = (_profEnc || _bbProf) ? m2a_now_ticks() : 0ULL;
    uint64_t t0Ns = _bbProf ? m2a_now_ns() : 0ULL;
    [self _bindStageTexture:texture atIndex:index stages:MTLRenderStageFragment];
    if (M2A_TRACE_ENABLED() && index < 32u) {
        struct m2a_rp_trace_state *ts = m2a_enc_ensure_trace_state(&_traceState);
        if (ts) {
            M2ATexture *nt = [texture isKindOfClass:[M2ATexture class]] ? (M2ATexture *)texture : nil;
            if (ts->fs_textures[index] != nt) {
                [ts->fs_textures[index] release];
                ts->fs_textures[index] = [nt retain];
            }
        }
    }
    if (t0 > 0ULL) {
        uint64_t t1 = m2a_now_ticks();
        if (t1 > t0) {
            uint64_t dt = t1 - t0;
            if (_profEnc) {
                (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.rp_set_us, dt, memory_order_relaxed);
            }
            if (_bbProf && _commandBuffer) {
                [_commandBuffer _addM2aInTicks:dt];
            }
        }
    }
    if (_bbProf) {
        m2a_plugin_log_bb_stall(_device, "set_tex", t0Ns, (uint64_t)index, 2000ULL);
    }
}

- (void)setFragmentTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    if (!textures) {
        return;
    }
    for (NSUInteger i = 0u; i < range.length; i++) {
        [self setFragmentTexture:textures[i] atIndex:range.location + i];
    }
}

- (void)setFragmentTexture:(id<MTLTexture>)texture
            atTextureIndex:(NSUInteger)textureIndex
              samplerState:(id<MTLSamplerState>)sampler
            atSamplerIndex:(NSUInteger)samplerIndex {
    [self setFragmentTexture:texture atIndex:textureIndex];
    [self setFragmentSamplerState:sampler atIndex:samplerIndex];
}

- (void)setVertexTexture:(id<MTLTexture>)texture
          atTextureIndex:(NSUInteger)textureIndex
            samplerState:(id<MTLSamplerState>)sampler
          atSamplerIndex:(NSUInteger)samplerIndex {
    [self setVertexTexture:texture atIndex:textureIndex];
    [self setVertexSamplerState:sampler atIndex:samplerIndex];
}

- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler
                    lodMinClamp:(float)lodMinClamp
                    lodMaxClamp:(float)lodMaxClamp
                        lodBias:(float)lodBias
                        atIndex:(NSUInteger)index {
    (void)lodMinClamp;
    (void)lodMaxClamp;
    (void)lodBias;
    [self setFragmentSamplerState:sampler atIndex:index];
}

- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler
                  lodMinClamp:(float)lodMinClamp
                  lodMaxClamp:(float)lodMaxClamp
                      lodBias:(float)lodBias
                      atIndex:(NSUInteger)index {
    (void)lodMinClamp;
    (void)lodMaxClamp;
    (void)lodBias;
    [self setVertexSamplerState:sampler atIndex:index];
}

- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    [self _bindStageSampler:sampler atIndex:index stages:MTLRenderStageVertex];
    if (M2A_TRACE_ENABLED() && index < 16u) {
        struct m2a_rp_trace_state *ts = m2a_enc_ensure_trace_state(&_traceState);
        if (ts) {
            M2ASamplerState *ns = [sampler isKindOfClass:[M2ASamplerState class]] ? (M2ASamplerState *)sampler : nil;
            if (ts->vs_samplers[index] != ns) {
                [ts->vs_samplers[index] release];
                ts->vs_samplers[index] = [ns retain];
            }
        }
    }
}

- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    uint64_t t0 = _profEnc ? m2a_now_ticks() : 0ULL;
    [self _bindStageSampler:sampler atIndex:index stages:MTLRenderStageFragment];
    if (M2A_TRACE_ENABLED() && index < 16u) {
        struct m2a_rp_trace_state *ts = m2a_enc_ensure_trace_state(&_traceState);
        if (ts) {
            M2ASamplerState *ns = [sampler isKindOfClass:[M2ASamplerState class]] ? (M2ASamplerState *)sampler : nil;
            if (ts->fs_samplers[index] != ns) {
                [ts->fs_samplers[index] release];
                ts->fs_samplers[index] = [ns retain];
            }
        }
    }
    m2a_prof_record_set_ticks(t0);
}

- (void)setDepthStencilState:(id<MTLDepthStencilState>)depthStencilState {
    m2a_enc_retain_resource(_commandBuffer, _encRetainedCache, depthStencilState);
    if (_depthStencil != (id)depthStencilState) {
        if (!_stageObjsRetainedByCB) {
            [_depthStencil release];
            _depthStencil = [(M2ADepthStencilState *)depthStencilState retain];
        } else {
            _depthStencil = (M2ADepthStencilState *)depthStencilState;
        }
    }
    if (_hwEnc && _depthStencil) {
        const struct a7xx_depth_stencil_cso *ds = [_depthStencil hwDepthStencilCSO];
        if (ds) {
            a7xx_render_bind_depth_stencil(_hwEnc, ds);
        }
        if (_stencilRefSet) {
            a7xx_render_set_stencil_ref(_hwEnc, (uint8_t)(_stencilRefFront & 0xffu),
                                        (uint8_t)(_stencilRefBack & 0xffu));
        }
    }
}

- (void)setViewport:(MTLViewport)viewport {
    [self setViewports:&viewport count:1u];
}

- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count {
    if (!viewports || count == 0u) {
        return;
    }
    uint64_t t0 = _profEnc ? m2a_now_ticks() : 0ULL;
    uint32_t n = (uint32_t)count;
    if (n > M2A_A7XX_MAX_VIEWPORTS) {
        n = M2A_A7XX_MAX_VIEWPORTS;
    }
    BOOL changed = (_vpDesc.viewport_count != n);
    _vpDesc.viewport_count = n;
    for (uint32_t i = 0u; i < n; i++) {
        float nx = (float)viewports[i].originX;
        /* Metal NDC +Y maps to top (originY); convert to Vulkan-convention negative height. */
        float ny = (float)(viewports[i].originY + viewports[i].height);
        float nw = (float)viewports[i].width;
        float nh = -(float)viewports[i].height;
        float nz0 = (float)viewports[i].znear;
        float nz1 = (float)viewports[i].zfar;
        if (!changed &&
            (_vpDesc.viewports[i].x != nx ||
             _vpDesc.viewports[i].y != ny ||
             _vpDesc.viewports[i].width != nw ||
             _vpDesc.viewports[i].height != nh ||
             _vpDesc.viewports[i].min_depth != nz0 ||
             _vpDesc.viewports[i].max_depth != nz1)) {
            changed = YES;
        }
        _vpDesc.viewports[i].x = nx;
        _vpDesc.viewports[i].y = ny;
        _vpDesc.viewports[i].width = nw;
        _vpDesc.viewports[i].height = nh;
        _vpDesc.viewports[i].min_depth = nz0;
        _vpDesc.viewports[i].max_depth = nz1;
    }
    if (changed) {
        _vpDirty = YES;
    }
    m2a_prof_record_set_ticks(t0);
}

- (void)setScissorRect:(MTLScissorRect)rect {
    [self setScissorRects:&rect count:1u];
}

- (void)setScissorRects:(const MTLScissorRect *)scissorRects count:(NSUInteger)count {
    if (!scissorRects || count == 0u) {
        return;
    }
    uint64_t t0 = _profEnc ? m2a_now_ticks() : 0ULL;
    uint32_t n = (uint32_t)count;
    if (n > M2A_A7XX_MAX_VIEWPORTS) {
        n = M2A_A7XX_MAX_VIEWPORTS;
    }
    BOOL changed = NO;
    for (uint32_t i = 0u; i < n; i++) {
        uint32_t sx = (uint32_t)scissorRects[i].x;
        uint32_t sy = (uint32_t)scissorRects[i].y;
        uint32_t sw = (uint32_t)scissorRects[i].width;
        uint32_t sh = (uint32_t)scissorRects[i].height;
        if (!changed &&
            (_vpDesc.scissors[i].x != sx ||
             _vpDesc.scissors[i].y != sy ||
             _vpDesc.scissors[i].width != sw ||
             _vpDesc.scissors[i].height != sh)) {
            changed = YES;
        }
        _vpDesc.scissors[i].x = sx;
        _vpDesc.scissors[i].y = sy;
        _vpDesc.scissors[i].width = sw;
        _vpDesc.scissors[i].height = sh;
    }
    if (changed) {
        _vpDirty = YES;
    }
    m2a_prof_record_set_ticks(t0);
}

- (void)setCullMode:(MTLCullMode)cullMode {
    if (cullMode == MTLCullModeFront) {
        _rastDesc.cull_mode = A7XX_CULL_FRONT;
    } else if (cullMode == MTLCullModeBack) {
        _rastDesc.cull_mode = A7XX_CULL_BACK;
    } else {
        _rastDesc.cull_mode = A7XX_CULL_NONE;
    }
    _rastIsDefault = NO;
    _rastDirty = YES;
}

- (void)setFrontFacingWinding:(MTLWinding)frontFacingWinding {
    _rastDesc.front_cw = (frontFacingWinding == MTLWindingClockwise);
    _rastIsDefault = NO;
    _rastDirty = YES;
}

- (void)setTriangleFillMode:(MTLTriangleFillMode)fillMode {
    _rastDesc.polygon_mode = (fillMode == MTLTriangleFillModeLines) ? A7XX_POLY_LINE : A7XX_POLY_FILL;
    _rastIsDefault = NO;
    _rastDirty = YES;
}

- (void)setDepthBias:(float)depthBias slopeScale:(float)slopeScale clamp:(float)clamp {
    _rastDesc.depth_bias_enable = (depthBias != 0.0f || slopeScale != 0.0f);
    _depthBias = depthBias;
    _depthBiasSlope = slopeScale;
    _depthBiasClamp = clamp;
    _rastIsDefault = NO;
    _rastDirty = YES;
}

- (void)setDepthClipMode:(MTLDepthClipMode)depthClipMode {
    _rastDesc.depth_clip_enable = (depthClipMode == MTLDepthClipModeClip);
    _rastDesc.depth_clamp_enable = (depthClipMode == MTLDepthClipModeClamp);
    _vpDesc.depth_clamp_enable = _rastDesc.depth_clamp_enable;
    _rastIsDefault = NO;
    _rastDirty = YES;
    _vpDirty = YES;
}

- (void)setBlendColorRed:(float)red green:(float)green blue:(float)blue alpha:(float)alpha {
    _blendColor[0] = red;
    _blendColor[1] = green;
    _blendColor[2] = blue;
    _blendColor[3] = alpha;
    _blendColorSet = YES;
    if (_hwEnc && _hwEnc->active) {
        a7xx_render_set_blend_constants(_hwEnc, red, green, blue, alpha);
    }
}

- (void)setStencilReferenceValue:(uint32_t)referenceValue {
    _stencilRefFront = referenceValue;
    _stencilRefBack = referenceValue;
    _stencilRefSet = YES;
    if (_hwEnc && _hwEnc->active) {
        a7xx_render_set_stencil_ref(_hwEnc, (uint8_t)(_stencilRefFront & 0xffu),
                                    (uint8_t)(_stencilRefBack & 0xffu));
    }
}
- (void)setStencilFrontReferenceValue:(uint32_t)frontReferenceValue
                   backReferenceValue:(uint32_t)backReferenceValue {
    _stencilRefFront = frontReferenceValue;
    _stencilRefBack = backReferenceValue;
    _stencilRefSet = YES;
    if (_hwEnc && _hwEnc->active) {
        a7xx_render_set_stencil_ref(_hwEnc, (uint8_t)(_stencilRefFront & 0xffu),
                                    (uint8_t)(_stencilRefBack & 0xffu));
    }
}
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset {
    (void)mode;
    (void)offset;
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount {
    [self drawPrimitives:primitiveType vertexStart:vertexStart vertexCount:vertexCount instanceCount:1u];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount
         instanceCount:(NSUInteger)instanceCount {
    [self drawPrimitives:primitiveType
             vertexStart:vertexStart
             vertexCount:vertexCount
           instanceCount:instanceCount
            baseInstance:0u];
}

static enum a7xx_prim_type m2a_prim_type_from_mtl(MTLPrimitiveType pt) {
    switch (pt) {
    case MTLPrimitiveTypePoint:         return A7XX_PRIM_POINTLIST;
    case MTLPrimitiveTypeLine:          return A7XX_PRIM_LINELIST;
    case MTLPrimitiveTypeLineStrip:     return A7XX_PRIM_LINESTRIP;
    case MTLPrimitiveTypeTriangleStrip: return A7XX_PRIM_TRISTRIP;
    case MTLPrimitiveTypeTriangle:
    default:                            return A7XX_PRIM_TRILIST;
    }
}

- (void)_traceRecordDrawIndexed:(BOOL)isIndexed
                   primitiveType:(MTLPrimitiveType)primitiveType
                       indexType:(enum a7xx_index_size)indexType
                         indexBO:(struct m2a_bo *)indexBO
                     indexOffset:(uint64_t)indexOffset
                      indexCount:(uint32_t)indexCount
                     vertexStart:(uint32_t)vertexStart
                     vertexCount:(uint32_t)vertexCount
                   instanceCount:(uint32_t)instanceCount
                      baseVertex:(int32_t)baseVertex
                    baseInstance:(uint32_t)baseInstance {
    struct m2a_cb_recorder *rec = _commandBuffer ? [_commandBuffer traceRecorder] : NULL;
    struct m2a_rp_trace_state *ts = _traceState;
    if (!rec || !ts || !ts->has_rp) {
        return;
    }

    struct m2a_trace_draw_rec dr;
    memset(&dr, 0, sizeof(dr));
    dr.vs_idx = _pipeline ? m2a_trace_add_mtl_fn(rec, [_pipeline vertexFunction], M2A_SHADER_STAGE_VERTEX)
                          : UINT32_MAX;
    dr.fs_idx = _pipeline ? m2a_trace_add_mtl_fn(rec, [_pipeline fragmentFunction], M2A_SHADER_STAGE_FRAGMENT)
                          : UINT32_MAX;
    dr.prim_type = (uint32_t)m2a_prim_type_from_mtl(primitiveType);
    dr.pipeline_samples = _pipeline ? [_pipeline pipelineSamples] : 1u;
    if (_pipeline) {
        dr.mrt_count = [_pipeline mrtCount];
        const enum a7xx_pixel_format *mf = [_pipeline mrtFormats];
        for (uint32_t m = 0u; m < dr.mrt_count && m < M2A_CB_TRACE_MAX_MRTS; m++) {
            dr.mrt_formats[m] = (uint32_t)mf[m];
        }
    } else {
        dr.mrt_count = _passDesc.color_count;
        for (uint32_t m = 0u; m < dr.mrt_count && m < M2A_CB_TRACE_MAX_MRTS; m++) {
            dr.mrt_formats[m] = (uint32_t)_passDesc.colors[m].format;
        }
    }
    dr.blend = _pipeline ? [_pipeline hwBlendDesc] : NULL;
    dr.ds = _depthStencil ? [_depthStencil hwDepthStencilDesc] : NULL;
    dr.rast = &_rastDesc;
    dr.vi = _pipeline ? [_pipeline hwVertexInputDesc] : NULL;
    dr.vp = &_vpDesc;
    dr.depth_bias = _depthBias;
    dr.depth_bias_slope = _depthBiasSlope;
    dr.depth_bias_clamp = _depthBiasClamp;
    dr.stencil_ref_front = _stencilRefFront;
    dr.stencil_ref_back = _stencilRefBack;
    dr.is_indexed = isIndexed ? true : false;
    dr.index_type = (uint32_t)indexType;
    dr.index_count = indexCount;
    dr.instance_count = instanceCount;
    dr.vertex_count = vertexCount;
    dr.vertex_start = vertexStart;
    dr.index_offset = (uint32_t)indexOffset;
    dr.base_vertex = baseVertex;
    dr.base_instance = baseInstance;
    dr.index_buf_idx = UINT32_MAX;

    if (isIndexed && indexBO) {
        uint64_t avail = (indexBO->logical_size > indexOffset)
                             ? (indexBO->logical_size - indexOffset)
                             : 0ULL;
        uint32_t origSz = (avail > UINT32_MAX) ? UINT32_MAX : (uint32_t)avail;
        const void *ptr = m2a_bo_cpu_map(indexBO);
        const void *slicePtr = ptr ? (const uint8_t *)ptr + indexOffset : NULL;
        dr.index_buf_idx = m2a_cb_recorder_add_buffer_snap(rec, indexBO, indexOffset,
                                                           slicePtr, origSz, origSz);
    }

    uint32_t opIdx = m2a_cb_recorder_begin_draw(rec, ts->rp_idx, &dr);
    if (opIdx == UINT32_MAX) {
        return;
    }

#ifdef M2A_ENABLE_COMPILER
    if (M2A_TRACE_ENABLED() && ts->rp_idx == 0u && opIdx < 6u &&
        m2a_trace_get_mode() == M2A_TRACE_OUT_LOG_ALL) {
        struct m2a_plugin_device_state *devSt = m2a_plugin_device_state_for(_device);
        if (devSt && devSt->core_dev) {
            M2AFunction *fsFn = _pipeline ? [_pipeline fragmentFunction] : nil;
            const struct m2a_shader_bin *fb = fsFn ? [fsFn compiledBin] : NULL;
            const struct a7xx_graphics_pipeline *hp = _pipeline ? [_pipeline hwPipeline] : NULL;
            const struct a7xx_blend_desc *bd = _pipeline ? [_pipeline hwBlendDesc] : NULL;
            const struct a7xx_depth_stencil_desc *dsd =
                _depthStencil ? [_depthStencil hwDepthStencilDesc] : NULL;
            uint64_t fclo = 0ULL;
            uint64_t fchi = 0ULL;
            uint32_t fcc = fsFn ? [fsFn fcCount] : 0u;
            const struct m2a_fc_value *fcs = fsFn ? [fsFn fcValues] : NULL;
            if (fcs && fcc > 0u) {
                fclo = fcs[0].bits_lo;
                fchi = fcs[0].bits_hi;
                for (uint32_t k = 0u; k < fcc; k++) {
                    if (fcs[k].index == 0u) {
                        fclo = fcs[k].bits_lo;
                        fchi = fcs[k].bits_hi;
                        break;
                    }
                }
            }
            const char *fsName = (fsFn && [fsFn name] && [[fsFn name] UTF8String])
                                     ? [[fsFn name] UTF8String]
                                     : "-";
            uint32_t ib2_dw = (_hwEnc && _hwEnc->use_gmem) ? m2a_cs_dwords(&_hwEnc->draw_cs) : 0u;
            char line[128];
            snprintf(line, sizeof(line),
                     "M2A_D%uA fs=%.24s fc=%llx:%llx ic=%u dw=%u fb=%u lz=%u ps=%u",
                     (unsigned)opIdx, fsName,
                     (unsigned long long)fclo, (unsigned long long)fchi,
                     (unsigned)(isIndexed ? indexCount : vertexCount),
                     (unsigned)ib2_dw,
                     fb ? (unsigned)fb->uses_fbfetch : 0u,
                     hp ? (unsigned)hp->fs_force_late_z : 0u,
                     fb ? (unsigned)fb->per_samp : 0u);
            m2a_device_send_log_note(devSt->core_dev, line);
            snprintf(line, sizeof(line),
                     "M2A_D%uB r=%u/%u cl=%u il=%u in=%u fm=%x wp=%u hk=%u wm=%x%x%x z=%u%u",
                     (unsigned)opIdx,
                     fb ? (unsigned)fb->full_regs : 0u,
                     fb ? (unsigned)fb->half_regs : 0u,
                     fb ? (unsigned)fb->constlen : 0u,
                     fb ? (unsigned)((fb->code_bytes + 127u) / 128u) : 0u,
                     fb ? (unsigned)fb->inputs_count : 0u,
                     fb ? (unsigned)fb->fragcoord_compmask : 0u,
                     fb ? (unsigned)fb->writes_pos : 0u,
                     fb ? (unsigned)fb->has_kill : 0u,
                     bd ? (unsigned)(bd->attachments[0].write_mask_none ? 0u : bd->attachments[0].write_mask) : 0xfu,
                     bd ? (unsigned)(bd->attachments[1].write_mask_none ? 0u : bd->attachments[1].write_mask) : 0xfu,
                     bd ? (unsigned)(bd->attachments[2].write_mask_none ? 0u : bd->attachments[2].write_mask) : 0xfu,
                     dsd ? (unsigned)dsd->depth_test_enable : 0u,
                     dsd ? (unsigned)dsd->depth_write_enable : 0u);
            m2a_device_send_log_note(devSt->core_dev, line);
        }
    }
#endif

    for (uint32_t s = 0u; s < 31u; s++) {
        if ((ts->vs_buf_mask & (1u << s)) != 0u && ts->vs_buf_bos[s]) {
            uint64_t off = ts->vs_buf_offsets[s];
            uint32_t sz = (ts->vs_buf_sizes[s] > UINT32_MAX) ? UINT32_MAX : (uint32_t)ts->vs_buf_sizes[s];
            uint32_t stride = (_vbMask & (1u << s)) ? _vbStrides[s] : 0u;
            const void *ptr = m2a_bo_cpu_map(ts->vs_buf_bos[s]);
            const void *slicePtr = (ptr && off <= ts->vs_buf_bos[s]->logical_size)
                                       ? (const uint8_t *)ptr + off
                                       : NULL;
            uint32_t snapIdx = m2a_cb_recorder_add_buffer_snap(rec, ts->vs_buf_bos[s], off,
                                                               slicePtr, sz, sz);
            m2a_cb_recorder_draw_bind_buf(rec, opIdx, M2A_TRACE_STAGE_VS, s, sz,
                                          stride, (uint32_t)off, snapIdx);
        }
        if ((ts->fs_buf_mask & (1u << s)) != 0u && ts->fs_buf_bos[s]) {
            uint64_t off = ts->fs_buf_offsets[s];
            uint32_t sz = (ts->fs_buf_sizes[s] > UINT32_MAX) ? UINT32_MAX : (uint32_t)ts->fs_buf_sizes[s];
            const void *ptr = m2a_bo_cpu_map(ts->fs_buf_bos[s]);
            const void *slicePtr = (ptr && off <= ts->fs_buf_bos[s]->logical_size)
                                       ? (const uint8_t *)ptr + off
                                       : NULL;
            uint32_t snapIdx = m2a_cb_recorder_add_buffer_snap(rec, ts->fs_buf_bos[s], off,
                                                               slicePtr, sz, sz);
            m2a_cb_recorder_draw_bind_buf(rec, opIdx, M2A_TRACE_STAGE_FS, s, sz,
                                          0u, (uint32_t)off, snapIdx);
        }
    }

    for (uint32_t t = 0u; t < 32u; t++) {
        if (ts->vs_textures[t]) {
            M2ATexture *tx = ts->vs_textures[t];
            struct m2a_trace_texture_desc td;
            memset(&td, 0, sizeof(td));
            td.width = (uint32_t)[tx width];
            td.height = (uint32_t)[tx height];
            td.depth = (uint32_t)[tx depth];
            td.format = (uint32_t)[tx hwPixelFormat];
            td.mip_levels = (uint32_t)[tx mipmapLevelCount];
            td.sample_count = [tx sampleCount] ? (uint32_t)[tx sampleCount] : 1u;
            td.usage = (uint32_t)[tx usage];
            td.tex_type = (uint32_t)[tx textureType];
            td.array_layers = ([tx hwLayout] ? [tx hwLayout]->array_layers : (uint32_t)[tx arrayLength]);
            td.pitch = (uint32_t)[tx bufferBytesPerRow];
            td.ubwc = ([tx hwLayout] && [tx hwLayout]->ubwc_enabled) ? 1u : 0u;
            uint32_t tidx = m2a_cb_recorder_add_texture(rec, tx, &td, NULL);
            m2a_cb_recorder_draw_bind_tex(rec, opIdx, M2A_TRACE_STAGE_VS, t, tidx);
        }
        if (ts->fs_textures[t]) {
            M2ATexture *tx = ts->fs_textures[t];
            struct m2a_trace_texture_desc td;
            memset(&td, 0, sizeof(td));
            td.width = (uint32_t)[tx width];
            td.height = (uint32_t)[tx height];
            td.depth = (uint32_t)[tx depth];
            td.format = (uint32_t)[tx hwPixelFormat];
            td.mip_levels = (uint32_t)[tx mipmapLevelCount];
            td.sample_count = [tx sampleCount] ? (uint32_t)[tx sampleCount] : 1u;
            td.usage = (uint32_t)[tx usage];
            td.tex_type = (uint32_t)[tx textureType];
            td.array_layers = ([tx hwLayout] ? [tx hwLayout]->array_layers : (uint32_t)[tx arrayLength]);
            td.pitch = (uint32_t)[tx bufferBytesPerRow];
            td.ubwc = ([tx hwLayout] && [tx hwLayout]->ubwc_enabled) ? 1u : 0u;
            uint32_t tidx = m2a_cb_recorder_add_texture(rec, tx, &td, NULL);
            m2a_cb_recorder_draw_bind_tex(rec, opIdx, M2A_TRACE_STAGE_FS, t, tidx);
        }
    }

    for (uint32_t sp = 0u; sp < 16u; sp++) {
        if (ts->vs_samplers[sp]) {
            uint32_t sidx = m2a_cb_recorder_add_sampler(rec, [ts->vs_samplers[sp] hwSamplerDesc]);
            m2a_cb_recorder_draw_bind_samp(rec, opIdx, M2A_TRACE_STAGE_VS, sp, sidx);
        }
        if (ts->fs_samplers[sp]) {
            uint32_t sidx = m2a_cb_recorder_add_sampler(rec, [ts->fs_samplers[sp] hwSamplerDesc]);
            m2a_cb_recorder_draw_bind_samp(rec, opIdx, M2A_TRACE_STAGE_FS, sp, sidx);
        }
    }
}

- (void)_recordG24DrawStats:(uint32_t)vc primType:(MTLPrimitiveType)pt {
    if (!_g24Track || !_pipeline) {
        return;
    }
    if (!_g24D0Recorded) {
        _g24D0Recorded = YES;
        const struct a7xx_graphics_pipeline *hp = [_pipeline hwPipeline];
        const struct a7xx_blend_desc *bd = [_pipeline hwBlendDesc];
        _g24D0L0 = (_passDesc.color_count > 0u) ? (uint8_t)_passDesc.colors[0].load_op : 0u;
        _g24D0F1 = (_passDesc.color_count > 1u) ? (uint8_t)_passDesc.colors[1].format : 0u;
        _g24D0Ios = (_colorIosMask & 1u) ? 1u : 0u;
        if (_passDesc.color_count > 0u) {
            const struct a7xx_tex_layout *l0 = _passDesc.colors[0].layout;
            _g24D0Tm = l0 ? (uint8_t)l0->tile_mode : 0u;
            _g24D0Ub = (l0 && l0->ubwc_enabled) ? 1u : 0u;
            _g24D0Pitch = l0 ? l0->pitch0 : _passDesc.colors[0].pitch;
        }
        _g24D0Fb = (hp && hp->uses_fb_fetch) ? 1u : 0u;
        _g24D0Kill = (hp && hp->fs_has_kill) ? 1u : 0u;
        if (bd && bd->mrt_count > 0u) {
            _g24D0Bl = bd->attachments[0].blend_enable ? 1u : 0u;
            _g24D0Wm = bd->attachments[0].write_mask_none ? 0u : (bd->attachments[0].write_mask & 0xfu);
        } else {
            _g24D0Bl = 0u;
            _g24D0Wm = 0xfu;
        }
        BOOL fullSc = (_vpDesc.viewport_count == 0u) ||
                      (_vpDesc.scissors[0].x == 0u && _vpDesc.scissors[0].y == 0u &&
                       _vpDesc.scissors[0].width >= _passDesc.width &&
                       _vpDesc.scissors[0].height >= _passDesc.height);
        _g24D0Sc = fullSc ? 1u : 0u;
        _g24D0Pt = (uint8_t)pt;
        const struct a7xx_vertex_input_desc *vid = [_pipeline hwVertexInputDesc];
        _g24D0Va = vid ? (uint8_t)vid->attrib_count : 0u;
        _g24D0Af = (vid && vid->attrib_count > 0u) ? (uint8_t)vid->attribs[0].format : 0u;
        _g24D0As = (vid && vid->binding_count > 0u) ? (uint8_t)(vid->bindings[0].stride & 0xffu) : 0u;
        _g24D0VbMask = (uint16_t)(_vbMask & 0xffffu);
        _g24D0HasFloats = 0u;
        _g24D0VbIdx = 0xffu;
        _g24D0VbSz = 0u;
        _g24D0Stride = 0u;
        _g24D0Vb2Sz = 0u;
        memset(_g24D0Floats, 0, sizeof(_g24D0Floats));
        memset(_g24D0Vb2, 0, sizeof(_g24D0Vb2));
        if (vid && vid->attrib_count > 0u) {
            uint32_t b0 = vid->attribs[0].binding;
            int8_t mtlB = -1;
            for (int8_t m = 0; m < 31; m++) {
                if ([_pipeline vfdSlotForMtlBufferIndex:(NSUInteger)m] == (int8_t)b0) {
                    mtlB = m;
                    break;
                }
            }
            if (mtlB >= 0) {
                uint32_t st0 = ((_vbDynStrideMask & (1u << mtlB)) != 0u && _vbStrides[mtlB] > 0u)
                                   ? _vbStrides[mtlB]
                                   : vid->bindings[b0].stride;
                _g24D0Stride = (st0 > 255u) ? 255u : (uint8_t)st0;
            }
        }
        if ((_vbMask & (1u << 2)) != 0u && _vbBOs[2] != NULL && _vbSizes[2] >= 16u) {
            const uint8_t *base2 = (const uint8_t *)m2a_bo_cpu_map(_vbBOs[2]);
            if (base2 != NULL && _vbOffsets[2] + 16ULL <= _vbBOs[2]->alloc_size) {
                _g24D0Vb2Sz = _vbSizes[2];
                uint64_t avail2 = _vbBOs[2]->alloc_size - _vbOffsets[2];
                uint32_t n2 = 4u;
                if (avail2 >= 64ULL && _vbSizes[2] >= 64u) {
                    n2 = 16u;
                } else if (avail2 >= 32ULL && _vbSizes[2] >= 32u) {
                    n2 = 8u;
                }
                memcpy(_g24D0Vb2, base2 + _vbOffsets[2], n2 * sizeof(float));
            }
        }
        for (uint32_t b = 0u; b < 16u; b++) {
            if ((_vbMask & (1u << b)) != 0u && _vbBOs[b] != NULL && _vbSizes[b] >= 16u) {
                const uint8_t *base = (const uint8_t *)m2a_bo_cpu_map(_vbBOs[b]);
                if (base != NULL && _vbOffsets[b] + 16ULL <= _vbBOs[b]->alloc_size) {
                    _g24D0VbIdx = (uint8_t)b;
                    _g24D0VbSz = _vbSizes[b];
                    uint32_t nFloats = (_vbOffsets[b] + 32ULL <= _vbBOs[b]->alloc_size &&
                                        _vbSizes[b] >= 32u) ? 8u : 4u;
                    memcpy(_g24D0Floats, base + _vbOffsets[b], nFloats * sizeof(float));
                    _g24D0HasFloats = (uint8_t)nFloats;
                    break;
                }
            }
        }
        _g24D0Vc = vc;
        if (_pipeline) {
            if (_pipeline->_fsNameBuf[0]) {
                snprintf(_g24D0Fn, sizeof(_g24D0Fn), "%s", _pipeline->_fsNameBuf);
            }
            if (_pipeline->_vsNameBuf[0]) {
                snprintf(_g24D0Vfn, sizeof(_g24D0Vfn), "%s", _pipeline->_vsNameBuf);
            }
        }
    }
    if (_g24LastPso != _pipeline) {
        _g24LastPso = _pipeline;
        _g24PipeSwitches++;
        _g24LastIsS64 = 0u;
        _g24LastIsEp = 0u;
        _g24LastHasPvt = 0u;
        _g24LastCodeBytes = 0u;
        _g24LastFn[0] = '\0';
        if (_pipeline) {
            if (_pipeline->_fsNameBuf[0]) {
                snprintf(_g24LastFn, sizeof(_g24LastFn), "%s", _pipeline->_fsNameBuf);
            }
            _g24LastCodeBytes = _pipeline->_fsCodeBytes;
            uint32_t fr = (uint32_t)_pipeline->_fsFullRegs;
            uint32_t hr = (uint32_t)_pipeline->_fsHalfRegs;
            uint32_t pvt = _pipeline->_fsPvtBytes;
            uint32_t code = _pipeline->_fsCodeBytes;
            uint8_t flags = _pipeline->_fsMetaFlags;
            if (code > 0u || pvt > 0u || fr > 0u || hr > 0u) {
                if (fr > _g24MaxFr) _g24MaxFr = fr;
                if (hr > _g24MaxHr) _g24MaxHr = hr;
                if (pvt > 0u) _g24LastHasPvt = 1u;
                if ((flags & 1u) == 0u) _g24LastIsS64 = 1u;
                if ((flags & 2u) != 0u) _g24LastIsEp = 1u;
                if ((flags & 4u) != 0u && !_g24FbFn[0] && _pipeline->_fsNameBuf[0]) {
                    snprintf(_g24FbFn, sizeof(_g24FbFn), "%s", _pipeline->_fsNameBuf);
                }
                if (pvt > _g24MaxPvt || (_g24MaxPvt == 0u && code > _g24MaxCode)) {
                    if (pvt > _g24MaxPvt) _g24MaxPvt = pvt;
                    if (code > _g24MaxCode) _g24MaxCode = code;
                    if (_pipeline->_fsNameBuf[0]) {
                        snprintf(_g24TopFn, sizeof(_g24TopFn), "%s", _pipeline->_fsNameBuf);
                    }
                    uint8_t stxCnt = 0u, stxLin = 0u, stxUbwc = 0u, stxIos = 0u;
                    uint8_t ltxSlot = 0u, ltxFmt = 0u, ltxSm = 0u, ltxBuf = 0u;
                    uint16_t ltxU = 0u;
                    uint32_t ltxW = 0u, ltxH = 0u;
                    uint32_t tm = _fsTexMask;
                    while (tm != 0u) {
                        uint32_t s = (uint32_t)__builtin_ctz(tm);
                        tm &= (tm - 1u);
                        M2ATexture *tx = (s < 32u) ? _fsTexs[s] : nil;
                        if (tx) {
                            stxCnt++;
                            if (tx->_iosurface != NULL) {
                                stxIos++;
                            }
                            struct m2a_bo *shBO = NULL;
                            struct a7xx_tex_layout shLay;
                            if (_devState && m2a_bb_shadow_lookup_tex(_devState, tx, &shBO, &shLay, NULL)) {
                                stxUbwc++;
                            } else if (tx->_hasHwLayout) {
                                if (tx->_hwLayout.tile_mode == A7XX_TILE_LINEAR) {
                                    stxLin++;
                                    if (ltxW == 0u && tx->_iosurface == NULL) {
                                        ltxSlot = (uint8_t)s;
                                        ltxW = (uint32_t)tx->_width;
                                        ltxH = (uint32_t)tx->_height;
                                        ltxFmt = (uint8_t)tx->_hwFormat;
                                        ltxSm = (uint8_t)[tx storageMode];
                                        ltxU = (uint16_t)tx->_usage;
                                        ltxBuf = (tx->_backingBuffer != nil) ? 1u : 0u;
                                    }
                                }
                                if (tx->_hwLayout.ubwc_enabled) {
                                    stxUbwc++;
                                }
                            }
                        }
                    }
                    _g24StxCnt = stxCnt;
                    _g24StxLin = stxLin;
                    _g24StxUbwc = stxUbwc;
                    _g24StxIos = stxIos;
                    _g24LtxSlot = ltxSlot;
                    _g24LtxFmt = ltxFmt;
                    _g24LtxSm = ltxSm;
                    _g24LtxBuf = ltxBuf;
                    _g24LtxU = ltxU;
                    _g24LtxW = ltxW;
                    _g24LtxH = ltxH;
                } else if (code > _g24MaxCode) {
                    _g24MaxCode = code;
                }
            }
        }
    }
    _g24PvtDraws += _g24LastHasPvt;
    _g24S64Draws += _g24LastIsS64;
    _g24EpDraws += _g24LastIsEp;
    if (_shHistActive) {
        uint32_t sw = (_vpDesc.viewport_count > 0u && _vpDesc.scissors[0].width > 0u)
                          ? _vpDesc.scissors[0].width
                          : _passDesc.width;
        uint32_t sh = (_vpDesc.viewport_count > 0u && _vpDesc.scissors[0].height > 0u)
                          ? _vpDesc.scissors[0].height
                          : _passDesc.height;
        if (sw > _passDesc.width && _passDesc.width > 0u) sw = _passDesc.width;
        if (sh > _passDesc.height && _passDesc.height > 0u) sh = _passDesc.height;
        uint32_t drawKpx = (uint32_t)(((uint64_t)sw * (uint64_t)sh) / 1000ULL);
        if (drawKpx == 0u) drawKpx = 1u;
        uint32_t instUnits = (_g24LastCodeBytes + 127u) >> 7;
        if (instUnits == 0u) instUnits = 1u;
        uint64_t drawWork = (uint64_t)drawKpx * (uint64_t)instUnits;
        int matchIdx = -1;
        for (uint8_t hi = 0u; hi < _shHistCnt && hi < 4u; hi++) {
            if (strncmp(_shHist[hi].fn, _g24LastFn, 12u) == 0) {
                matchIdx = (int)hi;
                break;
            }
        }
        if (matchIdx >= 0) {
            if (_shHist[matchIdx].draws < UINT16_MAX) _shHist[matchIdx].draws++;
            if (_g24LastIsEp && _shHist[matchIdx].ep < UINT16_MAX) _shHist[matchIdx].ep++;
            _shHist[matchIdx].kpx += drawKpx;
            _shHist[matchIdx].work += drawWork;
        } else {
            uint8_t dstIdx = 0u;
            if (_shHistCnt < 4u) {
                dstIdx = _shHistCnt++;
            } else {
                uint64_t minWork = _shHist[0].work;
                for (uint8_t hi = 1u; hi < 4u; hi++) {
                    if (_shHist[hi].work < minWork) {
                        minWork = _shHist[hi].work;
                        dstIdx = hi;
                    }
                }
                if (drawWork <= minWork) {
                    return;
                }
            }
            memset(&_shHist[dstIdx], 0, sizeof(_shHist[dstIdx]));
            snprintf(_shHist[dstIdx].fn, sizeof(_shHist[dstIdx].fn), "%.12s", _g24LastFn);
            _shHist[dstIdx].draws = 1u;
            _shHist[dstIdx].ep = _g24LastIsEp ? 1u : 0u;
            _shHist[dstIdx].code_kb = (uint16_t)((_g24LastCodeBytes + 512u) >> 10);
            _shHist[dstIdx].kpx = drawKpx;
            _shHist[dstIdx].work = drawWork;
        }
    }
}

- (void)_noteSysmemClearDraw:(uint32_t)vc
                    primType:(MTLPrimitiveType)pt
                     indexed:(BOOL)ix
                     indexBO:(struct m2a_bo *)ibo
                   indexSize:(enum a7xx_index_size)isz
                 indexOffset:(uint64_t)indexOffset
                  baseVertex:(int32_t)baseVertex
                 vertexStart:(uint32_t)vstart {
    if (_c3D0Recorded || !_hwEnc || !_hwEnc->active ||
        _passDesc.color_count == 0u || _passDesc.colors[0].load_op != A7XX_LOAD_CLEAR ||
        !_pipeline || !m2a_is_backboardd()) {
        return;
    }
    _c3D0Recorded = YES;
    static atomic_uint_fast32_t s_c3_snap_sample = 0u;
    if ((atomic_fetch_add_explicit(&s_c3_snap_sample, 1u, memory_order_relaxed) & 63u) != 0u) {
        return;
    }
    _c3D0SnapSampled = YES;
    const struct a7xx_blend_desc *bd = [_pipeline hwBlendDesc];
    const struct a7xx_graphics_pipeline *hp = [_pipeline hwPipeline];
    _c3D0Vc = vc;
    _c3D0Vbm = _vbMask;
    _c3D0St = 0u;
    memset(_c3D0Fl, 0, sizeof(_c3D0Fl));
    _c3D0Bl = (bd && bd->mrt_count > 0u && bd->attachments[0].blend_enable) ? 1u : 0u;
    _c3D0Wm = (bd && bd->mrt_count > 0u)
                  ? (bd->attachments[0].write_mask_none ? 0u : (bd->attachments[0].write_mask & 0xfu))
                  : 0xfu;
    _c3D0Kill = (hp && hp->fs_has_kill) ? 1u : 0u;
    _c3D0Sc = (_vpDesc.viewport_count == 0u ||
               (_vpDesc.scissors[0].x == 0u && _vpDesc.scissors[0].y == 0u &&
                _vpDesc.scissors[0].width >= _passDesc.width &&
                _vpDesc.scissors[0].height >= _passDesc.height)) ? 1u : 0u;
    _c3D0Pt = (uint8_t)pt;
    _c3D0Ix = ix ? 1u : 0u;
    const struct a7xx_vertex_input_desc *vid = [_pipeline hwVertexInputDesc];
    if (vid && vid->attrib_count > 0u) {
        uint32_t bind0 = vid->attribs[0].binding;
        if (bind0 < vid->binding_count) {
            int8_t mtlB = _pipeline->_vsCoverChecked ? _pipeline->_attrib0MtlB : -1;
            if (mtlB < 0) {
                for (int8_t b = 0; b < 31; b++) {
                    if ([_pipeline vfdSlotForMtlBufferIndex:(NSUInteger)b] == (int8_t)bind0) {
                        mtlB = b;
                        break;
                    }
                }
            }
            if (mtlB >= 0 && (_vbMask & (1u << mtlB)) != 0u && _vbBOs[mtlB] != NULL) {
                uint32_t stride = ((_vbDynStrideMask & (1u << mtlB)) != 0u && _vbStrides[mtlB] > 0u)
                                      ? _vbStrides[mtlB]
                                      : vid->bindings[bind0].stride;
                _c3D0St = (stride > 255u) ? 255u : (uint8_t)stride;
                const uint8_t *base = (const uint8_t *)m2a_bo_cpu_map(_vbBOs[mtlB]);
                const uint8_t *idxBase = (ibo != NULL) ? (const uint8_t *)m2a_bo_cpu_map(ibo) : NULL;
                uint32_t elemBytes = (isz == A7XX_INDEX_32) ? 4u : 2u;
                if (base && stride >= 16u && (!ibo || (idxBase && indexOffset + 2ULL * elemBytes <= ibo->alloc_size))) {
                    for (uint32_t k = 0u; k < 2u; k++) {
                        int64_t vidx = 0;
                        if (ibo != NULL) {
                            uint32_t rawIdx = 0u;
                            if (isz == A7XX_INDEX_32) {
                                memcpy(&rawIdx, idxBase + indexOffset + (uint64_t)k * 4ULL, 4u);
                            } else {
                                uint16_t raw16 = 0u;
                                memcpy(&raw16, idxBase + indexOffset + (uint64_t)k * 2ULL, 2u);
                                rawIdx = (uint32_t)raw16;
                            }
                            vidx = (int64_t)baseVertex + (int64_t)rawIdx;
                        } else {
                            vidx = (int64_t)vstart + (int64_t)k;
                        }
                        if (vidx >= 0) {
                            uint64_t voff = _vbOffsets[mtlB] + (uint64_t)vidx * (uint64_t)stride +
                                            (uint64_t)vid->attribs[0].offset;
                            if (voff + 16ULL <= _vbBOs[mtlB]->alloc_size) {
                                memcpy(&_c3D0Fl[k * 4u], base + voff, 16u);
                            }
                        }
                    }
                }
            }
        }
    }
    memset(_c3D0Fn, 0, sizeof(_c3D0Fn));
    memset(_c3D0Vf, 0, sizeof(_c3D0Vf));
#ifdef M2A_ENABLE_COMPILER
    M2AFunction *fsFn = [_pipeline fragmentFunction];
    M2AFunction *vsFn = [_pipeline vertexFunction];
    const char *fsName = (fsFn && [fsFn name]) ? [[fsFn name] UTF8String] : NULL;
    const char *vsName = (vsFn && [vsFn name]) ? [[vsFn name] UTF8String] : NULL;
    if (fsName) snprintf(_c3D0Fn, sizeof(_c3D0Fn), "%s", fsName);
    if (vsName) snprintf(_c3D0Vf, sizeof(_c3D0Vf), "%s", vsName);
#endif
}

- (BOOL)_extractCoverRectsForPrim:(MTLPrimitiveType)pt
                      vertexStart:(uint32_t)vstart
                      vertexCount:(uint32_t)vc
                    instanceCount:(uint32_t)ic
                          indexBO:(struct m2a_bo *)ibo
                        indexSize:(enum a7xx_index_size)isz
                      indexOffset:(uint64_t)indexOffset
                       baseVertex:(int32_t)baseVertex
                         outRects:(uint32_t (*)[4])outRects
                         outCount:(uint32_t *)outCount
                          rejCode:(uint8_t *)outRej {
    *outCount = 0u;
    *outRej = 0u;
    if (_passDesc.color_count == 0u || _passDesc.has_ds ||
        _passDesc.colors[0].memoryless || _passDesc.colors[0].bo == NULL ||
        (_passDesc.colors[0].load_op != A7XX_LOAD_LOAD &&
         _passDesc.colors[0].load_op != A7XX_LOAD_CLEAR) ||
        _passDesc.colors[0].store_op != A7XX_STORE_STORE) {
        *outRej = 2u;
        return NO;
    }
    if (!_pipeline || pt != MTLPrimitiveTypeTriangle || ic != 1u ||
        vc < 6u || vc > 48u || (vc % 6u) != 0u) {
        *outRej = 3u;
        return NO;
    }
    const struct a7xx_graphics_pipeline *hp = [_pipeline hwPipeline];
    if (!hp || hp->uses_fb_fetch || hp->fs_has_kill || _rastDesc.cull_mode != A7XX_CULL_NONE) {
        *outRej = 4u;
        return NO;
    }
    const struct a7xx_blend_desc *bd = [_pipeline hwBlendDesc];
    if (bd && bd->mrt_count > 0u) {
        if (bd->attachments[0].blend_enable || bd->attachments[0].write_mask_none ||
            (bd->attachments[0].write_mask & 0xfu) != 0xfu) {
            *outRej = 5u;
            return NO;
        }
    }
    uint32_t w = _passDesc.width;
    uint32_t h = _passDesc.height;
    BOOL yFlip = YES;
    if (_vpDesc.viewport_count > 0u) {
        float vpY = _vpDesc.viewports[0].y;
        float vpH = _vpDesc.viewports[0].height;
        BOOL stdVpY = (fabsf(vpY) <= 0.5f && fabsf(vpH - (float)h) <= 0.5f);
        BOOL flipVpY = (fabsf(vpY - (float)h) <= 0.5f && fabsf(vpH + (float)h) <= 0.5f);
        if (fabsf(_vpDesc.viewports[0].x) > 0.5f ||
            fabsf(_vpDesc.viewports[0].width - (float)w) > 0.5f ||
            (!stdVpY && !flipVpY)) {
            *outRej = 6u;
            return NO;
        }
        yFlip = flipVpY ? YES : NO;
    }
    if (!_pipeline->_vsCoverChecked) {
        uint8_t kind = 0u;
        int8_t cachedMtlB = -1;
#ifdef M2A_ENABLE_COMPILER
        M2AFunction *d0Vs = [_pipeline vertexFunction];
        const char *vsName = (d0Vs && [d0Vs name]) ? [[d0Vs name] UTF8String] : NULL;
        if (vsName && (strcmp(vsName, "VfxXh") == 0 ||
                       strcmp(vsName, "VfxU10Xh") == 0 ||
                       strcmp(vsName, "downsample_blur_vert_lpf") == 0 ||
                       strcmp(vsName, "downsample_blur_vert_lph") == 0 ||
                       strcmp(vsName, "variable_blur_vert_lpf") == 0 ||
                       strcmp(vsName, "variable_blur_vert_lph") == 0)) {
            kind = 1u;
        }
#endif
        const struct a7xx_vertex_input_desc *cVid = [_pipeline hwVertexInputDesc];
        if (kind != 0u && cVid && cVid->attrib_count > 0u &&
            cVid->attribs[0].format == M2A_FMT_RGBA32_FLOAT &&
            cVid->attribs[0].binding < cVid->binding_count &&
            !cVid->bindings[cVid->attribs[0].binding].instanced) {
            uint32_t cBind0 = cVid->attribs[0].binding;
            for (int8_t b = 0; b < 31; b++) {
                if ([_pipeline vfdSlotForMtlBufferIndex:(NSUInteger)b] == (int8_t)cBind0) {
                    cachedMtlB = b;
                    break;
                }
            }
        }
        _pipeline->_attrib0MtlB = cachedMtlB;
        _pipeline->_vsCoverKind = kind;
        _pipeline->_vsCoverChecked = YES;
    }
    if (_pipeline->_vsCoverKind == 0u) {
        *outRej = 7u;
        return NO;
    }
    const struct a7xx_vertex_input_desc *vid = [_pipeline hwVertexInputDesc];
    if (!vid || vid->attrib_count == 0u || vid->attribs[0].format != M2A_FMT_RGBA32_FLOAT) {
        *outRej = 8u;
        return NO;
    }
    uint32_t bind0 = vid->attribs[0].binding;
    if (bind0 >= vid->binding_count || vid->bindings[bind0].instanced) {
        *outRej = 8u;
        return NO;
    }
    int8_t mtlB = _pipeline->_attrib0MtlB;
    if (mtlB < 0 || (_vbMask & (1u << mtlB)) == 0u || _vbBOs[mtlB] == NULL) {
        *outRej = 9u;
        return NO;
    }
    uint32_t stride = ((_vbDynStrideMask & (1u << mtlB)) != 0u && _vbStrides[mtlB] > 0u)
                          ? _vbStrides[mtlB]
                          : vid->bindings[bind0].stride;
    const uint8_t *base = (const uint8_t *)m2a_bo_cpu_map(_vbBOs[mtlB]);
    if (stride < 16u || !base) {
        *outRej = 9u;
        return NO;
    }
    if ((_vbMask & (1u << 2)) == 0u || _vbBOs[2] == NULL || _vbSizes[2] < 64u) {
        *outRej = 10u;
        return NO;
    }
    const uint8_t *base2 = (const uint8_t *)m2a_bo_cpu_map(_vbBOs[2]);
    if (!base2 || _vbOffsets[2] + 64ULL > _vbBOs[2]->alloc_size) {
        *outRej = 10u;
        return NO;
    }
    float m[16];
    memcpy(m, base2 + _vbOffsets[2], 64u);
    for (uint32_t j = 0u; j < 16u; j++) {
        if (!isfinite(m[j])) {
            *outRej = 10u;
            return NO;
        }
    }
    const uint8_t *idxBase = NULL;
    uint32_t elemBytes = (isz == A7XX_INDEX_32) ? 4u : 2u;
    if (ibo != NULL) {
        idxBase = (const uint8_t *)m2a_bo_cpu_map(ibo);
        if (!idxBase || indexOffset + (uint64_t)vc * (uint64_t)elemBytes > ibo->alloc_size) {
            *outRej = 11u;
            return NO;
        }
    }
    uint32_t qCnt = vc / 6u;
    uint32_t rCnt = 0u;
    for (uint32_t q = 0u; q < qCnt; q++) {
        float nx[6], ny[6];
        float minNx = 0.0f, maxNx = 0.0f, minNy = 0.0f, maxNy = 0.0f;
        for (uint32_t k = 0u; k < 6u; k++) {
            uint32_t vi = q * 6u + k;
            int64_t vidx = 0;
            if (ibo != NULL) {
                uint32_t rawIdx = 0u;
                if (isz == A7XX_INDEX_32) {
                    memcpy(&rawIdx, idxBase + indexOffset + (uint64_t)vi * 4ULL, 4u);
                } else {
                    uint16_t raw16 = 0u;
                    memcpy(&raw16, idxBase + indexOffset + (uint64_t)vi * 2ULL, 2u);
                    rawIdx = (uint32_t)raw16;
                }
                vidx = (int64_t)baseVertex + (int64_t)rawIdx;
                if (vidx < 0) {
                    *outRej = 11u;
                    return NO;
                }
            } else {
                vidx = (int64_t)vstart + (int64_t)vi;
            }
            uint64_t voff = _vbOffsets[mtlB] + (uint64_t)vidx * (uint64_t)stride +
                            (uint64_t)vid->attribs[0].offset;
            if (voff + 16ULL > _vbBOs[mtlB]->alloc_size) {
                *outRej = 12u;
                return NO;
            }
            float v[4];
            memcpy(v, base + voff, 16u);
            if (!isfinite(v[0]) || !isfinite(v[1]) || !isfinite(v[2]) || !isfinite(v[3])) {
                *outRej = 12u;
                return NO;
            }
            float cx = m[0] * v[0] + m[4] * v[1] + m[8]  * v[2] + m[12] * v[3];
            float cy = m[1] * v[0] + m[5] * v[1] + m[9]  * v[2] + m[13] * v[3];
            float cz = m[2] * v[0] + m[6] * v[1] + m[10] * v[2] + m[14] * v[3];
            float cw = m[3] * v[0] + m[7] * v[1] + m[11] * v[2] + m[15] * v[3];
            if (!isfinite(cw) || cw <= 1e-5f) {
                *outRej = 13u;
                return NO;
            }
            float invW = 1.0f / cw;
            nx[k] = cx * invW;
            ny[k] = cy * invW;
            float nz = cz * invW;
            if (!isfinite(nx[k]) || !isfinite(ny[k]) || !isfinite(nz) ||
                nz < -1e-4f || nz > 1.0f + 1e-4f) {
                *outRej = 13u;
                return NO;
            }
            if (k == 0u) {
                minNx = maxNx = nx[k];
                minNy = maxNy = ny[k];
            } else {
                if (nx[k] < minNx) minNx = nx[k];
                if (nx[k] > maxNx) maxNx = nx[k];
                if (ny[k] < minNy) minNy = ny[k];
                if (ny[k] > maxNy) maxNy = ny[k];
            }
        }
        if (maxNx <= minNx + 1e-3f || maxNy <= minNy + 1e-3f ||
            minNx < -2.0f || maxNx > 2.0f || minNy < -2.0f || maxNy > 2.0f) {
            *outRej = 14u;
            return NO;
        }
        for (uint32_t k = 0u; k < 6u; k++) {
            if (!(fabsf(nx[k] - minNx) <= 1e-3f || fabsf(nx[k] - maxNx) <= 1e-3f) ||
                !(fabsf(ny[k] - minNy) <= 1e-3f || fabsf(ny[k] - maxNy) <= 1e-3f)) {
                *outRej = 14u;
                return NO;
            }
        }
        float rectArea = (maxNx - minNx) * (maxNy - minNy);
        float a0 = 0.5f * fabsf((nx[1] - nx[0]) * (ny[2] - ny[0]) -
                                (nx[2] - nx[0]) * (ny[1] - ny[0]));
        float a1 = 0.5f * fabsf((nx[4] - nx[3]) * (ny[5] - ny[3]) -
                                (nx[5] - nx[3]) * (ny[4] - ny[3]));
        float cx0 = (nx[0] + nx[1] + nx[2]) * (1.0f / 3.0f);
        float cy0 = (ny[0] + ny[1] + ny[2]) * (1.0f / 3.0f);
        float cx1 = (nx[3] + nx[4] + nx[5]) * (1.0f / 3.0f);
        float cy1 = (ny[3] + ny[4] + ny[5]) * (1.0f / 3.0f);
        if (rectArea <= 0.0f || a0 <= 0.49f * rectArea || a1 <= 0.49f * rectArea ||
            fabsf((a0 + a1) - rectArea) > 0.02f * rectArea ||
            (fabsf(cx0 - cx1) <= 1e-3f && fabsf(cy0 - cy1) <= 1e-3f)) {
            *outRej = 15u;
            return NO;
        }
        float fx0 = (minNx + 1.0f) * 0.5f * (float)w;
        float fx1 = (maxNx + 1.0f) * 0.5f * (float)w;
        float fy0 = yFlip ? ((1.0f - maxNy) * 0.5f * (float)h) : ((minNy + 1.0f) * 0.5f * (float)h);
        float fy1 = yFlip ? ((1.0f - minNy) * 0.5f * (float)h) : ((maxNy + 1.0f) * 0.5f * (float)h);
        float rx0 = roundf(fx0), ry0 = roundf(fy0), rx1 = roundf(fx1), ry1 = roundf(fy1);
        uint32_t px0 = (fx0 <= 1e-2f) ? 0u : ((fabsf(fx0 - rx0) <= 1e-2f && rx0 >= 0.0f) ? (uint32_t)rx0 : (uint32_t)ceilf(fx0));
        uint32_t py0 = (fy0 <= 1e-2f) ? 0u : ((fabsf(fy0 - ry0) <= 1e-2f && ry0 >= 0.0f) ? (uint32_t)ry0 : (uint32_t)ceilf(fy0));
        uint32_t px1 = (fx1 >= (float)w - 1e-2f) ? w : ((fx1 <= 0.0f) ? 0u : ((fabsf(fx1 - rx1) <= 1e-2f && rx1 >= 0.0f) ? (uint32_t)rx1 : (uint32_t)floorf(fx1)));
        uint32_t py1 = (fy1 >= (float)h - 1e-2f) ? h : ((fy1 <= 0.0f) ? 0u : ((fabsf(fy1 - ry1) <= 1e-2f && ry1 >= 0.0f) ? (uint32_t)ry1 : (uint32_t)floorf(fy1)));
        if (px1 > w) px1 = w;
        if (py1 > h) py1 = h;
        if (_vpDesc.viewport_count > 0u) {
            uint32_t sx0 = _vpDesc.scissors[0].x;
            uint32_t sy0 = _vpDesc.scissors[0].y;
            uint32_t sx1 = sx0 + _vpDesc.scissors[0].width;
            uint32_t sy1 = sy0 + _vpDesc.scissors[0].height;
            if (sx0 > px0) px0 = sx0;
            if (sy0 > py0) py0 = sy0;
            if (sx1 < px1) px1 = sx1;
            if (sy1 < py1) py1 = sy1;
        }
        if (px1 > px0 && py1 > py0) {
            outRects[rCnt][0] = px0;
            outRects[rCnt][1] = py0;
            outRects[rCnt][2] = px1;
            outRects[rCnt][3] = py1;
            rCnt++;
        }
    }
    if (rCnt == 0u) {
        *outRej = 14u;
        return NO;
    }
    *outCount = rCnt;
    return YES;
}

- (void)_tryPreElideColor0ClearForPrim:(MTLPrimitiveType)pt
                             vertexStart:(uint32_t)vstart
                             vertexCount:(uint32_t)vc
                           instanceCount:(uint32_t)ic
                                 indexBO:(struct m2a_bo *)ibo
                               indexSize:(enum a7xx_index_size)isz
                             indexOffset:(uint64_t)indexOffset
                              baseVertex:(int32_t)baseVertex {
    if (_hwEnc != NULL || _passDesc.color_count == 0u || _passDesc.has_ds ||
        _passDesc.colors[0].memoryless || _passDesc.colors[0].bo == NULL ||
        _passDesc.colors[0].load_op != A7XX_LOAD_CLEAR) {
        return;
    }
    uint32_t rects[8][4];
    uint32_t rCnt = 0u;
    uint8_t rej = 0u;
    if ([self _extractCoverRectsForPrim:pt
                             vertexStart:vstart
                             vertexCount:vc
                           instanceCount:ic
                                 indexBO:ibo
                               indexSize:isz
                             indexOffset:indexOffset
                              baseVertex:baseVertex
                                outRects:rects
                                outCount:&rCnt
                                 rejCode:&rej] &&
        a7xx_rects_cover_target(rects, rCnt, _passDesc.width, _passDesc.height)) {
        _passDesc.colors[0].load_op = A7XX_LOAD_DONT_CARE;
        _c3D0Elided = YES;
        _c3D0Rej = 0u;
    } else if (m2a_is_backboardd()) {
        _c3D0Rej = rej;
    }
}

- (void)_tryElideColor0LoadForPrim:(MTLPrimitiveType)pt
                       vertexStart:(uint32_t)vstart
                       vertexCount:(uint32_t)vc
                     instanceCount:(uint32_t)ic
                           indexBO:(struct m2a_bo *)ibo
                         indexSize:(enum a7xx_index_size)isz
                       indexOffset:(uint64_t)indexOffset
                        baseVertex:(int32_t)baseVertex {
    BOOL isDraw0 = (_hwEnc && _hwEnc->gmem_draw_count == 0u);
    if (isDraw0) {
        _g24D0Indexed = (ibo != NULL) ? 1u : 0u;
        _g24D0Rej = 0u;
    }
    if (_g24CoverClosed || !_hwEnc || !_hwEnc->active || !_hwEnc->use_gmem ||
        _hwEnc->gmem_draw_count >= 8u) {
        _g24CoverClosed = YES;
        if (isDraw0) _g24D0Rej = 1u;
        return;
    }
    const struct a7xx_graphics_pipeline *hp0 = _pipeline ? [_pipeline hwPipeline] : NULL;
    const struct a7xx_blend_desc *bd0 = _pipeline ? [_pipeline hwBlendDesc] : NULL;
    BOOL skipsColor0 = (hp0 != NULL && bd0 != NULL && bd0->mrt_count > 0u &&
                        (bd0->attachments[0].write_mask_none ||
                         (bd0->attachments[0].write_mask & 0xfu) == 0u) &&
                        (!hp0->uses_fb_fetch || (hp0->fbfetch_mrt_mask & 1u) == 0u));
    if (skipsColor0) {
        return;
    }
    uint32_t rects[8][4];
    uint32_t rCnt = 0u;
    uint8_t rej = 0u;
    if (![self _extractCoverRectsForPrim:pt
                              vertexStart:vstart
                              vertexCount:vc
                            instanceCount:ic
                                  indexBO:ibo
                                indexSize:isz
                              indexOffset:indexOffset
                               baseVertex:baseVertex
                                 outRects:rects
                                 outCount:&rCnt
                                  rejCode:&rej]) {
        _g24CoverClosed = YES;
        if (isDraw0) _g24D0Rej = rej;
        return;
    }
    BOOL wasClear = (_passDesc.colors[0].load_op == A7XX_LOAD_CLEAR);
    for (uint32_t i = 0u; i < rCnt; i++) {
        a7xx_render_add_color0_cover_rect(_hwEnc, rects[i][0], rects[i][1], rects[i][2], rects[i][3]);
    }
    if (_hwEnc->elide_color0_load) {
        _g24D0Elided = 1u;
        _g24CoverClosed = YES;
        if (wasClear) _c3D0Elided = YES;
        if (isDraw0) _g24D0Rej = 0u;
    } else if (_hwEnc->elide_color0_rect_count > 0u) {
        _g24D0TilesElided++;
        if (isDraw0) _g24D0Rej = 0u;
    } else {
        if (isDraw0) _g24D0Rej = 14u;
    }
}

- (void)_drawPrimitivesCore:(MTLPrimitiveType)primitiveType
                vertexStart:(NSUInteger)vertexStart
                vertexCount:(NSUInteger)vertexCount
              instanceCount:(NSUInteger)instanceCount
               baseInstance:(NSUInteger)baseInstance {
    if (_ended || _encodingFailed) {
        return;
    }
    uint64_t dt_a = _bbProf ? m2a_now_ticks() : 0ULL;
    if (_hwEnc == NULL) {
        [self _tryPreElideColor0ClearForPrim:primitiveType
                                  vertexStart:(uint32_t)vertexStart
                                  vertexCount:(uint32_t)vertexCount
                                instanceCount:(uint32_t)instanceCount
                                      indexBO:NULL
                                    indexSize:A7XX_INDEX_16
                                  indexOffset:0ULL
                                   baseVertex:0];
    }
    uint64_t dt_b = _bbProf ? m2a_now_ticks() : 0ULL;
    if (![self _ensureHwEncoderStarted]) {
        return;
    }
    uint64_t dt_c = _bbProf ? m2a_now_ticks() : 0ULL;
    [self _flushPendingState];
    uint64_t dt_d = _bbProf ? m2a_now_ticks() : 0ULL;
    if (_bbProf) {
        _lastDrawPreTicks = (dt_b > dt_a) ? (dt_b - dt_a) : 0ULL;
        _lastDrawStartTicks = (dt_c > dt_b) ? (dt_c - dt_b) : 0ULL;
        _lastDrawFlushTicks = (dt_d > dt_c) ? (dt_d - dt_c) : 0ULL;
        _lastDrawEmitTicks = 0ULL;
    }
    if (_encodingFailed) {
        return;
    }
    a7xx_render_bind_prim_type(_hwEnc, m2a_prim_type_from_mtl(primitiveType));
    if (M2A_TRACE_ENABLED() && _traceState && _traceState->has_rp) {
        [self _traceRecordDrawIndexed:NO
                        primitiveType:primitiveType
                            indexType:A7XX_INDEX_16
                              indexBO:NULL
                          indexOffset:0ULL
                           indexCount:0u
                          vertexStart:(uint32_t)vertexStart
                          vertexCount:(uint32_t)vertexCount
                        instanceCount:(uint32_t)instanceCount
                           baseVertex:0
                         baseInstance:(uint32_t)baseInstance];
    }
    if (_hwEnc->use_gmem && !_g24CoverClosed && _hwEnc->gmem_draw_count < 8u) {
        [self _tryElideColor0LoadForPrim:primitiveType
                             vertexStart:(uint32_t)vertexStart
                             vertexCount:(uint32_t)vertexCount
                           instanceCount:(uint32_t)instanceCount
                                 indexBO:NULL
                               indexSize:A7XX_INDEX_16
                             indexOffset:0ULL
                              baseVertex:0];
    }
    if (!_c3D0Recorded) {
        [self _noteSysmemClearDraw:(uint32_t)vertexCount
                          primType:primitiveType
                           indexed:NO
                           indexBO:NULL
                         indexSize:A7XX_INDEX_16
                       indexOffset:0ULL
                        baseVertex:0
                       vertexStart:(uint32_t)vertexStart];
    }
    a7xx_render_draw(_hwEnc, (uint32_t)vertexCount, (uint32_t)instanceCount,
                     (uint32_t)vertexStart, (uint32_t)baseInstance);
    if (_g24Track) {
        [self _recordG24DrawStats:(uint32_t)vertexCount primType:primitiveType];
    } else if (_wpTrack && _pipeline) {
        uint32_t code = _pipeline->_fsCodeBytes;
        if (code >= _wpMaxCode) {
            _wpMaxCode = code;
            if (_pipeline->_fsNameBuf[0]) {
                snprintf(_wpTopFn, sizeof(_wpTopFn), "%.15s", _pipeline->_fsNameBuf);
            }
        }
    }
    if (_bbProf) {
        uint64_t dt_e = m2a_now_ticks();
        _lastDrawEmitTicks = (dt_e > dt_d) ? (dt_e - dt_d) : 0ULL;
    }
    if (_hwEnc->encode_failed) {
        _encodingFailed = YES;
        return;
    }
    [_commandBuffer markHasGpuWork];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount
         instanceCount:(NSUInteger)instanceCount
          baseInstance:(NSUInteger)baseInstance {
    uint64_t t0 = (_profEnc || _bbProf) ? m2a_now_ticks() : 0ULL;
    if (_bbProf && _commandBuffer) {
        [_commandBuffer _noteBbDraw];
    }
    [self _drawPrimitivesCore:primitiveType
                  vertexStart:vertexStart
                  vertexCount:vertexCount
                instanceCount:instanceCount
                 baseInstance:baseInstance];
    if (t0 > 0ULL) {
        uint64_t t1 = m2a_now_ticks();
        if (t1 > t0) {
            uint64_t dt = t1 - t0;
            if (_profEnc) {
                (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.rp_draw_us,
                                                dt,
                                                memory_order_relaxed);
            }
            if (_bbProf) {
                if (_commandBuffer) {
                    [_commandBuffer _addM2aInTicks:dt];
                }
                uint64_t du = m2a_ticks_to_us(dt);
                if (du >= 2000ULL && m2a_now_ns() >= 75ULL * 1000000000ULL) {
                    static atomic_uint g_bb_draw_stall = 0u;
                    if (atomic_fetch_add_explicit(&g_bb_draw_stall, 1u, memory_order_relaxed) < 64u) {
                        char dline[160];
                        snprintf(dline, sizeof(dline),
                                 "M2A_BB_STALL prog=backboardd op=draw us=%llu sz=%llu pre=%llu st=%llu fl=%llu dr=%llu",
                                 (unsigned long long)du, (unsigned long long)vertexCount,
                                 (unsigned long long)m2a_ticks_to_us(_lastDrawPreTicks),
                                 (unsigned long long)m2a_ticks_to_us(_lastDrawStartTicks),
                                 (unsigned long long)m2a_ticks_to_us(_lastDrawFlushTicks),
                                 (unsigned long long)m2a_ticks_to_us(_lastDrawEmitTicks));
                        m2a_plugin_send_log_note_async(_device, dline);
                    }
                }
            }
        }
    }
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset {
    [self drawIndexedPrimitives:primitiveType
                     indexCount:indexCount
                      indexType:indexType
                    indexBuffer:indexBuffer
              indexBufferOffset:indexBufferOffset
                  instanceCount:1u
                     baseVertex:0
                   baseInstance:0u];
}

- (void)_drawIndexedPrimitivesCore:(MTLPrimitiveType)primitiveType
                       indexCount:(NSUInteger)indexCount
                        indexType:(MTLIndexType)indexType
                      indexBuffer:(id<MTLBuffer>)indexBuffer
                indexBufferOffset:(NSUInteger)indexBufferOffset
                    instanceCount:(NSUInteger)instanceCount
                       baseVertex:(NSInteger)baseVertex
                     baseInstance:(NSUInteger)baseInstance {
    if (_ended || _encodingFailed || !m2a_is_m2a_buf(indexBuffer)) {
        return;
    }
    M2ABuffer *idxBuf = (M2ABuffer *)indexBuffer;
    m2a_enc_retain_resource(_commandBuffer, _encRetainedCache, indexBuffer);
    struct m2a_cmdbuf *coreCB =
        _coreCB ? _coreCB : (_commandBuffer ? [_commandBuffer coreCmdBuf] : NULL);
    struct m2a_bo *ibo = (coreCB && _commandBuffer && idxBuf->_externalPtr != NULL)
        ? [_commandBuffer bindMirroredInputBuffer:idxBuf cmdBuf:coreCB]
        : idxBuf->_bo;
    if (!ibo) {
        return;
    }
    if (!(_hwEnc && _hwEnc->active) && coreCB) {
        uint32_t hoisted = 0u;
        m2a_pre_begin_consume_read_bo(m2a_cmdbuf_flush_state(coreCB), ibo,
                                      M2A_INVAL_UCHE, false, &hoisted);
        if (hoisted > 0u && _bbProf) {
            (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.hoisted_haz, hoisted, memory_order_relaxed);
            (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.hf_ibo, hoisted, memory_order_relaxed);
        }
    }
    enum a7xx_index_size isz = (indexType == MTLIndexTypeUInt32) ? A7XX_INDEX_32 : A7XX_INDEX_16;
    uint64_t dt_a = _bbProf ? m2a_now_ticks() : 0ULL;
    if (_hwEnc == NULL) {
        [self _tryPreElideColor0ClearForPrim:primitiveType
                                  vertexStart:0u
                                  vertexCount:(uint32_t)indexCount
                                instanceCount:(uint32_t)instanceCount
                                      indexBO:ibo
                                    indexSize:isz
                                  indexOffset:(uint64_t)indexBufferOffset
                                   baseVertex:(int32_t)baseVertex];
    }
    uint64_t dt_b = _bbProf ? m2a_now_ticks() : 0ULL;
    if (![self _ensureHwEncoderStarted]) {
        return;
    }
    uint64_t dt_c = _bbProf ? m2a_now_ticks() : 0ULL;
    a7xx_render_note_read_bo(_hwEnc, ibo);
    [self _flushPendingState];
    uint64_t dt_d = _bbProf ? m2a_now_ticks() : 0ULL;
    if (_bbProf) {
        _lastDrawPreTicks = (dt_b > dt_a) ? (dt_b - dt_a) : 0ULL;
        _lastDrawStartTicks = (dt_c > dt_b) ? (dt_c - dt_b) : 0ULL;
        _lastDrawFlushTicks = (dt_d > dt_c) ? (dt_d - dt_c) : 0ULL;
        _lastDrawEmitTicks = 0ULL;
    }
    if (_encodingFailed) {
        return;
    }
    a7xx_render_bind_prim_type(_hwEnc, m2a_prim_type_from_mtl(primitiveType));
    uint32_t elemBytes = (isz == A7XX_INDEX_32) ? 4u : 2u;
    uint32_t maxIdx = (ibo->logical_size > indexBufferOffset)
                          ? (uint32_t)((ibo->logical_size - indexBufferOffset) / elemBytes)
                          : 0u;
    if (_hwEnc->use_gmem && !_g24CoverClosed && _hwEnc->gmem_draw_count < 8u) {
        [self _tryElideColor0LoadForPrim:primitiveType
                             vertexStart:0u
                             vertexCount:(uint32_t)indexCount
                           instanceCount:(uint32_t)instanceCount
                                 indexBO:ibo
                               indexSize:isz
                             indexOffset:(uint64_t)indexBufferOffset
                              baseVertex:(int32_t)baseVertex];
    }
    if (!_c3D0Recorded) {
        [self _noteSysmemClearDraw:(uint32_t)indexCount
                          primType:primitiveType
                           indexed:YES
                           indexBO:ibo
                         indexSize:isz
                       indexOffset:(uint64_t)indexBufferOffset
                        baseVertex:(int32_t)baseVertex
                       vertexStart:0u];
    }
    a7xx_render_draw_indexed(_hwEnc, ibo, (uint64_t)indexBufferOffset, isz, maxIdx,
                             (uint32_t)indexCount, (uint32_t)instanceCount,
                             0u, (int32_t)baseVertex, (uint32_t)baseInstance);
    if (_g24Track) {
        [self _recordG24DrawStats:(uint32_t)indexCount primType:primitiveType];
    } else if (_wpTrack && _pipeline) {
        uint32_t code = _pipeline->_fsCodeBytes;
        if (code >= _wpMaxCode) {
            _wpMaxCode = code;
            if (_pipeline->_fsNameBuf[0]) {
                snprintf(_wpTopFn, sizeof(_wpTopFn), "%.15s", _pipeline->_fsNameBuf);
            }
        }
    }
    if (_bbProf) {
        uint64_t dt_e = m2a_now_ticks();
        _lastDrawEmitTicks = (dt_e > dt_d) ? (dt_e - dt_d) : 0ULL;
    }
    if (_hwEnc->encode_failed) {
        _encodingFailed = YES;
        return;
    }
    if (M2A_TRACE_ENABLED() && _traceState && _traceState->has_rp) {
        [self _traceRecordDrawIndexed:YES
                        primitiveType:primitiveType
                            indexType:isz
                              indexBO:ibo
                          indexOffset:(uint64_t)indexBufferOffset
                           indexCount:(uint32_t)indexCount
                          vertexStart:0u
                          vertexCount:0u
                        instanceCount:(uint32_t)instanceCount
                           baseVertex:(int32_t)baseVertex
                         baseInstance:(uint32_t)baseInstance];
    }
    [_commandBuffer markHasGpuWork];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
                instanceCount:(NSUInteger)instanceCount
                   baseVertex:(NSInteger)baseVertex
                 baseInstance:(NSUInteger)baseInstance {
    uint64_t t0 = (_profEnc || _bbProf) ? m2a_now_ticks() : 0ULL;
    if (_bbProf && _commandBuffer) {
        [_commandBuffer _noteBbDraw];
    }
    [self _drawIndexedPrimitivesCore:primitiveType
                          indexCount:indexCount
                           indexType:indexType
                         indexBuffer:indexBuffer
                   indexBufferOffset:indexBufferOffset
                       instanceCount:instanceCount
                          baseVertex:baseVertex
                        baseInstance:baseInstance];
    if (t0 > 0ULL) {
        uint64_t t1 = m2a_now_ticks();
        if (t1 > t0) {
            uint64_t dt = t1 - t0;
            if (_profEnc) {
                (void)atomic_fetch_add_explicit(&g_m2a_cb_prof.rp_draw_us,
                                                dt,
                                                memory_order_relaxed);
            }
            if (_bbProf) {
                if (_commandBuffer) {
                    [_commandBuffer _addM2aInTicks:dt];
                }
                uint64_t du = m2a_ticks_to_us(dt);
                if (du >= 2000ULL && m2a_now_ns() >= 75ULL * 1000000000ULL) {
                    static atomic_uint g_bb_idraw_stall = 0u;
                    if (atomic_fetch_add_explicit(&g_bb_idraw_stall, 1u, memory_order_relaxed) < 64u) {
                        char dline[160];
                        snprintf(dline, sizeof(dline),
                                 "M2A_BB_STALL prog=backboardd op=draw us=%llu sz=%llu pre=%llu st=%llu fl=%llu dr=%llu",
                                 (unsigned long long)du, (unsigned long long)indexCount,
                                 (unsigned long long)m2a_ticks_to_us(_lastDrawPreTicks),
                                 (unsigned long long)m2a_ticks_to_us(_lastDrawStartTicks),
                                 (unsigned long long)m2a_ticks_to_us(_lastDrawFlushTicks),
                                 (unsigned long long)m2a_ticks_to_us(_lastDrawEmitTicks));
                        m2a_plugin_send_log_note_async(_device, dline);
                    }
                }
            }
        }
    }
}

- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages {
    (void)stages;
    [_commandBuffer retainResourceForLifetime:fence];
}

- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages {
    (void)stages;
    [_commandBuffer retainResourceForLifetime:fence];
}

- (NSUInteger)tileWidth {
    if (_hwEnc) {
        if (_hwEnc->use_gmem && !_hwEnc->gmem_planned) {
            (void)a7xx_render_ensure_gmem_plan(_hwEnc, _passDesc.chip);
        }
        return _hwEnc->use_gmem ? (NSUInteger)_hwEnc->gmem.bin_w : 0u;
    }
    if (_passDesc.width > 0u && _passDesc.height > 0u) {
        bool useGmem = false;
        struct a7xx_gmem_config cfg;
        if (a7xx_render_plan_gmem(&_passDesc, _passDesc.chip, &useGmem, &cfg) == M2A_OK &&
            useGmem) {
            return (NSUInteger)cfg.bin_w;
        }
    }
    return 0u;
}
- (NSUInteger)tileHeight {
    if (_hwEnc) {
        if (_hwEnc->use_gmem && !_hwEnc->gmem_planned) {
            (void)a7xx_render_ensure_gmem_plan(_hwEnc, _passDesc.chip);
        }
        return _hwEnc->use_gmem ? (NSUInteger)_hwEnc->gmem.bin_h : 0u;
    }
    if (_passDesc.width > 0u && _passDesc.height > 0u) {
        bool useGmem = false;
        struct a7xx_gmem_config cfg;
        if (a7xx_render_plan_gmem(&_passDesc, _passDesc.chip, &useGmem, &cfg) == M2A_OK &&
            useGmem) {
            return (NSUInteger)cfg.bin_h;
        }
    }
    return 0u;
}

- (void)setVertexBuffer:(id<MTLBuffer>)buffer
                 offset:(NSUInteger)offset
        attributeStride:(NSUInteger)stride
                atIndex:(NSUInteger)index {
    [self _bindStageBuffer:buffer offset:offset atIndex:index isVertex:YES hasDynStride:YES stride:stride];
}

- (void)setVertexBuffers:(const id<MTLBuffer> *)buffers
                 offsets:(const NSUInteger *)offsets
        attributeStrides:(const NSUInteger *)strides
               withRange:(NSRange)range {
    if (!buffers) {
        return;
    }
    for (NSUInteger i = 0u; i < range.length; i++) {
        NSUInteger off = offsets ? offsets[i] : 0u;
        if (strides) {
            [self setVertexBuffer:buffers[i] offset:off attributeStride:strides[i] atIndex:range.location + i];
        } else {
            [self setVertexBuffer:buffers[i] offset:off atIndex:range.location + i];
        }
    }
}

- (void)setVertexBufferOffset:(NSUInteger)offset
              attributeStride:(NSUInteger)stride
                      atIndex:(NSUInteger)index {
    if (index < 31u && _vbBOs[index]) {
        _vbDynStrideMask |= (1u << index);
        _vbStrides[index] = (uint32_t)stride;
    }
    [self setVertexBufferOffset:offset atIndex:index];
}

- (void)setVertexBytes:(void const *)bytes
                length:(NSUInteger)length
       attributeStride:(NSUInteger)stride
               atIndex:(NSUInteger)index {
    [self _bindStageBytes:bytes length:length atIndex:index isVertex:YES hasDynStride:YES stride:stride];
}

- (void)setVertexSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    if (!samplers) {
        return;
    }
    for (NSUInteger i = 0u; i < range.length; i++) {
        [self setVertexSamplerState:samplers[i] atIndex:range.location + i];
    }
}

- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler
                  lodMinClamp:(float)lodMinClamp
                  lodMaxClamp:(float)lodMaxClamp
                      atIndex:(NSUInteger)index {
    (void)lodMinClamp;
    (void)lodMaxClamp;
    [self setVertexSamplerState:sampler atIndex:index];
}

- (void)setVertexSamplerStates:(const id<MTLSamplerState> *)samplers
                  lodMinClamps:(const float *)lodMinClamps
                  lodMaxClamps:(const float *)lodMaxClamps
                     withRange:(NSRange)range {
    (void)lodMinClamps;
    (void)lodMaxClamps;
    [self setVertexSamplerStates:samplers withRange:range];
}

- (void)setVertexVisibleFunctionTable:(id<MTLVisibleFunctionTable>)functionTable
                        atBufferIndex:(NSUInteger)bufferIndex {
    (void)functionTable;
    (void)bufferIndex;
}

- (void)setVertexVisibleFunctionTables:(const id<MTLVisibleFunctionTable> *)functionTables
                       withBufferRange:(NSRange)range {
    (void)functionTables;
    (void)range;
}

- (void)setVertexIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)intersectionFunctionTable
                             atBufferIndex:(NSUInteger)bufferIndex {
    (void)intersectionFunctionTable;
    (void)bufferIndex;
}

- (void)setVertexIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> *)intersectionFunctionTables
                            withBufferRange:(NSRange)range {
    (void)intersectionFunctionTables;
    (void)range;
}

- (void)setVertexAccelerationStructure:(id<MTLAccelerationStructure>)accelerationStructure
                         atBufferIndex:(NSUInteger)bufferIndex {
    (void)accelerationStructure;
    (void)bufferIndex;
}

- (void)setVertexAmplificationCount:(NSUInteger)count
                       viewMappings:(const MTLVertexAmplificationViewMapping *)viewMappings {
    (void)count;
    (void)viewMappings;
}

- (void)setDepthTestMinBound:(float)minBound maxBound:(float)maxBound {
    (void)minBound;
    (void)maxBound;
}

- (void)setFragmentSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    if (!samplers) {
        return;
    }
    for (NSUInteger i = 0u; i < range.length; i++) {
        [self setFragmentSamplerState:samplers[i] atIndex:range.location + i];
    }
}

- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler
                    lodMinClamp:(float)lodMinClamp
                    lodMaxClamp:(float)lodMaxClamp
                        atIndex:(NSUInteger)index {
    (void)lodMinClamp;
    (void)lodMaxClamp;
    [self setFragmentSamplerState:sampler atIndex:index];
}

- (void)setFragmentSamplerStates:(const id<MTLSamplerState> *)samplers
                    lodMinClamps:(const float *)lodMinClamps
                    lodMaxClamps:(const float *)lodMaxClamps
                       withRange:(NSRange)range {
    (void)lodMinClamps;
    (void)lodMaxClamps;
    [self setFragmentSamplerStates:samplers withRange:range];
}

- (void)setFragmentVisibleFunctionTable:(id<MTLVisibleFunctionTable>)functionTable
                          atBufferIndex:(NSUInteger)bufferIndex {
    (void)functionTable;
    (void)bufferIndex;
}

- (void)setFragmentVisibleFunctionTables:(const id<MTLVisibleFunctionTable> *)functionTables
                         withBufferRange:(NSRange)range {
    (void)functionTables;
    (void)range;
}

- (void)setFragmentIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)intersectionFunctionTable
                               atBufferIndex:(NSUInteger)bufferIndex {
    (void)intersectionFunctionTable;
    (void)bufferIndex;
}

- (void)setFragmentIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> *)intersectionFunctionTables
                              withBufferRange:(NSRange)range {
    (void)intersectionFunctionTables;
    (void)range;
}

- (void)setFragmentAccelerationStructure:(id<MTLAccelerationStructure>)accelerationStructure
                           atBufferIndex:(NSUInteger)bufferIndex {
    (void)accelerationStructure;
    (void)bufferIndex;
}

- (void)setColorStoreAction:(MTLStoreAction)storeAction atIndex:(NSUInteger)colorAttachmentIndex {
    if (colorAttachmentIndex >= M2A_A7XX_MAX_MRTS) {
        return;
    }
    int8_t packed = _colorSlotMap[colorAttachmentIndex];
    if (packed < 0 || (uint32_t)packed >= _passDesc.color_count) {
        return;
    }
    struct a7xx_color_attachment *dstCa = &_passDesc.colors[packed];
    if ((_singleSampleRedirectMask & (1u << colorAttachmentIndex)) != 0u) {
        dstCa->store_op = (storeAction == MTLStoreActionDontCare)
                              ? A7XX_STORE_DONT_CARE
                              : A7XX_STORE_STORE;
        if (colorAttachmentIndex == 0u && _hasColor0Shadow) {
            if (storeAction == MTLStoreActionDontCare) {
                _color0ShadowStore = NO;
            }
        }
        m2a_clear_color_resolve(dstCa);
        return;
    }
    if (m2a_plugin_single_sample_enabled() &&
        storeAction == MTLStoreActionMultisampleResolve &&
        _colorResolveTextures[colorAttachmentIndex] &&
        dstCa->load_op != A7XX_LOAD_LOAD &&
        !_passDesc.uses_fb_fetch &&
        (!_hwEnc || (_hwEnc->use_gmem && _hwEnc->fb_desc_bo == NULL)) &&
        ((_pendingOobMask & (1u << (uint32_t)packed)) == 0u) &&
        (!_oobBounce || (_oobBounce->bounce_mask & (1u << (uint32_t)packed)) == 0u)) {
        M2ATexture *rtex = _colorResolveTextures[colorAttachmentIndex];
        if ([rtex coreBO] != NULL) {
            m2a_redirect_color_to_resolve(dstCa, rtex,
                                          _colorResolveLevels[colorAttachmentIndex],
                                          _colorResolveSlices[colorAttachmentIndex]);
            if (_commandBuffer && [_commandBuffer coreCmdBuf]) {
                (void)m2a_cmdbuf_attach_bo([_commandBuffer coreCmdBuf], dstCa->bo);
            }
            _singleSampleRedirectMask |= (1u << colorAttachmentIndex);
            if (!_isBB && rtex->_iosurface != NULL && _commandBuffer) {
                [_commandBuffer markWroteCrossProcIOSurface];
            }
            if (colorAttachmentIndex == 0u && _colorResolveLevels[0] == 0u &&
                _colorResolveSlices[0] == 0u) {
                m2a_attach_redirect_color0_shadow(_commandBuffer, _coreCB, _devState, _isBB, rtex, dstCa,
                                                  &_color0ShadowBO, &_color0ShadowLayout,
                                                  &_hasColor0Shadow, &_color0ShadowSid,
                                                  &_color0ShadowStore);
            }
            return;
        }
    }
    dstCa->store_op = m2a_a7xx_store_from_mtl(storeAction);
    if ((storeAction == MTLStoreActionMultisampleResolve ||
         storeAction == MTLStoreActionStoreAndMultisampleResolve) &&
        _colorResolveTextures[colorAttachmentIndex]) {
        m2a_fill_color_resolve(dstCa, _colorResolveTextures[colorAttachmentIndex],
                               _colorResolveLevels[colorAttachmentIndex],
                               _colorResolveSlices[colorAttachmentIndex]);
    } else if (storeAction == MTLStoreActionStore || storeAction == MTLStoreActionDontCare) {
        m2a_clear_color_resolve(dstCa);
    }
}

- (void)setDepthStoreAction:(MTLStoreAction)storeAction {
    if (!_hasDepthAttachment) {
        return;
    }
    _depthStoreOp = m2a_a7xx_store_from_mtl(storeAction);
    [self _syncDepthStencilStoreOp];
}

- (void)setStencilStoreAction:(MTLStoreAction)storeAction {
    if (!_hasStencilAttachment) {
        return;
    }
    _stencilStoreOp = m2a_a7xx_store_from_mtl(storeAction);
    [self _syncDepthStencilStoreOp];
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)storeActionOptions
                           atIndex:(NSUInteger)colorAttachmentIndex {
    (void)storeActionOptions;
    (void)colorAttachmentIndex;
}

- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)storeActionOptions {
    (void)storeActionOptions;
}

- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)storeActionOptions {
    (void)storeActionOptions;
}
#pragma clang diagnostic pop

- (void)setObjectBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    (void)bytes; (void)length; (void)index;
}
- (void)setObjectBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    (void)buffer; (void)offset; (void)index;
}
- (void)setObjectBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    (void)offset; (void)index;
}
- (void)setObjectBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    (void)buffers; (void)offsets; (void)range;
}
- (void)setObjectTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    (void)texture; (void)index;
}
- (void)setObjectTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    (void)textures; (void)range;
}
- (void)setObjectSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    (void)sampler; (void)index;
}
- (void)setObjectSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    (void)samplers; (void)range;
}
- (void)setObjectSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMinClamp lodMaxClamp:(float)lodMaxClamp atIndex:(NSUInteger)index {
    (void)sampler; (void)lodMinClamp; (void)lodMaxClamp; (void)index;
}
- (void)setObjectSamplerStates:(const id<MTLSamplerState> *)samplers lodMinClamps:(const float *)lodMinClamps lodMaxClamps:(const float *)lodMaxClamps withRange:(NSRange)range {
    (void)samplers; (void)lodMinClamps; (void)lodMaxClamps; (void)range;
}
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    (void)length; (void)index;
}

- (void)setMeshBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    (void)bytes; (void)length; (void)index;
}
- (void)setMeshBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    (void)buffer; (void)offset; (void)index;
}
- (void)setMeshBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    (void)offset; (void)index;
}
- (void)setMeshBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    (void)buffers; (void)offsets; (void)range;
}
- (void)setMeshTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    (void)texture; (void)index;
}
- (void)setMeshTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    (void)textures; (void)range;
}
- (void)setMeshSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    (void)sampler; (void)index;
}
- (void)setMeshSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    (void)samplers; (void)range;
}
- (void)setMeshSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMinClamp lodMaxClamp:(float)lodMaxClamp atIndex:(NSUInteger)index {
    (void)sampler; (void)lodMinClamp; (void)lodMaxClamp; (void)index;
}
- (void)setMeshSamplerStates:(const id<MTLSamplerState> *)samplers lodMinClamps:(const float *)lodMinClamps lodMaxClamps:(const float *)lodMaxClamps withRange:(NSRange)range {
    (void)samplers; (void)lodMinClamps; (void)lodMaxClamps; (void)range;
}

- (void)drawMeshThreadgroups:(MTLSize)threadgroupsPerGrid
 threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
   threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup {
    (void)threadgroupsPerGrid;
    (void)threadsPerObjectThreadgroup;
    (void)threadsPerMeshThreadgroup;
}

- (void)drawMeshThreads:(MTLSize)threadsPerGrid
threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup {
    (void)threadsPerGrid;
    (void)threadsPerObjectThreadgroup;
    (void)threadsPerMeshThreadgroup;
}

- (void)drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer
                          indirectBufferOffset:(NSUInteger)indirectBufferOffset
                   threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
                     threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup {
    (void)indirectBuffer;
    (void)indirectBufferOffset;
    (void)threadsPerObjectThreadgroup;
    (void)threadsPerMeshThreadgroup;
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
                instanceCount:(NSUInteger)instanceCount {
    [self drawIndexedPrimitives:primitiveType
                     indexCount:indexCount
                      indexType:indexType
                    indexBuffer:indexBuffer
              indexBufferOffset:indexBufferOffset
                  instanceCount:instanceCount
                     baseVertex:0
                   baseInstance:0u];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
        indirectBuffer:(id<MTLBuffer>)indirectBuffer
  indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    m2a_plugin_diag_hit(_device, M2A_DIAG_INDIRECT_DRAW, "INDIRECT_DRAW",
                        (uint64_t)primitiveType, (uint64_t)indirectBufferOffset);
    [self useResource:indirectBuffer usage:1u stages:MTLRenderStageVertex];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
               indirectBuffer:(id<MTLBuffer>)indirectBuffer
         indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    (void)indexType;
    (void)indexBufferOffset;
    m2a_plugin_diag_hit(_device, M2A_DIAG_INDIRECT_DRAW, "INDIRECT_DRAW",
                        (uint64_t)primitiveType, (uint64_t)indirectBufferOffset);
    [self useResource:indexBuffer usage:1u stages:MTLRenderStageVertex];
    [self useResource:indirectBuffer usage:1u stages:MTLRenderStageVertex];
}

- (void)setTessellationFactorBuffer:(id<MTLBuffer>)buffer
                             offset:(NSUInteger)offset
                     instanceStride:(NSUInteger)instanceStride {
    (void)buffer; (void)offset; (void)instanceStride;
}

- (void)setTessellationFactorScale:(float)scale {
    (void)scale;
}

- (void)drawPatches:(NSUInteger)numberOfPatchControlPoints
         patchStart:(NSUInteger)patchStart
         patchCount:(NSUInteger)patchCount
   patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer
patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
      instanceCount:(NSUInteger)instanceCount
       baseInstance:(NSUInteger)baseInstance {
    (void)numberOfPatchControlPoints; (void)patchStart; (void)patchCount;
    (void)patchIndexBuffer; (void)patchIndexBufferOffset;
    (void)instanceCount; (void)baseInstance;
}

- (void)drawPatches:(NSUInteger)numberOfPatchControlPoints
   patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer
patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
     indirectBuffer:(id<MTLBuffer>)indirectBuffer
indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    (void)numberOfPatchControlPoints; (void)patchIndexBuffer;
    (void)patchIndexBufferOffset; (void)indirectBuffer; (void)indirectBufferOffset;
}

- (void)drawIndexedPatches:(NSUInteger)numberOfPatchControlPoints
                patchStart:(NSUInteger)patchStart
                patchCount:(NSUInteger)patchCount
          patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer
    patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
   controlPointIndexBuffer:(id<MTLBuffer>)controlPointIndexBuffer
controlPointIndexBufferOffset:(NSUInteger)controlPointIndexBufferOffset
             instanceCount:(NSUInteger)instanceCount
              baseInstance:(NSUInteger)baseInstance {
    (void)numberOfPatchControlPoints; (void)patchStart; (void)patchCount;
    (void)patchIndexBuffer; (void)patchIndexBufferOffset;
    (void)controlPointIndexBuffer; (void)controlPointIndexBufferOffset;
    (void)instanceCount; (void)baseInstance;
}

- (void)drawIndexedPatches:(NSUInteger)numberOfPatchControlPoints
          patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer
    patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
   controlPointIndexBuffer:(id<MTLBuffer>)controlPointIndexBuffer
controlPointIndexBufferOffset:(NSUInteger)controlPointIndexBufferOffset
            indirectBuffer:(id<MTLBuffer>)indirectBuffer
      indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    (void)numberOfPatchControlPoints; (void)patchIndexBuffer;
    (void)patchIndexBufferOffset; (void)controlPointIndexBuffer;
    (void)controlPointIndexBufferOffset; (void)indirectBuffer; (void)indirectBufferOffset;
}

- (void)setTileBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    (void)bytes; (void)length; (void)index;
}
- (void)setTileBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    (void)buffer; (void)offset; (void)index;
}
- (void)setTileBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    (void)offset; (void)index;
}
- (void)setTileBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    (void)buffers; (void)offsets; (void)range;
}
- (void)setTileTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    (void)texture; (void)index;
}
- (void)setTileTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    (void)textures; (void)range;
}
- (void)setTileSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    (void)sampler; (void)index;
}
- (void)setTileSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    (void)samplers; (void)range;
}
- (void)setTileSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMinClamp lodMaxClamp:(float)lodMaxClamp atIndex:(NSUInteger)index {
    (void)sampler; (void)lodMinClamp; (void)lodMaxClamp; (void)index;
}
- (void)setTileSamplerStates:(const id<MTLSamplerState> *)samplers lodMinClamps:(const float *)lodMinClamps lodMaxClamps:(const float *)lodMaxClamps withRange:(NSRange)range {
    (void)samplers; (void)lodMinClamps; (void)lodMaxClamps; (void)range;
}
- (void)setTileVisibleFunctionTable:(id<MTLVisibleFunctionTable>)functionTable atBufferIndex:(NSUInteger)bufferIndex {
    (void)functionTable; (void)bufferIndex;
}
- (void)setTileVisibleFunctionTables:(const id<MTLVisibleFunctionTable> *)functionTables withBufferRange:(NSRange)range {
    (void)functionTables; (void)range;
}
- (void)setTileIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)intersectionFunctionTable atBufferIndex:(NSUInteger)bufferIndex {
    (void)intersectionFunctionTable; (void)bufferIndex;
}
- (void)setTileIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> *)intersectionFunctionTables withBufferRange:(NSRange)range {
    (void)intersectionFunctionTables; (void)range;
}
- (void)setTileAccelerationStructure:(id<MTLAccelerationStructure>)accelerationStructure atBufferIndex:(NSUInteger)bufferIndex {
    (void)accelerationStructure; (void)bufferIndex;
}
- (void)dispatchThreadsPerTile:(MTLSize)threadsPerTile {
    (void)threadsPerTile;
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    (void)length; (void)offset; (void)index;
}

- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer withRange:(NSRange)executionRange {
    (void)indirectCommandBuffer;
    (void)executionRange;
}

- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandbuffer
                 indirectBuffer:(id<MTLBuffer>)indirectRangeBuffer
           indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    (void)indirectCommandbuffer;
    (void)indirectBufferOffset;
    [self useResource:indirectRangeBuffer usage:1u stages:MTLRenderStageVertex];
}

- (void)memoryBarrierWithScope:(MTLBarrierScope)scope
                   afterStages:(MTLRenderStages)after
                  beforeStages:(MTLRenderStages)before {
    (void)scope;
    (void)after;
    (void)before;
}

- (void)memoryBarrierWithResources:(const id<MTLResource> *)resources
                             count:(NSUInteger)count
                       afterStages:(MTLRenderStages)after
                      beforeStages:(MTLRenderStages)before {
    (void)resources;
    (void)count;
    (void)after;
    (void)before;
}

- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier {
    (void)sampleBuffer;
    (void)sampleIndex;
    (void)barrier;
}

- (void)setColorAttachmentMap:(MTLLogicalToPhysicalColorAttachmentMap *)mapping {
    (void)mapping;
}

@end

static inline enum a7xx_pixel_format m2a_blit_raw_copy_format(enum a7xx_pixel_format fmt) {
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
    if (fi && fi->is_compressed) {
        return M2A_FMT_RGBA32_UINT;
    }
    if (fmt == M2A_FMT_RGBA8_SRGB) {
        return M2A_FMT_RGBA8_UNORM;
    }
    if (fmt == M2A_FMT_BGRA8_SRGB) {
        return M2A_FMT_BGRA8_UNORM;
    }
    return fmt;
}

@implementation M2ABlitCommandEncoder

- (void)copyFromBuffer:(id<MTLBuffer>)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
              toBuffer:(id<MTLBuffer>)destinationBuffer
     destinationOffset:(NSUInteger)destinationOffset
                  size:(NSUInteger)size {
    [self useResource:sourceBuffer usage:1u];
    [self useResource:destinationBuffer usage:2u];
    if (_ended || !_commandBuffer || ![_commandBuffer coreCmdBuf] || size == 0u) {
        return;
    }
    if ([sourceBuffer isKindOfClass:[M2ABuffer class]] &&
        [destinationBuffer isKindOfClass:[M2ABuffer class]]) {
        struct m2a_bo *srcBO =
            [_commandBuffer bindMirroredInputBuffer:(M2ABuffer *)sourceBuffer
                                             cmdBuf:[_commandBuffer coreCmdBuf]];
        struct m2a_bo *dstBO = [(M2ABuffer *)destinationBuffer coreBO];
        if (!srcBO || !dstBO || sourceOffset >= srcBO->logical_size ||
            destinationOffset >= dstBO->logical_size) {
            return;
        }
        uint64_t maxSrc = srcBO->logical_size - (uint64_t)sourceOffset;
        uint64_t maxDst = dstBO->logical_size - (uint64_t)destinationOffset;
        uint64_t rem = (uint64_t)size;
        if (rem > maxSrc) rem = maxSrc;
        if (rem > maxDst) rem = maxDst;
        if (rem == 0ULL) {
            return;
        }
        if ((rem % 64ULL) != 0ULL || rem > 16384ULL) {
            m2a_plugin_diag_hit(_device, M2A_DIAG_BUF_BLIT_LARGE_OR_UNALIGN,
                                "BUF_BLIT_LARGE_OR_UNALIGN", rem,
                                (uint64_t)sourceOffset | ((uint64_t)destinationOffset << 32));
        }
        struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
        const struct m2a_chip_info *chip =
            (st && st->core_dev) ? m2a_device_chip_info(st->core_dev) : NULL;
        struct m2a_cmdbuf *coreCB = [_commandBuffer coreCmdBuf];
        a7xx_prof_emit_cb_start(coreCB);
        uint64_t sOff = (uint64_t)sourceOffset;
        uint64_t dOff = (uint64_t)destinationOffset;
        while (rem > 0ULL) {
            uint32_t w = 0u, h = 1u;
            uint64_t step = 0ULL;
            if ((sOff & 63ULL) == 0ULL && (dOff & 63ULL) == 0ULL && rem >= 16384ULL) {
                uint64_t rows = rem / 16384ULL;
                if (rows > 16384ULL) rows = 16384ULL;
                w = 16384u;
                h = (uint32_t)rows;
                step = (uint64_t)w * (uint64_t)h;
            } else {
                w = (rem > 16320ULL) ? 16320u : (uint32_t)rem;
                h = 1u;
                step = (uint64_t)w;
            }
            struct m2a_blit_op op;
            memset(&op, 0, sizeof(op));
            op.kind = A7XX_BLIT_COPY_TEX;
            op.chip = chip;
            op.src_bo = srcBO;
            op.src_offset = sOff;
            op.src_format = M2A_FMT_R8_UNORM;
            op.src_pitch = w;
            op.dst_bo = dstBO;
            op.dst_offset = dOff;
            op.dst_format = M2A_FMT_R8_UNORM;
            op.dst_pitch = w;
            op.width = w;
            op.height = h;
            op.flush_after = (rem == step);
            a7xx_hw_emit_blit(coreCB, &op);
            sOff += step;
            dOff += step;
            rem -= step;
        }
        [_commandBuffer markHasGpuWork];
    }
}

- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value {
    [self useResource:buffer usage:2u];
    if (_ended || !_commandBuffer || ![_commandBuffer coreCmdBuf] || range.length == 0u) {
        return;
    }
    if ([buffer isKindOfClass:[M2ABuffer class]]) {
        struct m2a_bo *dstBO = [(M2ABuffer *)buffer coreBO];
        if (!dstBO || range.location >= dstBO->logical_size) {
            return;
        }
        uint64_t maxDst = dstBO->logical_size - (uint64_t)range.location;
        uint64_t rem = (uint64_t)range.length;
        if (rem > maxDst) rem = maxDst;
        if (rem == 0ULL) {
            return;
        }
        if ((rem % 64ULL) != 0ULL || rem > 16384ULL) {
            m2a_plugin_diag_hit(_device, M2A_DIAG_BUF_BLIT_LARGE_OR_UNALIGN,
                                "BUF_BLIT_LARGE_OR_UNALIGN", rem, (uint64_t)range.location);
        }
        struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
        const struct m2a_chip_info *chip =
            (st && st->core_dev) ? m2a_device_chip_info(st->core_dev) : NULL;
        struct m2a_cmdbuf *coreCB = [_commandBuffer coreCmdBuf];
        a7xx_prof_emit_cb_start(coreCB);
        uint64_t dOff = (uint64_t)range.location;
        while (rem > 0ULL) {
            uint32_t w = 0u, h = 1u;
            uint64_t step = 0ULL;
            if ((dOff & 63ULL) == 0ULL && rem >= 16384ULL) {
                uint64_t rows = rem / 16384ULL;
                if (rows > 16384ULL) rows = 16384ULL;
                w = 16384u;
                h = (uint32_t)rows;
                step = (uint64_t)w * (uint64_t)h;
            } else {
                w = (rem > 16320ULL) ? 16320u : (uint32_t)rem;
                h = 1u;
                step = (uint64_t)w;
            }
            struct m2a_blit_op op;
            memset(&op, 0, sizeof(op));
            op.kind = A7XX_BLIT_CLEAR_COLOR;
            op.chip = chip;
            op.dst_bo = dstBO;
            op.dst_offset = dOff;
            op.dst_format = M2A_FMT_R8_UNORM;
            op.dst_pitch = w;
            op.width = w;
            op.height = h;
            op.clear_color[0] = (float)value / 255.0f;
            op.flush_after = (rem == step);
            a7xx_hw_emit_blit(coreCB, &op);
            dOff += step;
            rem -= step;
        }
        [_commandBuffer markHasGpuWork];
    }
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
              toTexture:(id<MTLTexture>)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin {
    [self useResource:sourceTexture usage:1u];
    [self useResource:destinationTexture usage:2u];
    if (_ended || !_commandBuffer || ![_commandBuffer coreCmdBuf] ||
        sourceSize.width == 0u || sourceSize.height == 0u) {
        return;
    }
    if ([sourceTexture isKindOfClass:[M2ATexture class]] &&
        [destinationTexture isKindOfClass:[M2ATexture class]]) {
        M2ATexture *srcTex = (M2ATexture *)sourceTexture;
        M2ATexture *dstTex = (M2ATexture *)destinationTexture;
        if ([srcTex coreBO] && [dstTex coreBO]) {
            struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
            BOOL isBB = m2a_is_backboardd();
            uint32_t srcMip = (uint32_t)sourceLevel + (uint32_t)[srcTex parentRelativeLevel];
            uint32_t dstMip = (uint32_t)destinationLevel + (uint32_t)[dstTex parentRelativeLevel];
            uint32_t srcSlice = (uint32_t)sourceSlice + (uint32_t)[srcTex parentRelativeSlice];
            uint32_t dstSlice = (uint32_t)destinationSlice + (uint32_t)[dstTex parentRelativeSlice];
            struct m2a_bo *srcBO = [srcTex coreBO];
            uint64_t srcOff = (uint64_t)[srcTex bufferOffset];
            struct a7xx_tex_layout srcShLay;
            const struct a7xx_tex_layout *srcLay = [srcTex hwLayout];
            enum a7xx_pixel_format srcCopyFmt = m2a_blit_raw_copy_format([srcTex hwPixelFormat]);
            BOOL checkShadow = (isBB || (st && atomic_load_explicit(&st->bb_shadow_count, memory_order_acquire) > 0u));
            struct m2a_bo *srcShBO = NULL;
            if (checkShadow && srcMip == 0u && srcSlice == 0u &&
                m2a_bb_shadow_lookup_tex(st, srcTex, &srcShBO, &srcShLay, NULL) && srcShBO) {
                srcBO = srcShBO;
                srcOff = 0ULL;
                srcLay = &srcShLay;
                uint32_t bf = m2a_bb_shadow_base_fmt([srcTex hwPixelFormat]);
                srcCopyFmt = bf ? (enum a7xx_pixel_format)bf : M2A_FMT_BGRA8_UNORM;
            }
            struct m2a_bo *dstBO = [dstTex coreBO];
            uint64_t dstOff = (uint64_t)[dstTex bufferOffset];
            struct a7xx_tex_layout dstShLay;
            const struct a7xx_tex_layout *dstLay = [dstTex hwLayout];
            enum a7xx_pixel_format dstCopyFmt = m2a_blit_raw_copy_format([dstTex hwPixelFormat]);
            if (checkShadow && dstTex->_iosurface != NULL) {
                struct m2a_bo *dstShBO = NULL;
                if (dstMip == 0u && dstSlice == 0u && m2a_bb_tex_shadow_eligible(dstTex) &&
                    m2a_bb_shadow_lookup_tex_ex(st, dstTex, &dstShBO, &dstShLay, NULL, NO) && dstShBO) {
                    dstBO = dstShBO;
                    dstOff = 0ULL;
                    dstLay = &dstShLay;
                    uint32_t bf = m2a_bb_shadow_base_fmt([dstTex hwPixelFormat]);
                    dstCopyFmt = bf ? (enum a7xx_pixel_format)bf : M2A_FMT_BGRA8_UNORM;
                    [_commandBuffer markBbShadowDirtySid:(uint32_t)IOSurfaceGetID(dstTex->_iosurface)
                                                shadowBO:dstShBO
                                            shadowLayout:&dstShLay
                                               linearTex:dstTex];
                } else {
                    [_commandBuffer resolveBbDirtyShadowsBeforeCommit];
                    m2a_bb_shadow_invalidate_sid(st, (uint32_t)IOSurfaceGetID(dstTex->_iosurface));
                }
            }
            if (srcCopyFmt != dstCopyFmt) {
                const struct a7xx_format_hw_info *sfi = a7xx_get_format_info(srcCopyFmt);
                const struct a7xx_format_hw_info *dfi = a7xx_get_format_info(dstCopyFmt);
                if (sfi && dfi && sfi->cpp > 0u && sfi->cpp == dfi->cpp &&
                    !sfi->is_depth && !sfi->is_stencil && !dfi->is_depth && !dfi->is_stencil) {
                    bool srcLin = !srcLay || a7xx_tex_mip_tile_mode(srcLay, srcMip) == A7XX_TILE_LINEAR;
                    bool dstLin = !dstLay || a7xx_tex_mip_tile_mode(dstLay, dstMip) == A7XX_TILE_LINEAR;
                    if (srcLin) {
                        srcCopyFmt = dstCopyFmt;
                    } else if (dstLin) {
                        dstCopyFmt = srcCopyFmt;
                    }
                }
            }
            struct m2a_blit_op op;
            memset(&op, 0, sizeof(op));
            op.kind = A7XX_BLIT_COPY_TEX;
            op.chip = (st && st->core_dev) ? m2a_device_chip_info(st->core_dev) : NULL;
            op.src_bo = srcBO;
            op.src_offset = srcOff;
            op.src_layout = srcLay;
            op.src_format = srcCopyFmt;
            op.src_mip = srcMip;
            op.src_layer = srcSlice;
            const struct a7xx_format_hw_info *sfi = a7xx_get_format_info([srcTex hwPixelFormat]);
            const struct a7xx_format_hw_info *dfi = a7xx_get_format_info([dstTex hwPixelFormat]);
            uint32_t sx = (uint32_t)sourceOrigin.x;
            uint32_t sy = (uint32_t)sourceOrigin.y;
            uint32_t dx = (uint32_t)destinationOrigin.x;
            uint32_t dy = (uint32_t)destinationOrigin.y;
            uint32_t cw = (uint32_t)sourceSize.width;
            uint32_t ch = (uint32_t)sourceSize.height;
            if (sfi && sfi->is_compressed) {
                uint32_t sbw = a7xx_fmt_block_w(sfi);
                uint32_t sbh = a7xx_fmt_block_h(sfi);
                sx /= sbw;
                sy /= sbh;
                cw = (cw + sbw - 1u) / sbw;
                ch = (ch + sbh - 1u) / sbh;
            } else if (dfi && dfi->is_compressed) {
                uint32_t dbw = a7xx_fmt_block_w(dfi);
                uint32_t dbh = a7xx_fmt_block_h(dfi);
                cw = (cw + dbw - 1u) / dbw;
                ch = (ch + dbh - 1u) / dbh;
            }
            if (dfi && dfi->is_compressed) {
                dx /= a7xx_fmt_block_w(dfi);
                dy /= a7xx_fmt_block_h(dfi);
            }
            op.src_x = sx;
            op.src_y = sy;
            op.dst_bo = dstBO;
            op.dst_offset = dstOff;
            op.dst_layout = dstLay;
            op.dst_format = dstCopyFmt;
            op.dst_mip = dstMip;
            op.dst_layer = dstSlice;
            op.dst_x = dx;
            op.dst_y = dy;
            op.width = cw;
            op.height = ch;
            op.flush_after = true;
            a7xx_prof_emit_cb_start([_commandBuffer coreCmdBuf]);
            a7xx_hw_emit_blit([_commandBuffer coreCmdBuf], &op);
            [_commandBuffer markHasGpuWork];
        }
    }
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture toTexture:(id<MTLTexture>)destinationTexture {
    MTLOrigin zero = { 0u, 0u, 0u };
    MTLSize sz = {
        sourceTexture ? [sourceTexture width] : 0u,
        sourceTexture ? [sourceTexture height] : 0u,
        sourceTexture ? [sourceTexture depth] : 1u,
    };
    [self copyFromTexture:sourceTexture
              sourceSlice:0u
              sourceLevel:0u
             sourceOrigin:zero
               sourceSize:sz
                toTexture:destinationTexture
         destinationSlice:0u
         destinationLevel:0u
        destinationOrigin:zero];
}

- (void)copyFromBuffer:(id<MTLBuffer>)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
     sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
   sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
            sourceSize:(MTLSize)sourceSize
             toTexture:(id<MTLTexture>)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice
      destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin {
    (void)sourceBytesPerImage;
    [self useResource:sourceBuffer usage:1u];
    [self useResource:destinationTexture usage:2u];
    if (_ended || !_commandBuffer || ![_commandBuffer coreCmdBuf] ||
        sourceSize.width == 0u || sourceSize.height == 0u) {
        return;
    }
    if ([sourceBuffer isKindOfClass:[M2ABuffer class]] &&
        [destinationTexture isKindOfClass:[M2ATexture class]]) {
        M2ABuffer *srcBuf = (M2ABuffer *)sourceBuffer;
        M2ATexture *dstTex = (M2ATexture *)destinationTexture;
        struct m2a_bo *srcBO =
            [_commandBuffer bindMirroredInputBuffer:srcBuf cmdBuf:[_commandBuffer coreCmdBuf]];
        if (srcBO && [dstTex coreBO]) {
            struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
            if ((m2a_is_backboardd() || (st && atomic_load_explicit(&st->bb_shadow_count, memory_order_acquire) > 0u)) &&
                dstTex->_iosurface != NULL) {
                [_commandBuffer resolveBbDirtyShadowsBeforeCommit];
                m2a_bb_shadow_invalidate_sid(st, (uint32_t)IOSurfaceGetID(dstTex->_iosurface));
            }
            struct m2a_blit_op op;
            memset(&op, 0, sizeof(op));
            op.kind = A7XX_BLIT_COPY_BUF_TO_TEX;
            op.chip = (st && st->core_dev) ? m2a_device_chip_info(st->core_dev) : NULL;
            enum a7xx_pixel_format copyFmt = m2a_blit_raw_copy_format([dstTex hwPixelFormat]);
            op.src_bo = srcBO;
            op.src_offset = (uint64_t)sourceOffset;
            op.src_format = copyFmt;
            op.src_pitch = (uint32_t)sourceBytesPerRow;
            op.dst_bo = [dstTex coreBO];
            op.dst_offset = (uint64_t)[dstTex bufferOffset];
            op.dst_layout = [dstTex hwLayout];
            op.dst_format = copyFmt;
            op.dst_mip = (uint32_t)destinationLevel + (uint32_t)[dstTex parentRelativeLevel];
            op.dst_layer = (uint32_t)destinationSlice + (uint32_t)[dstTex parentRelativeSlice];
            const struct a7xx_format_hw_info *dfi = a7xx_get_format_info([dstTex hwPixelFormat]);
            uint32_t dx = (uint32_t)destinationOrigin.x;
            uint32_t dy = (uint32_t)destinationOrigin.y;
            uint32_t cw = (uint32_t)sourceSize.width;
            uint32_t ch = (uint32_t)sourceSize.height;
            if (dfi && dfi->is_compressed) {
                uint32_t dbw = a7xx_fmt_block_w(dfi);
                uint32_t dbh = a7xx_fmt_block_h(dfi);
                dx /= dbw;
                dy /= dbh;
                cw = (cw + dbw - 1u) / dbw;
                ch = (ch + dbh - 1u) / dbh;
            }
            op.dst_x = dx;
            op.dst_y = dy;
            op.width = cw;
            op.height = ch;
            op.flush_after = true;
            a7xx_prof_emit_cb_start([_commandBuffer coreCmdBuf]);
            a7xx_hw_emit_blit([_commandBuffer coreCmdBuf], &op);
            [_commandBuffer markHasGpuWork];
        }
    }
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
               toBuffer:(id<MTLBuffer>)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset
 destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
destinationBytesPerImage:(NSUInteger)destinationBytesPerImage {
    (void)destinationBytesPerImage;
    [self useResource:sourceTexture usage:1u];
    [self useResource:destinationBuffer usage:2u];
    if (_ended || !_commandBuffer || ![_commandBuffer coreCmdBuf] ||
        sourceSize.width == 0u || sourceSize.height == 0u) {
        return;
    }
    if ([sourceTexture isKindOfClass:[M2ATexture class]] &&
        [destinationBuffer isKindOfClass:[M2ABuffer class]]) {
        M2ATexture *srcTex = (M2ATexture *)sourceTexture;
        M2ABuffer *dstBuf = (M2ABuffer *)destinationBuffer;
        if ([srcTex coreBO] && [dstBuf coreBO]) {
            struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
            struct m2a_blit_op op;
            memset(&op, 0, sizeof(op));
            op.kind = A7XX_BLIT_COPY_TEX_TO_BUF;
            op.chip = (st && st->core_dev) ? m2a_device_chip_info(st->core_dev) : NULL;
            enum a7xx_pixel_format copyFmt = m2a_blit_raw_copy_format([srcTex hwPixelFormat]);
            uint32_t srcMip = (uint32_t)sourceLevel + (uint32_t)[srcTex parentRelativeLevel];
            uint32_t srcSlice = (uint32_t)sourceSlice + (uint32_t)[srcTex parentRelativeSlice];
            struct m2a_bo *srcBO = [srcTex coreBO];
            uint64_t srcOff = (uint64_t)[srcTex bufferOffset];
            struct a7xx_tex_layout srcShLay;
            const struct a7xx_tex_layout *srcLay = [srcTex hwLayout];
            struct m2a_bo *srcShBO = NULL;
            if ((m2a_is_backboardd() || (st && atomic_load_explicit(&st->bb_shadow_count, memory_order_acquire) > 0u)) &&
                srcMip == 0u && srcSlice == 0u &&
                m2a_bb_shadow_lookup_tex(st, srcTex, &srcShBO, &srcShLay, NULL) && srcShBO) {
                srcBO = srcShBO;
                srcOff = 0ULL;
                srcLay = &srcShLay;
                uint32_t bf = m2a_bb_shadow_base_fmt([srcTex hwPixelFormat]);
                copyFmt = bf ? (enum a7xx_pixel_format)bf : M2A_FMT_BGRA8_UNORM;
            }
            op.src_bo = srcBO;
            op.src_offset = srcOff;
            op.src_layout = srcLay;
            op.src_format = copyFmt;
            op.src_mip = srcMip;
            op.src_layer = srcSlice;
            const struct a7xx_format_hw_info *sfi = a7xx_get_format_info([srcTex hwPixelFormat]);
            uint32_t sx = (uint32_t)sourceOrigin.x;
            uint32_t sy = (uint32_t)sourceOrigin.y;
            uint32_t cw = (uint32_t)sourceSize.width;
            uint32_t ch = (uint32_t)sourceSize.height;
            if (sfi && sfi->is_compressed) {
                uint32_t sbw = a7xx_fmt_block_w(sfi);
                uint32_t sbh = a7xx_fmt_block_h(sfi);
                sx /= sbw;
                sy /= sbh;
                cw = (cw + sbw - 1u) / sbw;
                ch = (ch + sbh - 1u) / sbh;
            }
            op.src_x = sx;
            op.src_y = sy;
            op.dst_bo = [dstBuf coreBO];
            op.dst_offset = (uint64_t)destinationOffset;
            op.dst_format = copyFmt;
            op.dst_pitch = (uint32_t)destinationBytesPerRow;
            op.width = cw;
            op.height = ch;
            op.flush_after = true;
            a7xx_prof_emit_cb_start([_commandBuffer coreCmdBuf]);
            a7xx_hw_emit_blit([_commandBuffer coreCmdBuf], &op);
            [_commandBuffer markHasGpuWork];
        }
    }
}

- (void)generateMipmapsForTexture:(id<MTLTexture>)texture {
    [self useResource:texture usage:3u];
    if (_ended || !_commandBuffer || ![_commandBuffer coreCmdBuf] ||
        ![texture isKindOfClass:[M2ATexture class]]) {
        return;
    }
    M2ATexture *tex = (M2ATexture *)texture;
    const struct a7xx_format_hw_info *tfi = a7xx_get_format_info([tex hwPixelFormat]);
    struct m2a_bo *bo = [tex coreBO];
    const struct a7xx_tex_layout *layout = [tex hwLayout];
    NSUInteger mips = [tex mipmapLevelCount];
    if (!bo || !layout || mips <= 1u || (tfi && tfi->is_compressed)) {
        return;
    }

    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
    const struct m2a_chip_info *chip =
        (st && st->core_dev) ? m2a_device_chip_info(st->core_dev) : NULL;
    uint32_t baseMip = (uint32_t)[tex parentRelativeLevel];
    uint32_t baseLayer = (uint32_t)[tex parentRelativeSlice];
    uint32_t w = (uint32_t)[tex width];
    uint32_t h = (uint32_t)[tex height];
    NSUInteger layers = [tex arrayLength];

    for (NSUInteger layer = 0u; layer < layers; layer++) {
        uint32_t srcW = w > 0u ? w : 1u;
        uint32_t srcH = h > 0u ? h : 1u;
        for (NSUInteger lvl = 1u; lvl < mips; lvl++) {
            uint32_t dstW = (srcW > 1u) ? (srcW >> 1) : 1u;
            uint32_t dstH = (srcH > 1u) ? (srcH >> 1) : 1u;
            struct m2a_blit_op op;
            memset(&op, 0, sizeof(op));
            op.kind = A7XX_BLIT_COPY_TEX;
            op.chip = chip;
            op.src_bo = bo;
            op.src_offset = (uint64_t)[tex bufferOffset];
            op.src_layout = layout;
            op.src_format = [tex hwPixelFormat];
            op.src_mip = baseMip + (uint32_t)lvl - 1u;
            op.src_layer = baseLayer + (uint32_t)layer;
            op.src_width = srcW;
            op.src_height = srcH;
            op.dst_bo = bo;
            op.dst_offset = (uint64_t)[tex bufferOffset];
            op.dst_layout = layout;
            op.dst_format = [tex hwPixelFormat];
            op.dst_mip = baseMip + (uint32_t)lvl;
            op.dst_layer = baseLayer + (uint32_t)layer;
            op.width = dstW;
            op.height = dstH;
            op.bilinear = true;
            op.flush_after = true;
            a7xx_prof_emit_cb_start([_commandBuffer coreCmdBuf]);
            a7xx_hw_emit_blit([_commandBuffer coreCmdBuf], &op);
            [_commandBuffer markHasGpuWork];
            srcW = dstW;
            srcH = dstH;
        }
    }
}

- (void)synchronizeResource:(id<MTLResource>)resource {
    [self useResource:resource usage:1u];
    if (_ended || !resource) {
        return;
    }
    struct m2a_bo *bo = NULL;
    if ([resource isKindOfClass:[M2ABuffer class]]) {
        bo = [(M2ABuffer *)resource coreBO];
    } else if ([resource isKindOfClass:[M2ATexture class]]) {
        bo = [(M2ATexture *)resource coreBO];
    }
    if (bo) {
        uint64_t bytes = bo->logical_size > 0ULL ? bo->logical_size : bo->alloc_size;
        if (bytes > 0ULL) {
            m2a_bo_sync_cache(bo, 0ULL, bytes, M2A_CACHE_CLEAN | M2A_CACHE_INVALIDATE);
        }
        if (_commandBuffer && [_commandBuffer coreCmdBuf]) {
            a7xx_cb_ensure_end_flush([_commandBuffer coreCmdBuf]);
        }
    }
}

- (void)updateFence:(id<MTLFence>)fence {
    [_commandBuffer retainResourceForLifetime:fence];
}

- (void)waitForFence:(id<MTLFence>)fence {
    [_commandBuffer retainResourceForLifetime:fence];
}

- (void)copyFromBuffer:(id<MTLBuffer>)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
     sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
   sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
            sourceSize:(MTLSize)sourceSize
             toTexture:(id<MTLTexture>)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice
      destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin
               options:(MTLBlitOption)options {
    (void)options;
    [self copyFromBuffer:sourceBuffer
            sourceOffset:sourceOffset
       sourceBytesPerRow:sourceBytesPerRow
     sourceBytesPerImage:sourceBytesPerImage
              sourceSize:sourceSize
               toTexture:destinationTexture
        destinationSlice:destinationSlice
        destinationLevel:destinationLevel
       destinationOrigin:destinationOrigin];
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
               toBuffer:(id<MTLBuffer>)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset
 destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
destinationBytesPerImage:(NSUInteger)destinationBytesPerImage
                options:(MTLBlitOption)options {
    (void)options;
    [self copyFromTexture:sourceTexture
              sourceSlice:sourceSlice
              sourceLevel:sourceLevel
             sourceOrigin:sourceOrigin
               sourceSize:sourceSize
                 toBuffer:destinationBuffer
        destinationOffset:destinationOffset
   destinationBytesPerRow:destinationBytesPerRow
 destinationBytesPerImage:destinationBytesPerImage];
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
              toTexture:(id<MTLTexture>)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
             sliceCount:(NSUInteger)sliceCount
             levelCount:(NSUInteger)levelCount {
    (void)levelCount;
    MTLOrigin zero = { 0u, 0u, 0u };
    MTLSize sz = {
        sourceTexture ? [sourceTexture width] : 0u,
        sourceTexture ? [sourceTexture height] : 0u,
        sourceTexture ? [sourceTexture depth] : 1u,
    };
    for (NSUInteger s = 0u; s < sliceCount; s++) {
        [self copyFromTexture:sourceTexture
                  sourceSlice:sourceSlice + s
                  sourceLevel:sourceLevel
                 sourceOrigin:zero
                   sourceSize:sz
                    toTexture:destinationTexture
             destinationSlice:destinationSlice + s
             destinationLevel:destinationLevel
            destinationOrigin:zero];
    }
}

- (void)getTextureAccessCounters:(id<MTLTexture>)texture
                          region:(MTLRegion)region
                        mipLevel:(NSUInteger)mipLevel
                           slice:(NSUInteger)slice
                   resetCounters:(BOOL)resetCounters
                  countersBuffer:(id<MTLBuffer>)countersBuffer
            countersBufferOffset:(NSUInteger)countersBufferOffset {
    (void)texture; (void)region; (void)mipLevel; (void)slice;
    (void)resetCounters; (void)countersBuffer; (void)countersBufferOffset;
}

- (void)resetTextureAccessCounters:(id<MTLTexture>)texture
                            region:(MTLRegion)region
                          mipLevel:(NSUInteger)mipLevel
                             slice:(NSUInteger)slice {
    (void)texture; (void)region; (void)mipLevel; (void)slice;
}

- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture {
    [self useResource:texture usage:1u];
}

- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture
                               slice:(NSUInteger)slice
                               level:(NSUInteger)level {
    (void)slice; (void)level;
    [self useResource:texture usage:1u];
}

- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture {
    [self useResource:texture usage:1u];
}

- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture
                               slice:(NSUInteger)slice
                               level:(NSUInteger)level {
    (void)slice; (void)level;
    [self useResource:texture usage:1u];
}

- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range {
    (void)buffer; (void)range;
}

- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)source
                      sourceRange:(NSRange)sourceRange
                      destination:(id<MTLIndirectCommandBuffer>)destination
                 destinationIndex:(NSUInteger)destinationIndex {
    (void)source; (void)sourceRange; (void)destination; (void)destinationIndex;
}

- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer
                            withRange:(NSRange)range {
    (void)indirectCommandBuffer; (void)range;
}

- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier {
    (void)sampleBuffer; (void)sampleIndex; (void)barrier;
}

- (void)resolveCounters:(id<MTLCounterSampleBuffer>)sampleBuffer
                inRange:(NSRange)range
      destinationBuffer:(id<MTLBuffer>)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset {
    (void)sampleBuffer; (void)range;
    (void)destinationBuffer; (void)destinationOffset;
}

- (void)copyFromTensor:(id<MTLTensor>)sourceTensor
          sourceOrigin:(MTLTensorExtents *)sourceOrigin
      sourceDimensions:(MTLTensorExtents *)sourceDimensions
              toTensor:(id<MTLTensor>)destinationTensor
     destinationOrigin:(MTLTensorExtents *)destinationOrigin
 destinationDimensions:(MTLTensorExtents *)destinationDimensions {
    (void)sourceTensor; (void)sourceOrigin; (void)sourceDimensions;
    (void)destinationTensor; (void)destinationOrigin; (void)destinationDimensions;
}

- (void)copyFromTensor:(id<MTLTensor>)sourceTensor
          sourceOrigin:(MTLTensorExtents *)sourceOrigin
      sourceDimensions:(MTLTensorExtents *)sourceDimensions
           sourcePlane:(MTLTensorPlaneType)sourcePlane
              toTensor:(id<MTLTensor>)destinationTensor
     destinationOrigin:(MTLTensorExtents *)destinationOrigin
 destinationDimensions:(MTLTensorExtents *)destinationDimensions
      destinationPlane:(MTLTensorPlaneType)destinationPlane {
    (void)sourceTensor; (void)sourceOrigin; (void)sourceDimensions; (void)sourcePlane;
    (void)destinationTensor; (void)destinationOrigin; (void)destinationDimensions; (void)destinationPlane;
}

@end
