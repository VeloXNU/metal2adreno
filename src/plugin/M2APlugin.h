#ifndef M2A_PLUGIN_H
#define M2A_PLUGIN_H

#include <os/lock.h>
#include <pthread.h>
#include <stdatomic.h>

#include "m2a/m2a.h"
#include "m2a/m2a_cb_trace.h"
#include "m2a/m2a_ios_abi.h"
#ifdef M2A_ENABLE_COMPILER
#include "m2a/m2a_compiler.h"
#endif
#include "hw/adreno/adreno_bindless.h"
#include "hw/adreno/adreno_blit.h"
#include "hw/adreno/adreno_pipeline.h"
#include "hw/adreno/adreno_render.h"
#include "hw/adreno/adreno_texture.h"
#include "m2a_metal_shims.h"

#define M2A_PLUGIN_ENV_FORCE_DISABLE "M2A_PLUGIN_FORCE_DISABLE"
#define M2A_PLUGIN_SET_STAGE_BUF     0u
#define M2A_PLUGIN_SET_STAGE_TEX     1u
#define M2A_PLUGIN_SET_STAGE_SAMP    2u
#define M2A_PLUGIN_SET_HEAP_TEX      3u
#define M2A_PLUGIN_SET_HEAP_SAMP     4u
#define M2A_PLUGIN_SET_STAGE_BUF_FS  6u

extern _Atomic bool g_m2a_icon_post_stitch;

@class M2ADevice;
@class M2ACommandQueue;
@class M2ACommandBuffer;
@class M2ABuffer;
@class M2ATexture;
@class M2ALibrary;
@class M2AFunction;
@class M2ARenderPipelineState;
@class M2AComputePipelineState;
@class M2ASamplerState;
@class M2ADepthStencilState;
@class M2AHeap;
@class M2AEvent;
@class M2ASharedEvent;
@class M2AFence;
@class M2AResidencySet;
@class M2AArgumentEncoder;

struct m2a_mirrored_buf_entry {
    uintptr_t       buf_key;
    void           *ext_ptr;
    struct m2a_bo  *bo;
    uint64_t        bytes;
};

struct m2a_iosurface_cache_entry {
    uint32_t       surface_id;
    uintptr_t      base_addr;
    uint64_t       alloc_bytes;
    bool           writable;
    struct m2a_bo *bo;
    void          *retained_surface; /* IOSurfaceRef on __APPLE__ */
    uint64_t       last_used;
    uint64_t       last_used_ns;
};

#define M2A_BB_SHADOW_MAX 12u

struct m2a_bb_ubwc_shadow {
    uint32_t               sid;
    uint32_t               width;
    uint32_t               height;
    uint32_t               base_fmt;
    uint32_t               last_seed;
    uint64_t               last_used;
    BOOL                   valid;
    BOOL                   dpu_ubwc_attempted;
    BOOL                   dpu_ubwc_registered;
    BOOL                   xproc_ubwc_attempted;
    BOOL                   xproc_ubwc_registered;
    BOOL                   xproc_ubwc_pending_reg;
    uint32_t               xproc_registered_seed;
    uint32_t               render_count;
    uint8_t                dpu_ubwc_tries;
    uint64_t               last_dpu_try_ns;
    BOOL                   linear_stale;
    uint64_t               linear_va;
    uint64_t               idle_sync_seq;
    struct m2a_bo         *shadow_bo;
    struct a7xx_tex_layout shadow_layout;
    struct m2a_bo         *linear_bo;
    struct a7xx_tex_layout linear_layout;
    uint32_t               linear_pitch;
    uint32_t               const64_unorm[16];
    uint32_t               const64_srgb[16];
    BOOL                   has_const64_unorm;
    BOOL                   has_const64_srgb;
};

struct m2a_bb_cb_dirty_shadow {
    uint32_t               sid;
    uint32_t               width;
    uint32_t               height;
    uint32_t               base_fmt;
    uint32_t               dirty_x0;
    uint32_t               dirty_y0;
    uint32_t               dirty_x1;
    uint32_t               dirty_y1;
    struct m2a_bo         *shadow_bo;
    struct a7xx_tex_layout shadow_layout;
    struct m2a_bo         *linear_bo;
    uint64_t               linear_offset;
    struct a7xx_tex_layout linear_layout;
    uint32_t               linear_pitch;
};

#define M2A_XPROC_SHADOW_MAX 64u

struct m2a_xproc_ubwc_cache {
    uint32_t               sid;
    uint32_t               width;
    uint32_t               height;
    uint32_t               base_fmt;
    uint32_t               last_seed;
    uint32_t               kernel_gen;
    uint64_t               last_validated_cb_seq;
    uint64_t               last_used;
    BOOL                   valid;
    struct m2a_bo         *shadow_bo;
    struct a7xx_tex_layout shadow_layout;
    uint32_t               const64_unorm[16];
    uint32_t               const64_srgb[16];
    BOOL                   has_const64_unorm;
    BOOL                   has_const64_srgb;
};

struct m2a_unaligned_ios_shadow_entry {
    uintptr_t       key;           /* IOSurfaceID when != 0, else (uintptr_t)IOSurfaceRef */
    bool            is_ptr_key;
    uint32_t        plane;
    uint32_t        aligned_pitch;
    uint64_t        total_bytes;
    struct m2a_bo  *bo;
    pthread_mutex_t io_lock;
    uint32_t        synced_seed;
    bool            seed_valid;
    uint32_t        pending_gpu_writes;
    uint32_t        refcnt;
};

#ifdef M2A_ENABLE_COMPILER
struct m2a_mem_shader_entry {
    uint8_t                digest[32];
    struct m2a_shader_bin *bin;
    struct m2a_bo         *shader_bo;
    bool                   compile_failed;
    bool                   needs_linked_fn;
    int32_t                fail_status;
};

struct m2a_lib_fc_cache_entry {
    char                     *fn_name;
    struct m2a_fc_name_entry *entries;
    uint32_t                  count;
};
#endif

/* Side-table state associated with a dynamically registered M2ADevice (_MTLDevice subclass, 0 added ivars). */
struct m2a_plugin_device_state {
    struct m2a_device    *core_dev;
    void                 *transport_ctx;
    struct m2a_desc_heap *tex_heap;
    struct m2a_desc_heap *samp_heap;
    struct m2a_bo        *null_tex_bo;
    struct m2a_bo        *border_color_bo;
    struct a7xx_sysmem_clear3d *clear3d;
    uint32_t              null_tex_const[16];
    uint32_t              default_samp_const[4];
    BOOL                  has_null_tex_const;
    BOOL                  has_default_samp_const;
    BOOL                  init_hw_emitted;
    pthread_mutex_t       blit_lock;
    struct m2a_queue     *blit_queue;
    BOOL                  blit_init_hw_emitted;
    pthread_mutex_t       mirror_lock;
    struct m2a_mirrored_buf_entry *mirrored_bufs;
    uint32_t              mirrored_count;
    uint32_t              mirrored_cap;
    atomic_uint_fast32_t  mirrored_count_atomic;
    atomic_uint_fast32_t  mirrored_created;
    pthread_mutex_t       surface_cache_lock;
    struct m2a_iosurface_cache_entry *surface_cache;
    uint32_t              surface_cache_count;
    uint32_t              surface_cache_cap;
    pthread_mutex_t                        unaligned_shadow_lock;
    struct m2a_unaligned_ios_shadow_entry **unaligned_shadows;
    uint32_t                               unaligned_shadow_count;
    uint32_t                               unaligned_shadow_cap;
    uint64_t              surface_cache_bytes;
    uint64_t              surface_cache_max_bytes;
    uint32_t              surface_cache_max_entries;
    uint64_t              nocopy_mirror_max_bytes;
    uint64_t              bo_pool_max_bytes;
    uint64_t              surface_cache_tick;
    atomic_uint_fast32_t  surface_trim_counter;
    atomic_uint_fast64_t  surface_cache_hits;
    atomic_uint_fast64_t  surface_cache_misses;
    atomic_uint_fast64_t  surface_cache_sid0;
    atomic_uint_fast64_t  surface_cache_evicts;
    atomic_uint_fast64_t  nocopy_import_cnt;
    atomic_uint_fast64_t  nocopy_import_kib;
    atomic_uint_fast64_t  nocopy_mirror_cnt;
    atomic_uint_fast64_t  nocopy_mirror_kib;
    atomic_uint_fast64_t  iosurf_fallback_cnt;
    atomic_uint_fast64_t  mirror_sync_cnt;
    atomic_uint_fast64_t  mirror_sync_kib;
    atomic_uint_fast64_t  mirror_sync_rs_cnt;
    atomic_uint_fast64_t  mirror_promote_cnt;
    atomic_uint_fast64_t  mirror_promote_kib;
    atomic_uint_fast64_t  bo_stat_last_ns;
    atomic_uint_fast64_t  bo_stat_prev_ic_hit;
    atomic_uint_fast64_t  bo_stat_prev_ic_miss;
    atomic_uint_fast64_t  bo_stat_prev_sid0;
    atomic_uint_fast64_t  bo_stat_prev_evict;
    atomic_uint_fast64_t  bo_stat_prev_nc_cnt;
    atomic_uint_fast64_t  bo_stat_prev_nc_kib;
    atomic_uint_fast64_t  bo_stat_prev_nm_cnt;
    atomic_uint_fast64_t  bo_stat_prev_nm_kib;
    atomic_uint_fast64_t  bo_stat_prev_fb_cnt;
    atomic_uint_fast64_t  bo_stat_prev_bp_hit;
    atomic_uint_fast64_t  bo_stat_prev_bp_miss;
    atomic_uint_fast64_t  bo_stat_prev_ms_cnt;
    atomic_uint_fast64_t  bo_stat_prev_ms_kib;
    atomic_uint_fast64_t  bo_stat_prev_ms_rs_cnt;
    atomic_uint_fast64_t  bo_stat_prev_mp_cnt;
    atomic_uint_fast64_t  bo_stat_prev_mp_kib;
    atomic_uint_fast64_t  bo_stat_prev_cs_skip;
    atomic_uint_fast64_t  bo_stat_prev_cs_run;
    atomic_uint_fast64_t  bo_stat_prev_cs_kib;
    atomic_uint_fast64_t  bo_stat_prev_nc_run;
    atomic_uint_fast64_t  bo_stat_prev_nc_cs_kib;
    atomic_uint_fast64_t  bo_stat_prev_ro_skip;
    atomic_uint_fast64_t  bo_stat_prev_ro_skip_kib;
    atomic_uint_fast64_t  bo_stat_prev_sro_cnt;
    atomic_uint_fast64_t  bo_stat_prev_sro_kib;
    pthread_mutex_t       pso_slab_lock;
    struct m2a_bo       **pso_slabs;
    uint32_t              pso_slab_count;
    uint32_t              pso_slab_cap;
    uint64_t              pso_slab_used;
    pthread_mutex_t       bb_shadow_lock;
    struct m2a_bb_ubwc_shadow bb_shadows[M2A_BB_SHADOW_MAX];
    atomic_uint_fast32_t  bb_shadow_count;
    atomic_uint_fast64_t  bb_shadow_seq;
    atomic_uint_fast64_t  bb_sh_rt_hits;
    atomic_uint_fast64_t  bb_sh_tex_hits;
    atomic_uint_fast64_t  bb_sh_sync_in;
    atomic_uint_fast64_t  bb_sh_res_out;
    atomic_uint_fast64_t  bb_sh_inval;
    atomic_uint_fast64_t  bb_sh_res_px;
    atomic_uint_fast64_t  bb_sh_full_px;
    atomic_uint_fast64_t  bb_sh_dpu_skip;
    atomic_bool           bb_snap_thread_started;
    pthread_mutex_t       xproc_shadow_lock;
    struct m2a_xproc_ubwc_cache xproc_shadows[M2A_XPROC_SHADOW_MAX];
    atomic_uint_fast64_t  xproc_shadow_seq;
    atomic_uint_fast64_t  xproc_cb_seq;
    atomic_uint_fast64_t  xproc_hits;
    atomic_uint_fast64_t  xproc_imports;
    atomic_uint_fast64_t  xproc_misses;
    atomic_uint_fast64_t  xproc_seed_mismatch;
    atomic_uint_fast32_t  xproc_log_stage;
    struct a7xx_depth_stencil_cso default_ds_cso;
    struct a7xx_blend_cso         default_blend_cso;
    struct a7xx_vertex_input_cso  default_vi_cso;
    struct a7xx_rasterizer_cso    default_rast_cso;
    atomic_bool                   default_csos_ready;
    void                 *mem_pressure_src;
    void                 *mem_pressure_queue;
    void                 *idle_trim_timer;
    atomic_uint_fast64_t  idle_trim_last_ns;
    atomic_bool           idle_trim_armed;
#ifdef M2A_ENABLE_COMPILER
    struct m2a_compiler_ctx *compiler_ctx;
    struct m2a_hw_limits     hw_limits;
    struct m2a_shader_pack  *shader_pack;
    char                     shader_cache_dir[512];
    pthread_mutex_t          compiler_lock;
    struct m2a_mem_shader_entry *mem_shader_cache;
    uint32_t                 mem_shader_count;
    uint32_t                 mem_shader_cap;
    atomic_uint_fast32_t     compile_calls;
    atomic_uint_fast32_t     compile_hits;
    atomic_uint_fast64_t     compile_total_us;
    atomic_uint_fast64_t     fc_extract_us;
    atomic_uint_fast64_t     compile_max_us;
    pthread_mutex_t          perf_lock;
    char                     compile_max_name[48];
#endif
    atomic_uint_fast32_t     perf_log_stage;
    uint32_t              accelerator_port;
    uint64_t              registry_id;
    NSString             *name_str;
};

#ifdef __cplusplus
extern "C" {
#endif

BOOL m2a_plugin_is_force_disabled(void);
Class m2a_plugin_register_device_class(void);
id m2a_plugin_create_system_default_device(void);
struct m2a_plugin_device_state *m2a_plugin_device_state_for(id device_obj);
uint64_t m2a_plugin_next_trace_id(void);
enum a7xx_pixel_format m2a_a7xx_format_from_mtl(MTLPixelFormat fmt);
enum m2a_diag_hit_bit {
    M2A_DIAG_SHARED_EVENT_NEW_HANDLE   = 0u,
    M2A_DIAG_SHARED_EVENT_FROM_HANDLE  = 1u,
    M2A_DIAG_SHARED_EVENT_WAIT_TIMEOUT = 2u,
    M2A_DIAG_UNMAPPED_PIXEL_FORMAT     = 3u,
    M2A_DIAG_FALLBACK_SHADER_BO        = 4u,
    M2A_DIAG_COMPILE_FAILED            = 5u,
    M2A_DIAG_SEP_DEPTH_STENCIL_DROP    = 6u,
    M2A_DIAG_BUF_BLIT_LARGE_OR_UNALIGN = 7u,
    M2A_DIAG_STITCHED_LIBRARY          = 8u,
    M2A_DIAG_LINKED_FUNCTIONS          = 9u,
    M2A_DIAG_INDIRECT_DRAW             = 10u,
    M2A_DIAG_SPARSE_COLOR_ATTACH       = 11u,
    M2A_DIAG_FS_STORAGE_IMAGE          = 12u,
    M2A_DIAG_CS_STORAGE_IMAGE          = 13u,
    M2A_DIAG_WRITE_RO_BO               = 14u,
    M2A_DIAG_ARG_ENC                   = 15u,
};
void m2a_plugin_diag_hit(id<MTLDevice> dev, uint32_t bit, const char *tag, uint64_t a, uint64_t b);
void m2a_plugin_note_gpu_write_bo(id<MTLDevice> dev, const struct m2a_bo *bo);
void m2a_plugin_diag_compile_fail(id<MTLDevice> dev, const char *fn_name, int64_t code, uint64_t lib_bytes);
void m2a_plugin_diag_note(id<MTLDevice> dev, const char *kind, const char *key_a,
                          const char *key_b, const char *line);
extern atomic_int g_m2a_bb_cached;
bool m2a_plugin_is_backboardd_slow(void);
static inline bool m2a_plugin_is_backboardd(void) {
    int v = atomic_load_explicit(&g_m2a_bb_cached, memory_order_relaxed);
    return (v >= 0) ? (v != 0) : m2a_plugin_is_backboardd_slow();
}
extern atomic_int g_m2a_bb_prof_cached;
bool m2a_plugin_bb_prof_enabled_slow(void);
static inline bool m2a_plugin_bb_prof_enabled(void) {
    int v = atomic_load_explicit(&g_m2a_bb_prof_cached, memory_order_relaxed);
    return (v >= 0) ? (v != 0) : m2a_plugin_bb_prof_enabled_slow();
}
#ifdef M2A_ENABLE_COMPILER
void m2a_plugin_pack_inline_sampler(struct m2a_device *dev, const struct m2a_inline_sampler *is, uint32_t outDwords4[4]);
#endif
BOOL m2a_plugin_ensure_null_tex(struct m2a_plugin_device_state *st, struct m2a_bo **outBo,
                                uint32_t outDwords16[16]);
void m2a_plugin_ensure_default_samp(struct m2a_plugin_device_state *st, uint32_t outDwords4[4]);
bool m2a_plugin_copy_mirror_range(struct m2a_bo *bo, const void *extPtr, uint64_t totalLen,
                                  uint64_t offset, uint64_t bytes);
bool m2a_plugin_copy_mirror_range_fast(struct m2a_bo *bo, const void *extPtr, uint64_t totalLen,
                                       uint64_t offset, uint64_t bytes);
bool m2a_plugin_copy_mirror_readback(struct m2a_bo *bo, void *extPtr, uint64_t totalLen);
void m2a_plugin_register_mirrored_buffer(id<MTLDevice> dev, M2ABuffer *buf,
                                         void *extPtr, struct m2a_bo *bo, uint64_t bytes);
void m2a_plugin_unregister_mirrored_buffer(id<MTLDevice> dev, M2ABuffer *buf);
void m2a_plugin_sync_mirrored_buffers(id<MTLDevice> dev);
void m2a_plugin_maybe_log_perf(id<MTLDevice> dev);
void m2a_plugin_maybe_log_bo_stat(id<MTLDevice> dev);
BOOL m2a_plugin_single_sample_enabled(void);
m2a_status_t m2a_plugin_import_iosurface_cached(id<MTLDevice> dev, IOSurfaceRef surf,
                                                BOOL needsWrite, struct m2a_bo **outBO);
m2a_status_t m2a_plugin_acquire_unaligned_ios_shadow(id<MTLDevice> dev,
                                                     IOSurfaceRef iosurface,
                                                     uint32_t plane,
                                                     uint32_t aligned_pitch,
                                                     uint64_t total_bytes,
                                                     struct m2a_unaligned_ios_shadow_entry **out_entry);
void m2a_plugin_release_unaligned_ios_shadow(id<MTLDevice> dev,
                                             struct m2a_unaligned_ios_shadow_entry *entry);
void m2a_plugin_trim_iosurface_cache(id<MTLDevice> dev, bool dropAll);
void m2a_plugin_note_daemon_activity(id<MTLDevice> dev);
bool m2a_plugin_alloc_pso_state(id<MTLDevice> dev, const uint32_t *words, uint32_t dwords,
                                struct m2a_bo **outBO, uint64_t *outIOVA);
bool m2a_plugin_alloc_cso_state(id<MTLDevice> dev, const uint32_t *words, uint32_t dwords,
                                struct m2a_bo **outBO, uint64_t *outIOVA, uint32_t *outDwords);
void m2a_plugin_ensure_default_csos(id<MTLDevice> dev, struct m2a_plugin_device_state *st);
void m2a_bb_shadow_invalidate_sid(struct m2a_plugin_device_state *st, uint32_t sid);
void m2a_plugin_send_log_note_async(id<MTLDevice> dev, const char *line);
void m2a_plugin_send_log_notes_async(id<MTLDevice> dev, NSArray<NSString *> *lines);
void m2a_plugin_log_bb_stall(id<MTLDevice> dev, const char *op, uint64_t t0Ns, uint64_t sz, uint64_t threshUs);
uint64_t m2a_plugin_tls_res_ns_get(void);
void m2a_plugin_tls_res_reset_cb(void);
void m2a_plugin_tls_res_top(const char **outOp, uint64_t *outMaxUs, uint32_t *outCnt);
void m2a_plugin_preload_shader_cache_async(id<MTLDevice> dev);

#ifdef __cplusplus
}
#endif

/* --------------------------------------------------------------------------
 * Base Object & Device Registration Helpers
 * -------------------------------------------------------------------------- */

@interface M2AObject : NSObject {
@protected
    id<MTLDevice> _device;
    NSString     *_label;
    uint64_t      _traceObjectID;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device;
- (id<MTLDevice>)device;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
- (uint64_t)globalTraceObjectID;
- (void)setResponsibleProcess:(int)pid;
@end

@interface M2APluginLoader : NSObject
@end

/* Template class whose methods are grafted onto the dynamically allocated _MTLDevice subclass. */
@interface M2ADeviceMethods : NSObject
- (BOOL)isFramebufferReadSupported;
@end

/* --------------------------------------------------------------------------
 * Residency Set & Fence
 * -------------------------------------------------------------------------- */

@interface M2AResidencySet : M2AObject <MTLResidencySet> {
@private
    struct m2a_residency_set *_coreResidencySet;
    NSMutableArray           *_allocations;
    NSMutableArray           *_mirroredBuffers;
    atomic_uint_fast32_t      _mirroredCount;
    uint64_t                  _generation;
    uint64_t                  _allocatedSize;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLResidencySetDescriptor *)descriptor
                         error:(NSError **)error;
- (struct m2a_residency_set *)coreResidencySet;
- (uint32_t)mirroredBufferCount;
- (NSArray *)copyMirroredBuffers;
- (uint64_t)generation;
- (BOOL)containsAllocation:(id<MTLAllocation>)allocation;
- (NSArray *)allAllocations;
- (void)requestResidency;
- (void)endResidency;
@end

@interface M2AFence : M2AObject <MTLFence> {
@private
    uint64_t _syncID;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device syncID:(uint64_t)syncID;
- (uint64_t)syncID;
@end

/* --------------------------------------------------------------------------
 * Command Queue, Command Buffer & Encoders
 * -------------------------------------------------------------------------- */

@interface M2ACommandQueue : M2AObject <MTLCommandQueue> {
@private
    struct m2a_queue     *_coreQueue;
    dispatch_queue_t      _completionQueue;
    dispatch_queue_t      _submitQueue;
    pthread_mutex_t       _queueLock;
    NSMutableArray       *_residencySets;
    atomic_uint_fast32_t  _pendingAsyncCommits;
    atomic_uint_fast32_t  _residencyCount;
    NSUInteger            _fgPriority;
    NSUInteger            _bgPriority;
    NSUInteger            _maxCommandBufferCount;
    BOOL                  _profilingEnabled;
    BOOL                  _skipRender;
    BOOL                  _executionEnabled;
    int                   _backgroundTrackingPID;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device
                   maxBuffers:(NSUInteger)maxCommandBufferCount;
- (struct m2a_queue *)coreQueue;
- (dispatch_queue_t)completionQueue;
- (void)setCompletionQueue:(dispatch_queue_t)queue;
- (dispatch_queue_t)copyRetainedCompletionQueue;
- (dispatch_queue_t)submitQueue;
- (uint32_t)pendingAsyncCommits;
- (void)incrementPendingAsyncCommits;
- (void)decrementPendingAsyncCommits;
- (BOOL)hasResidencySets;
- (NSArray *)snapshotResidencySets;
- (void)setSubmissionQueue:(dispatch_queue_t)queue;
- (NSUInteger)maxCommandBufferCount;
- (BOOL)isProfilingEnabled;
- (void)setProfilingEnabled:(BOOL)enabled;
- (BOOL)skipRender;
- (void)setSkipRender:(BOOL)skip;
- (BOOL)executionEnabled;
- (void)setExecutionEnabled:(BOOL)enabled;
- (BOOL)commitSynchronously;
- (NSInteger)qosRelativePriority;
- (int)backgroundTrackingPID;
- (void)setBackgroundTrackingPID:(int)pid;
- (NSUInteger)getGPUPriority;
- (NSUInteger)getBackgroundGPUPriority;
- (BOOL)setGPUPriority:(NSUInteger)priority;
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority;
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(unsigned short)offset;
- (BOOL)_setGPUPriority:(NSUInteger)fg backgroundPriority:(NSUInteger)bg;
- (void)finish;
- (void)insertDebugCaptureBoundary;
@end

@interface M2ACommandBuffer : M2AObject <MTLCommandBuffer> {
@package
    BOOL                 _retainedReferences;
    NSMutableArray      *_retainedObjects;
    uintptr_t            _retainedCache[256];
    os_unfair_lock       _retainLock;
    struct m2a_plugin_device_state *_devState;
    BOOL                 _isBB;
    BOOL                 _bbProf;
    BOOL                 _singleSample;
    uint32_t             _iconPostRpCnt;
    uint32_t             _iconPostCsCnt;
    uint32_t             _iconPostBlitCnt;
    uint32_t             _iconPostW;
    uint32_t             _iconPostH;
@private
    M2ACommandQueue     *_queue;
    struct m2a_cmdbuf   *_coreCmdBuf;
    MTLCommandBufferStatus _status;
    MTLCommandBufferErrorOption _errorOptions;
    NSError             *_error;
    NSMutableDictionary *_userDictionary;
    NSMutableArray      *_scheduledHandlers;
    NSMutableArray      *_completedHandlers;
    NSMutableArray      *_pendingSharedWaits;
    NSMutableArray      *_mirroredBuffers;
    NSMutableArray      *_mirroredBufferTargets;
    NSMutableArray      *_mirroredReadbackBuffers;
    NSMutableArray      *_hostImportDirtyBOs;
    NSMutableArray      *_unalignedIosReadTextures;
    NSMutableArray      *_unalignedIosWriteTextures;
    NSMutableArray      *_usedResidencySets;
    BOOL                 _usedResidencySet;
    dispatch_group_t     _completionGroup;
    NSUInteger           _protectionOptions;
    double               _kernelStartTime;
    double               _kernelEndTime;
    double               _gpuStartTime;
    double               _gpuEndTime;
    BOOL                 _committed;
    BOOL                 _hasGpuWork;
    BOOL                 _commitSubmitted;
    BOOL                 _scheduledDelivered;
    BOOL                 _schedRunning;
    BOOL                 _wroteCrossProcIOSurface;
    BOOL                 _deferSchedToComplete;
    BOOL                 _profEnc;
    pthread_t            _schedThread;
    pthread_mutex_t      _stateLock;
    pthread_mutex_t      _schedLock;
    pthread_cond_t       _schedCond;
    uint64_t             _createTimeNs;
    uint64_t             _createCpuNs;
    uint64_t             _encodeCpuNs;
    uint64_t             _createResNs;
    uint64_t             _encodeResNs;
    uint32_t             _commitCpuId;
    const char          *_encodeTopOp;
    uint64_t             _encodeTopOpUs;
    uint32_t             _encodeResCnt;
    uint64_t             _submitTimeNs;
    uint64_t             _m2aEncWallNs;
    uint64_t             _m2aEncOpenNs;
    uint64_t             _m2aInTicks;
    uint64_t             _bbRpInitNs;
    uint64_t             _bbRpEndNs;
    uint32_t             _bbRpCount;
    uint32_t             _bbDrawCount;
    struct m2a_cb_recorder *_traceRec;
    struct m2a_bb_cb_dirty_shadow _bbDirtyShadows[M2A_BB_SHADOW_MAX];
    uint32_t             _bbDirtyShadowCount;
    uint32_t             _xprocDeferredSids[M2A_BB_SHADOW_MAX];
    uint32_t             _xprocDeferredSidCount;
    uint32_t             _xprocPendingRegSids[M2A_BB_SHADOW_MAX];
    uint32_t             _xprocPendingRegCount;
    uint64_t             _xprocCbSeq;
}
- (instancetype)initWithQueue:(M2ACommandQueue *)queue retainedReferences:(BOOL)retained;
- (struct m2a_cmdbuf *)coreCmdBuf;
- (struct m2a_cb_recorder *)traceRecorder;
- (BOOL)usedResidencySet;
- (BOOL)profEnc;
- (void)markHasGpuWork;
- (void)markWroteCrossProcIOSurface;
- (void)_markM2aEncStart;
- (void)_markM2aEncEnd;
- (void)_addM2aInTicks:(uint64_t)ticks;
- (void)_addBbRpEndNs:(uint64_t)ns;
- (void)_noteBbDraw;
- (void)markBbShadowDirtySid:(uint32_t)sid
                    shadowBO:(struct m2a_bo *)shBO
                shadowLayout:(const struct a7xx_tex_layout *)shLayout
                   linearTex:(M2ATexture *)linTex;
- (void)expandBbShadowDirtySid:(uint32_t)sid
                            x0:(uint32_t)x0
                            y0:(uint32_t)y0
                            x1:(uint32_t)x1
                            y1:(uint32_t)y1;
- (void)resolveBbDirtyShadowsBeforeCommit;
- (void)resolveBbDirtyShadowsForCommit:(BOOL)deferDpuUbwc;
- (void)retainResourceForLifetime:(id)resource;
- (struct m2a_bo *)bindMirroredInputBuffer:(M2ABuffer *)buffer cmdBuf:(struct m2a_cmdbuf *)coreCB;
- (void)trackMirroredBuffer:(M2ABuffer *)buffer;
- (void)trackMirroredReadbackBuffer:(M2ABuffer *)buffer;
- (void)trackHostImportBO:(struct m2a_bo *)bo isWrite:(BOOL)isWrite;
- (void)trackUnalignedIOSurfaceTexture:(M2ATexture *)texture isWrite:(BOOL)isWrite;
- (NSMutableDictionary *)userDictionary;
- (void)setResponsibleTaskIDs:(const unsigned int *)ids count:(NSUInteger)count;
- (NSUInteger)protectionOptions;
- (void)setProtectionOptions:(NSUInteger)options;
- (MTLCommandBufferErrorOption)errorOptions;
- (void)setErrorOptions:(MTLCommandBufferErrorOption)options;
- (BOOL)commitAndWaitUntilSubmitted;
- (double)kernelStartTime;
- (double)kernelEndTime;
- (double)GPUStartTime;
- (double)GPUEndTime;
- (NSArray *)logs;
- (void)encodeCacheHintTag:(uint64_t)tag resourceGroups:(const id *)groups count:(NSUInteger)count;
- (void)encodeCacheHintFinalize:(uint64_t)tag resourceGroups:(const id *)groups count:(NSUInteger)count;
- (id<MTLComputeCommandEncoder>)computeCommandEncoder;
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)dispatchType;
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)descriptor;
- (id<MTLBlitCommandEncoder>)blitCommandEncoder;
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value;
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value;
- (void)presentDrawable:(id<MTLDrawable>)drawable;
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(NSTimeInterval)presentationTime;
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(NSTimeInterval)duration;
- (void)_deliverHandlersWithStatus:(m2a_status_t)status;
- (void)_deliverHandlersWithStatus:(m2a_status_t)status gpuEndTime:(double)gpuEndTime;
@end

@interface M2ABaseEncoder : M2AObject <MTLCommandEncoder> {
@protected
    M2ACommandBuffer *_commandBuffer;
    BOOL              _ended;
}
- (instancetype)initWithCommandBuffer:(M2ACommandBuffer *)commandBuffer;
- (M2ACommandBuffer *)commandBuffer;
- (void)useResidencySet:(id<MTLResidencySet>)residencySet;
- (void)useResidencySets:(const id<MTLResidencySet> *)residencySets count:(NSUInteger)count;
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage;
- (void)useResources:(const id<MTLResource> *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage;
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages;
- (void)useResources:(const id<MTLResource> *)resources
               count:(NSUInteger)count
               usage:(MTLResourceUsage)usage
              stages:(MTLRenderStages)stages;
- (void)useHeap:(id<MTLHeap>)heap;
- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)count;
- (void)useHeap:(id<MTLHeap>)heap stages:(MTLRenderStages)stages;
- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)count stages:(MTLRenderStages)stages;
@end

@interface M2AComputeCommandEncoder : M2ABaseEncoder <MTLComputeCommandEncoder> {
@private
    MTLDispatchType           _dispatchType;
    M2AComputePipelineState  *_pipeline;
    M2ABuffer                *_boundBuffers[31];
    NSUInteger                _boundBufferOffsets[31];
    struct m2a_bo            *_inlineBOs[31];
    NSUInteger                _inlineSizes[31];
    uint32_t                  _boundBufferMask;
    M2ATexture               *_boundTextures[32];
    M2ASamplerState          *_boundSamplers[16];
    NSUInteger                _tgMemLengths[31];
    uint32_t                  _tgMemTotal;
    BOOL                      _encodingFailed;
}
- (instancetype)initWithCommandBuffer:(M2ACommandBuffer *)commandBuffer
                         dispatchType:(MTLDispatchType)dispatchType;
- (MTLDispatchType)dispatchType;
- (void)setComputePipelineState:(id<MTLComputePipelineState>)state;
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range;
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index;
- (void)setTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range;
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index;
- (void)setSamplerState:(id<MTLSamplerState>)sampler
            lodMinClamp:(float)lodMinClamp
            lodMaxClamp:(float)lodMaxClamp
                atIndex:(NSUInteger)index;
- (void)setSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range;
- (void)setSamplerStates:(const id<MTLSamplerState> *)samplers
            lodMinClamps:(const float *)lodMinClamps
            lodMaxClamps:(const float *)lodMaxClamps
               withRange:(NSRange)range;
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)dispatchThreadgroups:(MTLSize)threadgroupsPerGrid threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup;
- (void)dispatchThreads:(MTLSize)threadsPerGrid threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup;
- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer
                          indirectBufferOffset:(NSUInteger)indirectBufferOffset
                         threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup;
- (void)updateFence:(id<MTLFence>)fence;
- (void)waitForFence:(id<MTLFence>)fence;
@end

struct m2a_rp_oob_bounce {
    struct m2a_bo               *bounce_bos[M2A_A7XX_MAX_MRTS];
    struct m2a_bo               *orig_bos[M2A_A7XX_MAX_MRTS];
    uint64_t                     orig_offsets[M2A_A7XX_MAX_MRTS];
    const struct a7xx_tex_layout *orig_layouts[M2A_A7XX_MAX_MRTS];
    enum a7xx_pixel_format       orig_formats[M2A_A7XX_MAX_MRTS];
    uint32_t                     orig_pitches[M2A_A7XX_MAX_MRTS];
    uint32_t                     orig_mips[M2A_A7XX_MAX_MRTS];
    uint32_t                     orig_layers[M2A_A7XX_MAX_MRTS];
    struct a7xx_tex_layout       bounce_layouts[M2A_A7XX_MAX_MRTS];
    uint32_t                     bounce_mask;
    uint32_t                     store_mask;
    uint8_t                      reason;
};

struct m2a_rp_trace_state {
    uint32_t                     rp_idx;
    BOOL                         has_rp;
    uint32_t                     color_mips[M2A_A7XX_MAX_MRTS];
    uint8_t                      color_ubwc[M2A_A7XX_MAX_MRTS];
    BOOL                         ds_ubwc;
    struct m2a_bo               *vs_buf_bos[31];
    uint64_t                     vs_buf_offsets[31];
    uint64_t                     vs_buf_sizes[31];
    uint32_t                     vs_buf_mask;
    struct m2a_bo               *fs_buf_bos[31];
    uint64_t                     fs_buf_offsets[31];
    uint64_t                     fs_buf_sizes[31];
    uint32_t                     fs_buf_mask;
    M2ATexture                  *vs_textures[32];
    M2ATexture                  *fs_textures[32];
    M2ASamplerState             *vs_samplers[16];
    M2ASamplerState             *fs_samplers[16];
};

struct m2a_rp_sh_bin {
    char     fn[14];
    uint16_t draws;
    uint16_t ep;
    uint16_t code_kb;
    uint32_t kpx;
    uint64_t work;
};

@interface M2ARenderCommandEncoder : M2ABaseEncoder <MTLRenderCommandEncoder> {
@package
    uintptr_t                    _encRetainedCache[16];
@private
    M2ARenderPipelineState      *_pipeline;
    M2ADepthStencilState        *_depthStencil;
    struct a7xx_render_encoder  *_hwEnc;
    struct m2a_render_pass       _passDesc;
    struct a7xx_rasterizer_desc  _rastDesc;
    struct a7xx_rasterizer_cso   _rastCSO[2];
    uint8_t                      _rastCSOSlot;
    BOOL                         _rastDirty;
    struct a7xx_viewport_scissor_desc _vpDesc;
    struct a7xx_viewport_scissor_cso  _vpCSO[2];
    uint8_t                           _vpCSOSlot;
    BOOL                         _vpDirty;
    struct m2a_plugin_device_state *_devState;
    struct m2a_cmdbuf              *_coreCB;
    BOOL                         _rastIsDefault;
    BOOL                         _vsStageBufBound;
    BOOL                         _fsStageBufBound;
    uint8_t                      _packedVsUboSlots;
    uint8_t                      _packedVsIboSlots;
    uint8_t                      _packedFsUboSlots;
    uint8_t                      _packedFsIboSlots;
    BOOL                         _stageTexBound;
    int32_t                      _packedTexVsMax;
    int32_t                      _packedTexFsMax;
    BOOL                         _stageSampBound;
    M2ARenderPipelineState      *_boundSampPso;
    BOOL                         _boundSampHasInline;
    BOOL                         _boundSampVsUses;
    BOOL                         _boundSampFsUses;
    struct m2a_bo               *_vsBufBOs[31];
    uint64_t                     _vsBufOffsets[31];
    uint64_t                     _vsBufSizes[31];
    uint32_t                     _vsBufMask;
    uint32_t                     _vsBufSlabMask;
    struct m2a_bo               *_fsBufBOs[31];
    uint64_t                     _fsBufOffsets[31];
    uint64_t                     _fsBufSizes[31];
    uint32_t                     _fsBufMask;
    uint32_t                     _fsBufSlabMask;
    BOOL                         _vsStageBufDirty;
    BOOL                         _fsStageBufDirty;
    M2ATexture                  *_vsTexs[32];
    uint32_t                     _vsTexMask;
    M2ATexture                  *_fsTexs[32];
    uint32_t                     _fsTexMask;
    BOOL                         _stageTexDirty;
    M2ASamplerState             *_vsSamps[16];
    uint32_t                     _vsSampMask;
    M2ASamplerState             *_fsSamps[16];
    uint32_t                     _fsSampMask;
    BOOL                         _stageSampDirty;
    struct m2a_bo               *_vbBOs[31];
    uint64_t                     _vbOffsets[31];
    uint32_t                     _vbSizes[31];
    uint32_t                     _vbStrides[31];
    uint32_t                     _vbDynStrideMask;
    uint32_t                     _vbMask;
    uint32_t                     _vbSlabMask;
    BOOL                         _vbDirty;
    int8_t                       _colorSlotMap[M2A_A7XX_MAX_MRTS];
    M2ATexture                  *_colorResolveTextures[M2A_A7XX_MAX_MRTS];
    uint16_t                     _colorResolveLevels[M2A_A7XX_MAX_MRTS];
    uint16_t                     _colorResolveSlices[M2A_A7XX_MAX_MRTS];
    M2ATexture                  *_colorSrcTextures[M2A_A7XX_MAX_MRTS];
    uint16_t                     _colorSrcLevels[M2A_A7XX_MAX_MRTS];
    uint16_t                     _colorSrcSlices[M2A_A7XX_MAX_MRTS];
    uint32_t                     _singleSampleResolveMask;
    uint32_t                     _singleSampleRedirectMask;
    uint32_t                     _color0IosId;
    struct m2a_bo               *_color0ShadowBO;
    struct a7xx_tex_layout       _color0ShadowLayout;
    BOOL                         _hasColor0Shadow;
    uint32_t                     _color0ShadowSid;
    BOOL                         _color0ShadowStore;
    BOOL                         _isBB;
    BOOL                         _bbProf;
    uint8_t                      _colorResolveMask;
    uint8_t                      _colorSrcMask;
    uint8_t                      _colorIosMask;
    BOOL                         _usedHeap;
    BOOL                         _nullTexAttached;
    enum a7xx_store_op           _depthStoreOp;
    enum a7xx_store_op           _stencilStoreOp;
    BOOL                         _hasDepthAttachment;
    BOOL                         _hasStencilAttachment;
    BOOL                         _heapsBound;
    BOOL                         _encodingFailed;
    BOOL                         _profEnc;
    BOOL                         _stageObjsRetainedByCB;
    BOOL                         _shHistActive;
    uint8_t                      _shHistCnt;
    struct m2a_rp_sh_bin         _shHist[4];
    char                         _g24LastFn[16];
    uint32_t                     _stencilRefFront;
    uint32_t                     _stencilRefBack;
    float                        _blendColor[4];
    BOOL                         _blendColorSet;
    BOOL                         _stencilRefSet;
    float                        _depthBias;
    float                        _depthBiasSlope;
    float                        _depthBiasClamp;
    struct m2a_rp_oob_bounce    *_oobBounce;
    uint8_t                      _pendingOobMask;
    uint8_t                      _pendingOobReason;
    struct m2a_rp_trace_state   *_traceState;
    BOOL                         _g24Track;
    BOOL                         _wpTrack;
    uint32_t                     _wpMaxCode;
    char                         _wpTopFn[16];
    M2ARenderPipelineState      *_g24LastPso;
    uint32_t                     _g24PipeSwitches;
    uint32_t                     _g24MaxFr;
    uint32_t                     _g24MaxHr;
    uint32_t                     _g24MaxPvt;
    uint32_t                     _g24MaxCode;
    uint8_t                      _g24StxCnt;
    uint8_t                      _g24StxLin;
    uint8_t                      _g24StxUbwc;
    uint8_t                      _g24StxIos;
    uint8_t                      _g24LtxSlot;
    uint8_t                      _g24LtxFmt;
    uint8_t                      _g24LtxSm;
    uint8_t                      _g24LtxBuf;
    uint16_t                     _g24LtxU;
    uint32_t                     _g24LtxW;
    uint32_t                     _g24LtxH;
    uint32_t                     _g24PvtDraws;
    uint32_t                     _g24S64Draws;
    uint32_t                     _g24EpDraws;
    uint64_t                     _lastDrawPreTicks;
    uint64_t                     _lastDrawStartTicks;
    uint64_t                     _lastDrawFlushTicks;
    uint64_t                     _lastDrawEmitTicks;
    uint32_t                     _g24LastIsS64;
    uint32_t                     _g24LastIsEp;
    uint32_t                     _g24LastHasPvt;
    uint32_t                     _g24LastCodeBytes;
    BOOL                         _g24D0Recorded;
    uint8_t                      _g24D0L0;
    uint8_t                      _g24D0F1;
    uint8_t                      _g24D0Fb;
    uint8_t                      _g24D0Bl;
    uint8_t                      _g24D0Wm;
    uint8_t                      _g24D0Kill;
    uint8_t                      _g24D0Sc;
    uint8_t                      _g24D0Ios;
    uint8_t                      _g24D0Tm;
    uint8_t                      _g24D0Ub;
    uint8_t                      _g24D0Pt;
    uint8_t                      _g24D0Va;
    uint8_t                      _g24D0Af;
    uint8_t                      _g24D0As;
    uint8_t                      _g24D0VbIdx;
    uint16_t                     _g24D0VbMask;
    uint32_t                     _g24D0Pitch;
    uint32_t                     _g24D0VbSz;
    float                        _g24D0Floats[8];
    uint8_t                      _g24D0HasFloats;
    uint8_t                      _g24D0Elided;
    uint8_t                      _g24D0Rej;
    uint8_t                      _g24D0Indexed;
    uint8_t                      _g24D0TilesElided;
    uint8_t                      _g24InitLoadOp;
    BOOL                         _g24CoverClosed;
    BOOL                         _c3D0Recorded;
    BOOL                         _c3D0SnapSampled;
    BOOL                         _c3D0Elided;
    uint8_t                      _c3D0Rej;
    uint8_t                      _c3D0St;
    uint32_t                     _c3D0Vbm;
    float                        _c3D0Fl[8];
    uint8_t                      _c3D0Bl;
    uint8_t                      _c3D0Wm;
    uint8_t                      _c3D0Kill;
    uint8_t                      _c3D0Sc;
    uint8_t                      _c3D0Pt;
    uint8_t                      _c3D0Ix;
    uint32_t                     _c3D0Vc;
    char                         _c3D0Fn[32];
    char                         _c3D0Vf[32];
    uint8_t                      _g24D0Stride;
    float                        _g24D0Vb2[16];
    uint32_t                     _g24D0Vb2Sz;
    uint32_t                     _g24D0Vc;
    char                         _g24D0Fn[48];
    char                         _g24D0Vfn[48];
    char                         _g24TopFn[48];
    char                         _g24FbFn[48];
}
- (instancetype)initWithCommandBuffer:(M2ACommandBuffer *)commandBuffer
                           descriptor:(MTLRenderPassDescriptor *)descriptor;
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipelineState;
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setVertexBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range;
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)setFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setFragmentBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range;
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)setVertexTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index;
- (void)setVertexTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range;
- (void)setFragmentTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index;
- (void)setFragmentTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range;
- (void)setFragmentTexture:(id<MTLTexture>)texture
            atTextureIndex:(NSUInteger)textureIndex
              samplerState:(id<MTLSamplerState>)sampler
            atSamplerIndex:(NSUInteger)samplerIndex;
- (void)setVertexTexture:(id<MTLTexture>)texture
          atTextureIndex:(NSUInteger)textureIndex
            samplerState:(id<MTLSamplerState>)sampler
          atSamplerIndex:(NSUInteger)samplerIndex;
- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index;
- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler
                  lodMinClamp:(float)lodMinClamp
                  lodMaxClamp:(float)lodMaxClamp
                      lodBias:(float)lodBias
                      atIndex:(NSUInteger)index;
- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index;
- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler
                    lodMinClamp:(float)lodMinClamp
                    lodMaxClamp:(float)lodMaxClamp
                        lodBias:(float)lodBias
                        atIndex:(NSUInteger)index;
- (void)setDepthStencilState:(id<MTLDepthStencilState>)depthStencilState;
- (void)setViewport:(MTLViewport)viewport;
- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count;
- (void)setScissorRect:(MTLScissorRect)rect;
- (void)setScissorRects:(const MTLScissorRect *)scissorRects count:(NSUInteger)count;
- (void)setCullMode:(MTLCullMode)cullMode;
- (void)setFrontFacingWinding:(MTLWinding)frontFacingWinding;
- (void)setTriangleFillMode:(MTLTriangleFillMode)fillMode;
- (void)setDepthBias:(float)depthBias slopeScale:(float)slopeScale clamp:(float)clamp;
- (void)setDepthClipMode:(MTLDepthClipMode)depthClipMode;
- (void)setBlendColorRed:(float)red green:(float)green blue:(float)blue alpha:(float)alpha;
- (void)setStencilReferenceValue:(uint32_t)referenceValue;
- (void)setStencilFrontReferenceValue:(uint32_t)frontReferenceValue backReferenceValue:(uint32_t)backReferenceValue;
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset;
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType vertexStart:(NSUInteger)vertexStart vertexCount:(NSUInteger)vertexCount;
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount
         instanceCount:(NSUInteger)instanceCount;
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount
         instanceCount:(NSUInteger)instanceCount
          baseInstance:(NSUInteger)baseInstance;
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset;
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
                instanceCount:(NSUInteger)instanceCount
                   baseVertex:(NSInteger)baseVertex
                 baseInstance:(NSUInteger)baseInstance;
- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages;
- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages;
@end

@interface M2ABlitCommandEncoder : M2ABaseEncoder <MTLBlitCommandEncoder>
- (void)copyFromBuffer:(id<MTLBuffer>)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
              toBuffer:(id<MTLBuffer>)destinationBuffer
     destinationOffset:(NSUInteger)destinationOffset
                  size:(NSUInteger)size;
- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value;
- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
              toTexture:(id<MTLTexture>)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin;
- (void)copyFromTexture:(id<MTLTexture>)sourceTexture toTexture:(id<MTLTexture>)destinationTexture;
- (void)copyFromBuffer:(id<MTLBuffer>)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
     sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
   sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
            sourceSize:(MTLSize)sourceSize
             toTexture:(id<MTLTexture>)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice
      destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin;
- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
               toBuffer:(id<MTLBuffer>)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset
 destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
destinationBytesPerImage:(NSUInteger)destinationBytesPerImage;
- (void)generateMipmapsForTexture:(id<MTLTexture>)texture;
- (void)synchronizeResource:(id<MTLResource>)resource;
- (void)updateFence:(id<MTLFence>)fence;
- (void)waitForFence:(id<MTLFence>)fence;
@end

/* --------------------------------------------------------------------------
 * Resources, Pipelines, Libraries, Heaps & Events
 * -------------------------------------------------------------------------- */

@interface M2ABuffer : M2AObject <MTLBuffer> {
@package
    struct m2a_bo     *_bo;
    void              *_externalPtr;
    void             (^_deallocator)(void *pointer, NSUInteger length);
    NSUInteger         _length;
    MTLResourceOptions _options;
    id<MTLHeap>        _parentHeap;
    NSUInteger         _heapOffset;
    os_unfair_lock     _promoteLock;
    atomic_uint_fast32_t _mirrorSyncCount;
    atomic_uint_fast32_t _pendingSyncs;
    atomic_uint_fast32_t _pendingReadbacks;
    atomic_bool        _mirrorPinned;
    atomic_bool        _mirrorPromoteFailed;
    BOOL               _mirrored;
    BOOL               _mirrorInitialized;
    BOOL               _hasBackingTextures;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device
                        length:(NSUInteger)length
                       options:(MTLResourceOptions)options
                         bytes:(const void *)bytes
                    noCopyPtr:(void *)noCopyPtr
                   deallocator:(void (^)(void *pointer, NSUInteger length))deallocator
                          heap:(id<MTLHeap>)heap
                    heapOffset:(NSUInteger)heapOffset;
- (struct m2a_bo *)coreBO;
- (BOOL)isMirrored;
- (BOOL)mirrorInitialized;
- (void *)externalPtr;
- (void)pinMirroredBO;
- (void)incPendingMirrorSync;
- (void)decPendingMirrorSync;
- (void)incPendingMirrorReadback;
- (void)decPendingMirrorReadback;
- (BOOL)maybePromoteToHostImportForCmdBuf:(struct m2a_cmdbuf *)coreCB;
- (struct m2a_bo *)rotateMirroredBOIfBusy;
- (void)syncMirroredTargetBO:(struct m2a_bo *)targetBO;
- (void)syncMirroredContents;
- (void)syncMirroredRange:(NSRange)range;
- (void)syncMirroredReadback;
- (BOOL)isAliasable;
- (void)makeAliasable;
- (NSUInteger)resourceSize;
- (NSUInteger)protectionOptions;
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state;
- (void)waitUntilComplete;
- (IOSurfaceRef)iosurface;
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range;
- (void)removeAllDebugMarkers;
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                    offset:(NSUInteger)offset
                               bytesPerRow:(NSUInteger)bytesPerRow;
- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                          offset:(NSUInteger)offset
                                     bytesPerRow:(NSUInteger)bytesPerRow
                                   bytesPerImage:(NSUInteger)bytesPerImage;
@end

@interface M2ATexture : M2AObject <MTLTexture> {
@package
    struct m2a_bo     *_bo;
    uint64_t           _gpuResourceID;
    IOSurfaceRef       _iosurface;
    NSUInteger         _iosurfacePlane;
    M2ABuffer         *_backingBuffer;
    NSUInteger         _bufferOffset;
    NSUInteger         _bufferBytesPerRow;
    id<MTLTexture>     _parentTexture;
    NSUInteger         _parentRelativeLevel;
    NSUInteger         _parentRelativeSlice;
    id<MTLHeap>        _parentHeap;
    NSUInteger         _heapOffset;
    MTLTextureType     _textureType;
    MTLPixelFormat     _pixelFormat;
    NSUInteger         _width;
    NSUInteger         _height;
    NSUInteger         _depth;
    NSUInteger         _mipmapLevelCount;
    NSUInteger         _sampleCount;
    NSUInteger         _arrayLength;
    MTLTextureUsage    _usage;
    MTLResourceOptions _options;
    BOOL               _framebufferOnly;
    BOOL               _isDrawable;
    BOOL               _allowGPUOptimizedContents;
    float              _minLOD;
    MTLTextureSwizzleChannels _swizzle;
    struct a7xx_tex_layout _hwLayout;
    enum a7xx_pixel_format _hwFormat;
    uint32_t           _cachedTexConst64[16];
    BOOL               _hasHwLayout;
    BOOL               _hasCachedTexConst64;
    BOOL               _unalignedIosShadow;
    NSUInteger         _unalignedIosPitch;
    struct m2a_unaligned_ios_shadow_entry *_unalignedIosEntry;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLTextureDescriptor *)descriptor
                     iosurface:(IOSurfaceRef)iosurface
                         plane:(NSUInteger)plane
                        buffer:(M2ABuffer *)buffer
                  bufferOffset:(NSUInteger)bufferOffset
             bufferBytesPerRow:(NSUInteger)bytesPerRow
                          heap:(id<MTLHeap>)heap
                    heapOffset:(NSUInteger)heapOffset;
- (struct m2a_bo *)coreBO;
- (M2ATexture *)unalignedIOSurfaceRoot;
- (void)incUnalignedIOSurfacePendingWrite;
- (void)decUnalignedIOSurfacePendingWrite;
- (void)syncFromUnalignedIOSurface;
- (void)syncToUnalignedIOSurface;
- (void)rebindBackingBufferBO:(struct m2a_bo *)newBO cmdBuf:(struct m2a_cmdbuf *)coreCB;
- (const struct a7xx_tex_layout *)hwLayout;
- (enum a7xx_pixel_format)hwPixelFormat;
- (BOOL)packHwTexConst64:(uint32_t *)outDwords16;
- (BOOL)packHwStorageConst64:(uint32_t *)outDwords16;
- (NSUInteger)resourceSize;
- (NSUInteger)protectionOptions;
- (BOOL)isAliasable;
- (void)makeAliasable;
- (void)waitUntilComplete;
- (BOOL)isFramebufferOnly;
- (BOOL)isDrawable;
- (BOOL)allowGPUOptimizedContents;
- (MTLTextureSwizzleChannels)swizzle;
- (NSUInteger)rotation;
- (id<MTLResource>)rootResource;
- (id<MTLTexture>)parentTexture;
- (NSUInteger)parentRelativeLevel;
- (NSUInteger)parentRelativeSlice;
- (id<MTLBuffer>)buffer;
- (NSUInteger)bufferOffset;
- (NSUInteger)bufferBytesPerRow;
- (MTLTextureCompressionType)compressionType;
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat;
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                    textureType:(MTLTextureType)textureType
                                         levels:(NSRange)levelRange
                                         slices:(NSRange)sliceRange;
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                    textureType:(MTLTextureType)textureType
                                         levels:(NSRange)levelRange
                                         slices:(NSRange)sliceRange
                                        swizzle:(MTLTextureSwizzleChannels)swizzle;
- (void)replaceRegion:(MTLRegion)region
          mipmapLevel:(NSUInteger)level
                slice:(NSUInteger)slice
            withBytes:(const void *)pixelBytes
          bytesPerRow:(NSUInteger)bytesPerRow
        bytesPerImage:(NSUInteger)bytesPerImage;
- (void)replaceRegion:(MTLRegion)region
          mipmapLevel:(NSUInteger)level
            withBytes:(const void *)pixelBytes
          bytesPerRow:(NSUInteger)bytesPerRow;
- (void)getBytes:(void *)pixelBytes
     bytesPerRow:(NSUInteger)bytesPerRow
   bytesPerImage:(NSUInteger)bytesPerImage
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level
           slice:(NSUInteger)slice;
- (void)getBytes:(void *)pixelBytes
     bytesPerRow:(NSUInteger)bytesPerRow
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level;
@end

struct m2a_lib_fn_meta {
    char           *name;
    MTLFunctionType type;
};

@interface M2ALibrary : M2AObject <MTLLibrary> {
@private
    NSData         *_libraryData;
    MTLLibraryType  _type;
    NSArray        *_functionNames;
    struct m2a_lib_fn_meta *_fnMeta;
    uint32_t        _fnMetaCount;
    uint8_t         _libDigest[32];
    BOOL            _hasLibDigest;
#ifdef M2A_ENABLE_COMPILER
    struct m2a_lib_fc_cache_entry *_fcCache;
    uint32_t        _fcCacheCount;
    uint32_t        _fcCacheCap;
#endif
}
- (instancetype)initWithDevice:(id<MTLDevice>)device data:(NSData *)data type:(MTLLibraryType)type;
- (NSData *)libraryData;
- (const uint8_t *)libraryDigest;
#ifdef M2A_ENABLE_COMPILER
- (void)resolveNamedFunctionConstants:(const char * const *)fcNames
                           outIndices:(uint32_t *)outIndices
                                count:(uint32_t)count
                          forFunction:(const char *)fnName;
#endif
- (MTLLibraryType)type;
- (NSArray *)functionNames;
- (NSArray *)externFunctionNames;
- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName;
- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName
                        constantValues:(MTLFunctionConstantValues *)constantValues
                                 error:(NSError **)error;
- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName
                        constantValues:(MTLFunctionConstantValues *)constantValues
                       pipelineLibrary:(id)pipelineLibrary
                                 error:(NSError **)error;
- (void)newFunctionWithName:(NSString *)functionName
             constantValues:(MTLFunctionConstantValues *)constantValues
          completionHandler:(void (^)(id<MTLFunction>, NSError *))completionHandler;
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                                       error:(NSError **)error;
- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                completionHandler:(void (^)(id<MTLFunction>, NSError *))completionHandler;
@end

@interface M2AFunction : M2AObject <MTLFunction> {
@private
    NSString        *_name;
    NSString        *_sourceName;
    MTLFunctionType  _functionType;
    M2ALibrary      *_library;
    NSArray         *_linkedFunctions;
    uint8_t          _bitCodeHash[32];
#ifdef M2A_ENABLE_COMPILER
    struct m2a_fc_value  *_fcValues;
    uint32_t              _fcCount;
    struct m2a_shader_bin *_compiledBin;
#endif
    struct m2a_bo   *_shaderBO;
    uint32_t         _shaderBytes;
    BOOL             _compiledAttempted;
    BOOL             _compileFailed;
    BOOL             _needsLinkedFunctions;
    BOOL             _ownsCompiledBin;
    NSError         *_compileError;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device
                       library:(M2ALibrary *)library
                          name:(NSString *)name
                  functionType:(MTLFunctionType)functionType;
- (instancetype)initWithDevice:(id<MTLDevice>)device
                       library:(M2ALibrary *)library
                          name:(NSString *)name
                  functionType:(MTLFunctionType)functionType
                constantValues:(MTLFunctionConstantValues *)constantValues
                         error:(NSError **)error;
- (instancetype)initWithDevice:(id<MTLDevice>)device
                       library:(M2ALibrary *)library
                          name:(NSString *)name
                    sourceName:(NSString *)sourceName
                  functionType:(MTLFunctionType)functionType
                constantValues:(MTLFunctionConstantValues *)constantValues
               linkedFunctions:(NSArray *)linkedFunctions
                         error:(NSError **)error;
- (M2AFunction *)newLinkedFunctionWithLinkedFunctions:(NSArray *)linkedFunctions
                                                error:(NSError **)error;
- (BOOL)ensureCompiledWithError:(NSError **)error;
- (BOOL)needsLinkedFunctions;
- (struct m2a_bo *)shaderBO;
- (uint32_t)shaderBytes;
#ifdef M2A_ENABLE_COMPILER
- (const struct m2a_shader_bin *)compiledBin;
- (uint32_t)fcCount;
- (const struct m2a_fc_value *)fcValues;
#endif
- (NSString *)name;
- (NSString *)sourceName;
- (M2ALibrary *)library;
- (NSData *)extractRawBitcode;
- (MTLFunctionType)functionType;
- (NSUInteger)patchType;
- (NSInteger)patchControlPointCount;
- (NSArray *)vertexAttributes;
- (NSArray *)stageInputAttributes;
- (NSMutableDictionary *)functionConstantsDictionary;
- (const void *)bitCodeHash;
- (MTLFunctionOptions)options;
@end

@interface M2ARenderPipelineState : M2AObject <MTLRenderPipelineState> {
@package
    NSUInteger _maxTotalThreadsPerThreadgroup;
    NSUInteger _allocatedSize;
    uint64_t   _gpuResourceID;
    M2AFunction *_vertexFunction;
    M2AFunction *_fragmentFunction;
    struct a7xx_graphics_pipeline  _hwPipeline;
    struct a7xx_blend_cso          _hwBlend;
    struct a7xx_vertex_input_cso   _hwVertexInput;
    struct a7xx_blend_desc         _hwBlendDesc;
    struct a7xx_vertex_input_desc  _hwVertexInputDesc;
    enum a7xx_pixel_format         _mrtFormats[M2A_A7XX_MAX_MRTS];
    uint32_t                       _mrtCount;
    uint32_t                       _samples;
    BOOL       _hasHwPipeline;
    BOOL       _hasHwBlend;
    BOOL       _hasHwVertexInput;
    BOOL       _usesFramebufferFetch;
    int8_t     _mtlVbToVfd[31];
    uint32_t   _mtlVbStrides[31];
    struct m2a_bo *_auxBOs[4];
    BOOL       _vsUsesBuf;
    BOOL       _fsUsesBuf;
    BOOL       _vsUsesUbo;
    BOOL       _vsUsesIbo;
    uint8_t    _vsCoverKind;       /* 0 = other, 1 = VfxXh/VfxU10Xh */
    BOOL       _vsCoverChecked;
    int8_t     _attrib0MtlB;
    BOOL       _fsUsesUbo;
    BOOL       _fsUsesIbo;
    BOOL       _vsUsesTex;
    BOOL       _fsUsesTex;
    BOOL       _vsUsesSamp;
    BOOL       _fsUsesSamp;
    uint32_t   _vsNumTex;
    uint32_t   _fsNumTex;
    uint32_t   _vsNumImages;
    uint32_t   _fsNumImages;
    uint32_t   _vsNumUbos;
    uint32_t   _vsNumSsbos;
    uint32_t   _fsNumUbos;
    uint32_t   _fsNumSsbos;
    int32_t    _vsNullTexIdx;
    int32_t    _fsNullTexIdx;
#ifdef M2A_ENABLE_COMPILER
    uint32_t   _vsInlineSampCount;
    struct m2a_inline_sampler _vsInlineSamps[M2A_MAX_INLINE_SAMPLERS];
    uint32_t   _fsInlineSampCount;
    struct m2a_inline_sampler _fsInlineSamps[M2A_MAX_INLINE_SAMPLERS];
#endif
    struct m2a_bo *_prebakedSampBO;
    uint64_t       _prebakedSampOff;
    char           _fsNameBuf[24];
    char           _vsNameBuf[24];
    uint32_t       _fsCodeBytes;
    uint32_t       _fsPvtBytes;
    uint16_t       _fsFullRegs;
    uint16_t       _fsHalfRegs;
    uint8_t        _fsMetaFlags; /* bit0=double_threadsize, bit1=early_preamble, bit2=uses_fbfetch */
}
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLRenderPipelineDescriptor *)descriptor;
- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLRenderPipelineDescriptor *)descriptor
                         error:(NSError **)error;
- (M2AFunction *)vertexFunction;
- (M2AFunction *)fragmentFunction;
- (const struct a7xx_graphics_pipeline *)hwPipeline;
- (const struct a7xx_blend_cso *)hwBlend;
- (const struct a7xx_vertex_input_cso *)hwVertexInput;
- (const struct a7xx_blend_desc *)hwBlendDesc;
- (const struct a7xx_vertex_input_desc *)hwVertexInputDesc;
- (uint32_t)mrtCount;
- (const enum a7xx_pixel_format *)mrtFormats;
- (uint32_t)pipelineSamples;
- (int8_t)vfdSlotForMtlBufferIndex:(NSUInteger)mtlIndex;
- (uint32_t)strideForMtlBufferIndex:(NSUInteger)mtlIndex;
- (BOOL)usesFramebufferFetch;
- (BOOL)vsUsesBuf;
- (BOOL)fsUsesBuf;
- (BOOL)vsUsesTex;
- (BOOL)fsUsesTex;
- (BOOL)vsUsesSamp;
- (BOOL)fsUsesSamp;
- (uint32_t)vsNumTex;
- (uint32_t)fsNumTex;
- (uint32_t)vsNumImages;
- (uint32_t)fsNumImages;
- (int32_t)vsNullTexIdx;
- (int32_t)fsNullTexIdx;
#ifdef M2A_ENABLE_COMPILER
- (uint32_t)vsInlineSamplers:(const struct m2a_inline_sampler **)outSamps;
- (uint32_t)fsInlineSamplers:(const struct m2a_inline_sampler **)outSamps;
#endif
- (struct m2a_bo *)prebakedSampBO;
- (uint64_t)prebakedSampOff;
- (NSUInteger)maxTotalThreadsPerThreadgroup;
- (BOOL)supportIndirectCommandBuffers;
- (MTLShaderValidation)shaderValidation;
- (NSUInteger)allocatedSize;
- (MTLResourceID)gpuResourceID;
@end

@interface M2AComputePipelineState : M2AObject <MTLComputePipelineState> {
@private
    NSUInteger _maxTotalThreadsPerThreadgroup;
    NSUInteger _threadExecutionWidth;
    NSUInteger _staticThreadgroupMemoryLength;
    NSUInteger _allocatedSize;
    uint64_t   _gpuResourceID;
    M2AFunction *_computeFunction;
    struct m2a_bo *_shaderBO;
    uint32_t   _shaderBytes;
    uint32_t   _fullRegs;
    uint32_t   _halfRegs;
    uint32_t   _branchstack;
    uint32_t   _constlenVec4;
    uint32_t   _staticSharedBytes;
    BOOL       _mergedRegs;
    BOOL       _earlyPreamble;
    BOOL       _usesBindlessUbo;
    BOOL       _usesBindlessIbo;
    BOOL       _usesBindlessTex;
    BOOL       _usesBindlessSamp;
    uint32_t   _numSamp;
    uint32_t   _numIbo;
    uint32_t   _localSize[3];
    uint8_t    _localIdRegid;
    uint8_t    _linearLocalIdRegid;
    uint8_t    _workgroupIdRegid;
    uint8_t    _workgroupSizeRegid;
    uint8_t    _workgroupOffsetRegid;
    uint32_t  *_constDwords;
    uint32_t   _constDwordCount;
    uint32_t   _constDstVec4;
    BOOL       _doubleThreadsize;
    BOOL       _forceLinearDispatch;
    BOOL       _hasConstsUbo;
    uint32_t   _constsUboSlot;
    uint32_t   _constantDataOffset;
    uint32_t   _constantDataSize;
    BOOL       _hasDriverParamsUbo;
    uint32_t   _driverParamsUboSlot;
    uint32_t   _driverParamsUboSize;
    uint32_t   _numDriverParams;
    uint32_t   _driverParamsDstVec4;
    struct m2a_bo *_driverParamsBO;
    uint32_t   _pvtmemBytes;
    BOOL       _pvtmemPerWave;
    struct m2a_bo *_pvtmemBO;
    uint32_t   _pvtmemPerFiber;
    uint32_t   _pvtmemPerSp;
    uint32_t   _numTextures;
    uint32_t   _numImages;
    int32_t    _nullTexIdx;
#ifdef M2A_ENABLE_COMPILER
    uint32_t   _inlineSampCount;
    struct m2a_inline_sampler _inlineSamps[M2A_MAX_INLINE_SAMPLERS];
#endif
}
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLComputePipelineDescriptor *)descriptor;
- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLComputePipelineDescriptor *)descriptor
                         error:(NSError **)error;
- (void)fillComputeDispatch:(struct m2a_compute_dispatch *)outDisp;
- (uint32_t)numTextures;
- (uint32_t)numImages;
- (int32_t)nullTexIdx;
- (BOOL)usesBindlessTex;
- (BOOL)usesBindlessSamp;
- (BOOL)usesBindlessBuf;
- (uint32_t)numDriverParams;
- (uint32_t)driverParamsDstVec4;
#ifdef M2A_ENABLE_COMPILER
- (uint32_t)inlineSamplers:(const struct m2a_inline_sampler **)outSamps;
#endif
- (M2AFunction *)computeFunction;
- (NSUInteger)maxTotalThreadsPerThreadgroup;
- (NSUInteger)threadExecutionWidth;
- (NSUInteger)staticThreadgroupMemoryLength;
- (MTLSize)requiredThreadsPerThreadgroup;
- (BOOL)supportIndirectCommandBuffers;
- (MTLShaderValidation)shaderValidation;
- (NSUInteger)allocatedSize;
- (MTLResourceID)gpuResourceID;
@end

@interface M2ASamplerState : M2AObject <MTLSamplerState> {
@package
    uint64_t _gpuResourceID;
    struct a7xx_sampler_desc _hwDesc;
    uint32_t _cachedSampConst16[4];
    BOOL     _hasCachedSampConst16;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLSamplerDescriptor *)descriptor;
- (const struct a7xx_sampler_desc *)hwSamplerDesc;
- (void)packHwSamp16:(uint32_t *)outDwords4;
- (MTLResourceID)gpuResourceID;
@end

@interface M2ADepthStencilState : M2AObject <MTLDepthStencilState> {
@private
    struct a7xx_depth_stencil_cso  _hwCSO;
    struct a7xx_depth_stencil_desc _hwDesc;
    BOOL _hasHwCSO;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLDepthStencilDescriptor *)descriptor;
- (const struct a7xx_depth_stencil_cso *)hwDepthStencilCSO;
- (const struct a7xx_depth_stencil_desc *)hwDepthStencilDesc;
@end

@interface M2AHeap : M2AObject <MTLHeap> {
@private
    NSUInteger         _size;
    NSUInteger         _usedSize;
    MTLResourceOptions _options;
    MTLHeapType        _heapType;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLHeapDescriptor *)descriptor;
- (NSUInteger)size;
- (NSUInteger)usedSize;
- (NSUInteger)currentAllocatedSize;
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment;
- (MTLStorageMode)storageMode;
- (MTLCPUCacheMode)cpuCacheMode;
- (MTLHazardTrackingMode)hazardTrackingMode;
- (MTLResourceOptions)resourceOptions;
- (MTLHeapType)type;
- (NSUInteger)protectionOptions;
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state;
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options;
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length
                             options:(MTLResourceOptions)options
                              offset:(NSUInteger)offset;
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor;
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset;
@end

@interface M2AEvent : M2AObject <MTLEvent> {
@private
    uint64_t _syncID;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device syncID:(uint64_t)syncID;
- (uint64_t)syncID;
@end

@interface M2ASharedEvent : M2AEvent <MTLSharedEvent> {
@private
    pthread_mutex_t _evLock;
    pthread_cond_t  _evCond;
    uint64_t        _signaledValue;
    NSMutableArray *_pendingListeners;
}
- (uint64_t)signaledValue;
- (void)setSignaledValue:(uint64_t)signaledValue;
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds;
- (void)notifyListener:(MTLSharedEventListener *)listener
               atValue:(uint64_t)value
                 block:(void (^)(id<MTLSharedEvent>, uint64_t))block;
- (id)newSharedEventHandle;
@end

struct m2a_arg_slot {
    NSUInteger  index;
    NSUInteger  offset;
    NSUInteger  size;
    MTLDataType dataType;
    NSUInteger  arrayLength;
};

@interface M2AArgumentEncoder : M2AObject <MTLArgumentEncoder> {
@private
    struct m2a_arg_slot *_slots;
    uint32_t             _slotCount;
    NSUInteger           _encodedLength;
    NSUInteger           _alignment;
    id<MTLBuffer>        _argumentBuffer;
    NSUInteger           _argumentOffset;
    BOOL                 _useFixedStride;
    NSUInteger           _fixedSlotStride;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device
                     arguments:(NSArray *)arguments;
- (instancetype)initWithDevice:(id<MTLDevice>)device
                   bufferIndex:(NSUInteger)bufferIndex;
@end


typedef struct {
    uint64_t val[2];
} M2ATextureLayoutWatermark;

@interface M2ATextureLayout : M2AObject {
@package
    struct a7xx_tex_layout    _hwLayout;
    enum a7xx_pixel_format    _hwFormat;
    MTLPixelFormat            _pixelFormat;
    NSUInteger                _size;
    NSUInteger                _alignment;
    MTLSize                   _copyGranularity;
    M2ATextureLayoutWatermark _watermark;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLTextureDescriptor *)descriptor
          isHeapOrBufferBacked:(BOOL)backed;
- (NSUInteger)size;
- (NSUInteger)alignment;
- (MTLSize)copyGranularity;
- (M2ATextureLayoutWatermark)watermark;
- (void)initializeTextureMemory:(void *)textureMemory;
- (void)finalizeTextureMemory:(void *)textureMemory;
- (void)copyFromLinearBytes:(const void *)linearBytes
               linearOffset:(NSUInteger)linearOffset
          linearBytesPerRow:(NSUInteger)linearBytesPerRow
        linearBytesPerImage:(NSUInteger)linearBytesPerImage
            toTextureMemory:(void *)textureMemory
               textureSlice:(NSUInteger)textureSlice
               textureLevel:(NSUInteger)textureLevel
              textureRegion:(MTLRegion)textureRegion;
- (void)copyFromTextureMemory:(const void *)textureMemory
                 textureSlice:(NSUInteger)textureSlice
                 textureLevel:(NSUInteger)textureLevel
                textureRegion:(MTLRegion)textureRegion
                toLinearBytes:(void *)linearBytes
                 linearOffset:(NSUInteger)linearOffset
            linearBytesPerRow:(NSUInteger)linearBytesPerRow
          linearBytesPerImage:(NSUInteger)linearBytesPerImage;
@end

#endif /* M2A_PLUGIN_H */
