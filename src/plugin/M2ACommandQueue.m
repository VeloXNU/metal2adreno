#include "M2APlugin.h"
#include "m2a/m2a_compiler.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __APPLE__
#include <mach/mach_time.h>
#endif

#ifdef __APPLE__
static pthread_once_t            g_m2a_tb_once = PTHREAD_ONCE_INIT;
static mach_timebase_info_data_t g_m2a_tb = { 0u, 0u };
static void m2a_init_timebase(void) {
    mach_timebase_info(&g_m2a_tb);
}
#endif

static double m2a_media_time_now(void) {
#ifdef __APPLE__
    (void)pthread_once(&g_m2a_tb_once, m2a_init_timebase);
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

static pthread_once_t g_m2a_bc_once = PTHREAD_ONCE_INIT;
static bool           g_m2a_bc_env = false;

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
};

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
        [cb _deliverHandlersWithStatus:ctx->status];
        [cb release];
    }
    if (ctx->dq) {
        dispatch_release(ctx->dq);
    }
    free(ctx);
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
                        a7xx_hw_emit_init_hw(&initCs, chip);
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
        dispatch_queue_attr_t qattr =
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
                                                    QOS_CLASS_USER_INTERACTIVE, 0);
        _completionQueue = dispatch_queue_create("com.metal2adreno.completion", qattr);
        _residencySets = [[NSMutableArray alloc] init];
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
    [_residencySets release];
    _residencySets = nil;
    [super dealloc];
}

- (struct m2a_queue *)coreQueue {
    return _coreQueue;
}

- (dispatch_queue_t)completionQueue {
    @synchronized(self) {
        return _completionQueue;
    }
}

- (void)setCompletionQueue:(dispatch_queue_t)queue {
    @synchronized(self) {
        if (_completionQueue == queue) {
            return;
        }
        if (queue) {
            dispatch_retain(queue);
        }
        if (_completionQueue) {
            dispatch_release(_completionQueue);
        }
        _completionQueue = queue;
    }
}

- (dispatch_queue_t)copyRetainedCompletionQueue {
    @synchronized(self) {
        if (_completionQueue) {
            dispatch_retain(_completionQueue);
        }
        return _completionQueue;
    }
}

- (NSArray *)snapshotResidencySets {
    @synchronized(self) {
        return [[_residencySets copy] autorelease];
    }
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
    @synchronized(self) {
        [_residencySets addObject:residencySet];
    }
}

- (void)addResidencySets:(const id<MTLResidencySet> *)residencySets count:(NSUInteger)count {
    if (!residencySets || count == 0u) {
        return;
    }
    @synchronized(self) {
        for (NSUInteger i = 0u; i < count; i++) {
            if (residencySets[i]) {
                [_residencySets addObject:residencySets[i]];
            }
        }
    }
}

- (void)removeResidencySet:(id<MTLResidencySet>)residencySet {
    if (!residencySet) {
        return;
    }
    @synchronized(self) {
        [_residencySets removeObject:residencySet];
    }
}

- (void)removeResidencySets:(const id<MTLResidencySet> *)residencySets count:(NSUInteger)count {
    if (!residencySets || count == 0u) {
        return;
    }
    @synchronized(self) {
        for (NSUInteger i = 0u; i < count; i++) {
            if (residencySets[i]) {
                [_residencySets removeObject:residencySets[i]];
            }
        }
    }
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
        _completionGroup = dispatch_group_create();
        _scheduledDelivered = NO;
        _schedRunning = NO;
        _schedThread = (pthread_t)0;
        pthread_mutex_init(&_schedLock, NULL);
        pthread_cond_init(&_schedCond, NULL);
        pthread_mutex_init(&_retainLock, NULL);

        if (![queue coreQueue] ||
            m2a_cmdbuf_begin([queue coreQueue], &_coreCmdBuf) != M2A_OK ||
            !_coreCmdBuf) {
            [self release];
            return nil;
        }
        if (M2A_TRACE_ENABLED()) {
            _traceRec = m2a_cb_recorder_create();
        }
    }
    return self;
}

- (void)dealloc {
    pthread_mutex_destroy(&_retainLock);
    pthread_cond_destroy(&_schedCond);
    pthread_mutex_destroy(&_schedLock);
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

- (void)markHasGpuWork {
    _hasGpuWork = YES;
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
    if (_retainedReferences && resource) {
        uint32_t h = (uint32_t)(((uintptr_t)resource >> 4) & 63u);
        pthread_mutex_lock(&_retainLock);
        if (_retainedCache[h] == (uintptr_t)resource) {
            pthread_mutex_unlock(&_retainLock);
            return;
        }
        _retainedCache[h] = (uintptr_t)resource;
        [_retainedObjects addObject:resource];
        pthread_mutex_unlock(&_retainLock);
    }
}

- (NSMutableDictionary *)userDictionary {
    @synchronized(self) {
        if (!_userDictionary) {
            _userDictionary = [[NSMutableDictionary dictionary] retain];
        }
        return _userDictionary;
    }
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

- (double)kernelStartTime { return 0.0; }
- (double)kernelEndTime { return 0.0; }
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
    if ([residencySet isKindOfClass:[M2AResidencySet class]]) {
        M2AResidencySet *rs = (M2AResidencySet *)residencySet;
        if ([rs coreResidencySet]) {
            (void)m2a_cmdbuf_use_residency(_coreCmdBuf, [rs coreResidencySet]);
        }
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
    id copied = [block copy];
    bool alreadyDelivered = false;
    @synchronized(self) {
        pthread_mutex_lock(&_schedLock);
        alreadyDelivered = (_scheduledDelivered != NO);
        pthread_mutex_unlock(&_schedLock);
        if (!alreadyDelivered) {
            [_scheduledHandlers addObject:copied];
        }
    }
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
    @synchronized(self) {
        [_completedHandlers addObject:copied];
    }
    [copied release];
}

- (void)enqueue {
    if (_status == MTLCommandBufferStatusNotEnqueued) {
        _status = MTLCommandBufferStatusEnqueued;
    }
}

- (void)_deliverHandlersWithStatus:(m2a_status_t)status {
    pthread_mutex_lock(&_schedLock);
    while (!_scheduledDelivered) {
        pthread_cond_wait(&_schedCond, &_schedLock);
    }
    pthread_mutex_unlock(&_schedLock);

    NSArray *sched = nil;
    NSArray *comp = nil;
    NSArray *retained = nil;
    @synchronized(self) {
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
        double t_gpu_end = m2a_media_time_now();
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
        sched = [_scheduledHandlers copy];
        comp = [_completedHandlers copy];
        [_scheduledHandlers removeAllObjects];
        [_completedHandlers removeAllObjects];
    }
    pthread_mutex_lock(&_retainLock);
    retained = [_retainedObjects copy];
    [_retainedObjects removeAllObjects];
    memset(_retainedCache, 0, sizeof(_retainedCache));
    pthread_mutex_unlock(&_retainLock);

    NSUInteger sc = [sched count];
    for (NSUInteger i = 0u; i < sc; i++) {
        M2ACommandBufferHandler h = (M2ACommandBufferHandler)[sched objectAtIndex:i];
        h((id<MTLCommandBuffer>)self);
    }
    NSUInteger cc = [comp count];
    for (NSUInteger i = 0u; i < cc; i++) {
        M2ACommandBufferHandler h = (M2ACommandBufferHandler)[comp objectAtIndex:i];
        h((id<MTLCommandBuffer>)self);
    }

    [sched release];
    [comp release];
    [retained release];

    if (_completionGroup) {
        dispatch_group_leave(_completionGroup);
    }

    struct m2a_plugin_device_state *trimSt = m2a_plugin_device_state_for(_device);
    if (trimSt) {
        uint32_t tc = (uint32_t)atomic_fetch_add_explicit(&trimSt->surface_trim_counter, 1u,
                                                           memory_order_relaxed) + 1u;
        if ((tc & 31u) == 0u) {
            m2a_plugin_trim_iosurface_cache(_device, false);
        }
    }
}

- (void)commit {
    if (_committed) {
        return;
    }
    _committed = YES;
    _status = MTLCommandBufferStatusScheduled;

    NSArray *pendingWaits = nil;
    @synchronized(self) {
        if ([_pendingSharedWaits count] > 0u) {
            pendingWaits = [_pendingSharedWaits copy];
            [_pendingSharedWaits removeAllObjects];
        }
    }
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
        [pendingWaits release];
    }

    NSArray *qSets = [_queue snapshotResidencySets];
    NSUInteger qCount = [qSets count];
    for (NSUInteger i = 0u; i < qCount; i++) {
        [self useResidencySet:(id<MTLResidencySet>)[qSets objectAtIndex:i]];
    }

    struct m2a_cb_completion_dispatch *disp =
        (struct m2a_cb_completion_dispatch *)calloc(1u, sizeof(*disp));
    if (disp) {
        dispatch_queue_t dq = [_queue copyRetainedCompletionQueue];
        disp->dq = dq;
        disp->cb_obj = (void *)[self retain];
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

    m2a_plugin_sync_mirrored_buffers(_device);
    m2a_plugin_maybe_log_perf(_device);

    uint64_t epoch = 0u;
    m2a_status_t st = m2a_cmdbuf_commit(_coreCmdBuf, &epoch);
    double t_gpu_start = m2a_media_time_now();
    NSArray *sched = nil;
    @synchronized(self) {
        _kernelStartTime = 0.0;
        _kernelEndTime = 0.0;
        _gpuStartTime = t_gpu_start;
        _status = (st == M2A_OK) ? MTLCommandBufferStatusScheduled : MTLCommandBufferStatusError;
        if ([_scheduledHandlers count] > 0u) {
            sched = [_scheduledHandlers copy];
            [_scheduledHandlers removeAllObjects];
        }
    }
    if (st != M2A_OK && M2A_TRACE_ENABLED()) {
        @synchronized(self) {
            if (_traceRec) {
                if (m2a_trace_get_mode() == M2A_TRACE_OUT_LOG_ON_ERR) {
                    struct m2a_plugin_device_state *devSt = m2a_plugin_device_state_for(_device);
                    (void)m2a_cb_recorder_flush_log(_traceRec, m2a_plugin_trace_log_sink,
                                                    devSt ? devSt->core_dev : NULL);
                }
                m2a_cb_recorder_destroy(_traceRec);
                _traceRec = NULL;
            }
        }
    }

    pthread_mutex_lock(&_schedLock);
    _schedRunning = YES;
    _schedThread = pthread_self();
    pthread_mutex_unlock(&_schedLock);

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

- (BOOL)commitAndWaitUntilSubmitted {
    [self commit];
    [self waitUntilScheduled];
    return (_status != MTLCommandBufferStatusError);
}

- (void)waitUntilScheduled {
    if (!_committed) {
        return;
    }
}

- (void)waitUntilCompleted {
    if (!_committed || !_coreCmdBuf) {
        return;
    }
    (void)m2a_cmdbuf_wait_completed(_coreCmdBuf, UINT64_MAX);
    bool inOwnSchedHandler = false;
    pthread_mutex_lock(&_schedLock);
    inOwnSchedHandler = (_schedRunning && pthread_equal(_schedThread, pthread_self()));
    pthread_mutex_unlock(&_schedLock);
    if (_completionGroup && !inOwnSchedHandler) {
        (void)dispatch_group_wait(_completionGroup, DISPATCH_TIME_FOREVER);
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
        @synchronized(self) {
            if (_pendingSharedWaits && valObj) {
                [_pendingSharedWaits addObject:event];
                [_pendingSharedWaits addObject:valObj];
            }
        }
    }
    [self retainResourceForLifetime:event];
}

- (void)presentDrawable:(id<MTLDrawable>)drawable {
    [self retainResourceForLifetime:drawable];
    if (drawable) {
        [self addCompletedHandler:^(id<MTLCommandBuffer> cb) {
            (void)cb;
            [drawable present];
        }];
    }
}

- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(NSTimeInterval)presentationTime {
    (void)presentationTime;
    [self presentDrawable:drawable];
}

- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(NSTimeInterval)duration {
    (void)duration;
    [self presentDrawable:drawable];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoder {
    return [self computeCommandEncoderWithDispatchType:MTLDispatchTypeSerial];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)dispatchType {
    return [[[M2AComputeCommandEncoder alloc] initWithCommandBuffer:self
                                                        dispatchType:dispatchType] autorelease];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)computePassDescriptor {
    MTLDispatchType dt = computePassDescriptor ? computePassDescriptor.dispatchType : MTLDispatchTypeSerial;
    return [self computeCommandEncoderWithDispatchType:dt];
}

- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)descriptor {
    return [[[M2ARenderCommandEncoder alloc] initWithCommandBuffer:self
                                                         descriptor:descriptor] autorelease];
}

- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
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
    _ended = YES;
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
    (void)usage;
    [_commandBuffer retainResourceForLifetime:resource];
    if (_commandBuffer && [_commandBuffer coreCmdBuf] && resource) {
        if ([resource isKindOfClass:[M2ABuffer class]]) {
            struct m2a_bo *bo = [(M2ABuffer *)resource coreBO];
            if (bo) {
                (void)m2a_cmdbuf_attach_bo([_commandBuffer coreCmdBuf], bo);
            }
        } else if ([resource isKindOfClass:[M2ATexture class]]) {
            struct m2a_bo *bo = [(M2ATexture *)resource coreBO];
            if (bo) {
                (void)m2a_cmdbuf_attach_bo([_commandBuffer coreCmdBuf], bo);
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

static BOOL m2a_alloc_transient_or_bo(struct m2a_cmdbuf *coreCB,
                                      struct m2a_device *coreDev,
                                      uint64_t bytes,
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
        m2a_status_t st = m2a_cmdbuf_alloc_transient(coreCB, bytes, 64ULL, boFlags,
                                                     outBO, outOffset, outMap);
        if (outStatus) {
            *outStatus = st;
        }
        if (st == M2A_OK && *outBO && *outMap) {
            *outFromSlab = YES;
            return YES;
        }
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
    [self useResource:buffer usage:1u];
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
        } else if (_boundBuffers[i] && [_boundBuffers[i] coreBO]) {
            bo = [_boundBuffers[i] coreBO];
            span = 0ULL;
            disp.uses_bindless_ibo = true;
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
    uint32_t cImgMask = 0u;
    if ([_pipeline numImages] > 0u) {
        for (uint32_t s = 0u; s < 32u && bcount < 94u; s++) {
            uint32_t desc[16];
            if (_boundTextures[s] && [_boundTextures[s] coreBO] &&
                [_boundTextures[s] packHwStorageConst64:desc]) {
                memset(&bindings[bcount], 0, sizeof(bindings[bcount]));
                bindings[bcount].set = 0u;
                bindings[bcount].slot = M2A_STAGE_BUF_IMG_BASE_VS + s;
                bindings[bcount].kind = M2A_BINDLESS_BUF_RAW_64B;
                bindings[bcount].bo = [_boundTextures[s] coreBO];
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
    if (bcount > 0u) {
        disp.bindings = bindings;
        disp.binding_count = bcount;
        if (disp.num_ibo < bcount) {
            disp.num_ibo = bcount;
        }
    }

    /* Stage textures (Set 1) & samplers + inline constexpr samplers (Set 2) for compute */
    uint32_t cTexMask = 0u;
    for (uint32_t i = 0u; i < 32u; i++) {
        if (_boundTextures[i]) {
            cTexMask |= (1u << i);
        }
    }
    int32_t cNullTex = [_pipeline nullTexIdx];
    uint32_t cNumTex = [_pipeline numTextures];
    if (cTexMask != 0u || [_pipeline usesBindlessTex] || cNullTex >= 0) {
        uint32_t maxSlot = (cTexMask != 0u) ? (31u - (uint32_t)__builtin_clz(cTexMask)) : 0u;
        if (cNumTex > 0u && cNumTex - 1u > maxSlot) {
            maxSlot = cNumTex - 1u;
        }
        if (cNullTex >= 0 && (uint32_t)cNullTex > maxSlot) {
            maxSlot = (uint32_t)cNullTex;
        }
        if (maxSlot >= 32u) {
            maxSlot = 31u;
        }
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
            for (uint32_t s = 0u; s <= maxSlot; s++) {
                uint32_t desc[16];
                if (_boundTextures[s] && [_boundTextures[s] packHwTexConst64:desc]) {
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
            m2a_note_transient_oom(_device, st->core_dev, tblBytes, allocSt);
            _encodingFailed = YES;
            return;
        }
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
                    m2a_plugin_pack_inline_sampler(&cInlineSamps[k], desc);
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
            m2a_note_transient_oom(_device, st->core_dev, tblBytes, allocSt);
            _encodingFailed = YES;
            return;
        }
    }

    a7xx_hw_emit_compute([_commandBuffer coreCmdBuf], &disp);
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

@implementation M2ARenderCommandEncoder

- (void)_syncDepthStencilStoreOp {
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

- (BOOL)_ensureHwEncoderStarted {
    if (_ended || _passDesc.width == 0u || _passDesc.height == 0u) {
        return NO;
    }
    if (_hwEnc) {
        return _hwEnc->active ? YES : NO;
    }
    if (!_commandBuffer || ![_commandBuffer coreCmdBuf]) {
        return NO;
    }
    if (_passDesc.uses_fb_fetch && ![self _deviceSupportsFramebufferRead]) {
        _passDesc.uses_fb_fetch = false;
    }
    if (_passDesc.mode_pref == A7XX_RP_MODE_AUTO &&
        _passDesc.color_count >= 1u &&
        (uint64_t)_passDesc.width * (uint64_t)_passDesc.height >= 262144ULL) {
        bool anyClearOrDontCare = false;
        bool anyLoad = false;
        bool anyOddLinearMip = false;
        for (uint32_t i = 0u; i < _passDesc.color_count; i++) {
            const struct a7xx_color_attachment *c = &_passDesc.colors[i];
            if (!c->bo && !c->memoryless) {
                continue;
            }
            if (c->load_op == A7XX_LOAD_CLEAR || c->load_op == A7XX_LOAD_DONT_CARE) {
                anyClearOrDontCare = true;
            } else if (c->load_op == A7XX_LOAD_LOAD) {
                anyLoad = true;
            }
            if (!c->memoryless && c->bo && c->store_op == A7XX_STORE_STORE &&
                c->layout != NULL &&
                a7xx_tex_mip_tile_mode(c->layout, c->mip_level) == A7XX_TILE_LINEAR &&
                (_passDesc.height & 3u) != 0u &&
                (c->mip_level + 1u) < c->layout->mip_levels) {
                anyOddLinearMip = true;
            }
        }
        if (_passDesc.has_ds &&
            (_passDesc.ds.depth_load_op == A7XX_LOAD_LOAD ||
             _passDesc.ds.stencil_load_op == A7XX_LOAD_LOAD)) {
            anyLoad = true;
        }
        if (anyClearOrDontCare && !anyLoad && !anyOddLinearMip) {
            _passDesc.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        }
    }
    if (a7xx_render_pass_begin([_commandBuffer coreCmdBuf], &_passDesc, &_hwEnc) != M2A_OK ||
        !_hwEnc) {
        return NO;
    }

    const struct a7xx_depth_stencil_cso *ds =
        _depthStencil ? [_depthStencil hwDepthStencilCSO] : NULL;
    a7xx_render_bind_depth_stencil(_hwEnc, ds ? ds : &_defaultDsCSO);

    const struct a7xx_graphics_pipeline *hp = _pipeline ? [_pipeline hwPipeline] : NULL;
    const struct a7xx_blend_cso *hb = _pipeline ? [_pipeline hwBlend] : NULL;
    const struct a7xx_vertex_input_cso *hvi = _pipeline ? [_pipeline hwVertexInput] : NULL;
    if (hp) {
        a7xx_render_bind_pipeline(_hwEnc, hp);
    }
    a7xx_render_bind_blend(_hwEnc, hb ? hb : &_defaultBlendCSO);
    a7xx_render_bind_vertex_input(_hwEnc, hvi ? hvi : &_defaultViCSO);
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

    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
    if (st && st->tex_heap) {
        m2a_desc_heap_sync_for_gpu(st->tex_heap);
        (void)m2a_cmdbuf_use_desc_heap([_commandBuffer coreCmdBuf], st->tex_heap);
        a7xx_gfx_state_bind_bindless(&_hwEnc->gfx, M2A_PLUGIN_SET_HEAP_TEX,
                                     m2a_desc_heap_base_iova(st->tex_heap),
                                     M2A_BINDLESS_DESCRIPTOR_64B);
    }
    if (st && st->samp_heap) {
        m2a_desc_heap_sync_for_gpu(st->samp_heap);
        (void)m2a_cmdbuf_use_desc_heap([_commandBuffer coreCmdBuf], st->samp_heap);
        a7xx_gfx_state_bind_bindless(&_hwEnc->gfx, M2A_PLUGIN_SET_HEAP_SAMP,
                                     m2a_desc_heap_base_iova(st->samp_heap),
                                     M2A_BINDLESS_DESCRIPTOR_16B);
    }
    _heapsBound = YES;
    [_commandBuffer markHasGpuWork];
    return YES;
}

- (instancetype)initWithCommandBuffer:(M2ACommandBuffer *)commandBuffer
                           descriptor:(MTLRenderPassDescriptor *)descriptor {
    self = [super initWithCommandBuffer:commandBuffer];
    if (self) {
        memset(&_passDesc, 0, sizeof(_passDesc));
        for (uint32_t i = 0u; i < M2A_A7XX_MAX_MRTS; i++) {
            _colorSlotMap[i] = -1;
        }
        _depthStoreOp = A7XX_STORE_DONT_CARE;
        _stencilStoreOp = A7XX_STORE_DONT_CARE;
        memset(&_rastDesc, 0, sizeof(_rastDesc));
        _rastDesc.front_cw = true; /* Metal default frontFacingWinding is MTLWindingClockwise. */
        _rastDesc.cull_mode = A7XX_CULL_NONE;
        _rastDesc.polygon_mode = A7XX_POLY_FILL;
        _rastDesc.depth_clip_enable = true;
        _rastDesc.line_width = 1.0f;
        _rastDirty = YES;

        memset(&_vpDesc, 0, sizeof(_vpDesc));
        _vpDesc.viewport_count = 1u;
        _vpDirty = YES;

        struct a7xx_depth_stencil_desc dsd;
        memset(&dsd, 0, sizeof(dsd));
        dsd.depth_compare_op = A7XX_CMP_ALWAYS;
        (void)a7xx_depth_stencil_cso_bake(&_defaultDsCSO, &dsd);

        struct a7xx_blend_desc bd;
        memset(&bd, 0, sizeof(bd));
        bd.mrt_count = 1u;
        bd.sample_mask = 0xffffu;
        bd.attachments[0].write_mask = 0xfu;
        (void)a7xx_blend_cso_bake(&_defaultBlendCSO, &bd);

        struct a7xx_vertex_input_desc vid;
        memset(&vid, 0, sizeof(vid));
        (void)a7xx_vertex_input_cso_bake(&_defaultViCSO, &vid);

        struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
        _passDesc.chip = (st && st->core_dev) ? m2a_device_chip_info(st->core_dev) : NULL;
        _passDesc.mode_pref = A7XX_RP_MODE_AUTO;

        uint32_t rtW = 0u;
        uint32_t rtH = 0u;
        if (descriptor) {
            if (descriptor.renderTargetWidth > 0u) {
                rtW = (uint32_t)descriptor.renderTargetWidth;
            }
            if (descriptor.renderTargetHeight > 0u) {
                rtH = (uint32_t)descriptor.renderTargetHeight;
            }
            if (descriptor.colorAttachments) {
                uint32_t maxColorCount = 0u;
                uint32_t colorMask = 0u;
                for (uint32_t i = 0u; i < M2A_A7XX_MAX_MRTS; i++) {
                    MTLRenderPassColorAttachmentDescriptor *ca =
                        [descriptor.colorAttachments objectAtIndexedSubscript:i];
                    if (!ca || !ca.texture) {
                        continue;
                    }
                    if (![ca.texture isKindOfClass:[M2ATexture class]]) {
                        continue;
                    }
                    M2ATexture *tex = (M2ATexture *)ca.texture;
                    if (rtW == 0u) {
                        rtW = (uint32_t)[tex width];
                    }
                    if (rtH == 0u) {
                        rtH = (uint32_t)[tex height];
                    }
                    BOOL isMemless = ([tex storageMode] == MTLStorageModeMemoryless);
                    struct a7xx_color_attachment *dstCa = &_passDesc.colors[i];
                    dstCa->bo = isMemless ? NULL : [tex coreBO];
                    dstCa->offset = (uint64_t)[tex bufferOffset];
                    dstCa->layout = [tex hwLayout];
                    dstCa->format = [tex hwPixelFormat];
                    dstCa->pitch = (uint32_t)[tex bufferBytesPerRow];
                    dstCa->mip_level = (uint32_t)ca.level + (uint32_t)[tex parentRelativeLevel];
                    dstCa->array_layer = (uint32_t)ca.slice + (uint32_t)[tex parentRelativeSlice];
                    dstCa->load_op = m2a_a7xx_load_from_mtl(ca.loadAction);
                    dstCa->store_op = m2a_a7xx_store_from_mtl(ca.storeAction);
                    dstCa->clear_color[0] = (float)ca.clearColor.red;
                    dstCa->clear_color[1] = (float)ca.clearColor.green;
                    dstCa->clear_color[2] = (float)ca.clearColor.blue;
                    dstCa->clear_color[3] = (float)ca.clearColor.alpha;
                    dstCa->samples = ([tex sampleCount] > 0u) ? (uint32_t)[tex sampleCount] : 1u;
                    dstCa->memoryless = isMemless ? true : false;
                    if (ca.resolveTexture && [ca.resolveTexture isKindOfClass:[M2ATexture class]]) {
                        M2ATexture *rtex = (M2ATexture *)ca.resolveTexture;
                        _colorResolveTextures[i] = [rtex retain];
                        _colorResolveLevels[i] =
                            (uint32_t)ca.resolveLevel + (uint32_t)[rtex parentRelativeLevel];
                        _colorResolveSlices[i] =
                            (uint32_t)ca.resolveSlice + (uint32_t)[rtex parentRelativeSlice];
                        [commandBuffer retainResourceForLifetime:rtex];
                        if (ca.storeAction == MTLStoreActionMultisampleResolve ||
                            ca.storeAction == MTLStoreActionStoreAndMultisampleResolve) {
                            if (m2a_plugin_single_sample_enabled()) {
                                if (ca.loadAction != MTLLoadActionLoad &&
                                    ca.storeAction == MTLStoreActionMultisampleResolve) {
                                    dstCa->bo = [rtex coreBO];
                                    dstCa->offset = (uint64_t)[rtex bufferOffset];
                                    dstCa->layout = [rtex hwLayout];
                                    dstCa->format = [rtex hwPixelFormat];
                                    dstCa->pitch = (uint32_t)[rtex bufferBytesPerRow];
                                    dstCa->mip_level = _colorResolveLevels[i];
                                    dstCa->array_layer = _colorResolveSlices[i];
                                    dstCa->store_op = A7XX_STORE_STORE;
                                    dstCa->samples = 1u;
                                    dstCa->memoryless = false;
                                } else if ([tex coreBO] != NULL) {
                                    dstCa->store_op = A7XX_STORE_STORE;
                                    dstCa->samples = 1u;
                                    _colorSrcTextures[i] = [tex retain];
                                    _colorSrcLevels[i] = dstCa->mip_level;
                                    _colorSrcSlices[i] = dstCa->array_layer;
                                    _singleSampleResolveMask |= (1u << i);
                                } else {
                                    m2a_fill_color_resolve(dstCa, rtex,
                                                           _colorResolveLevels[i],
                                                           _colorResolveSlices[i]);
                                    dstCa->samples = 1u;
                                }
                            } else {
                                m2a_fill_color_resolve(dstCa, rtex,
                                                       _colorResolveLevels[i],
                                                       _colorResolveSlices[i]);
                            }
                        }
                    }
                    _colorSlotMap[i] = (int8_t)i;
                    if (M2A_TRACE_ENABLED()) {
                        _traceColorMips[i] = (uint32_t)[tex mipmapLevelCount];
                        const struct a7xx_tex_layout *tl = [tex hwLayout];
                        _traceColorUbwc[i] = (tl && tl->ubwc_enabled) ? 1u : 0u;
                    }
                    colorMask |= (1u << i);
                    maxColorCount = i + 1u;
                    [commandBuffer retainResourceForLifetime:tex];
                }
                _passDesc.color_count = maxColorCount;
                for (uint32_t k = 0u; k < maxColorCount; k++) {
                    if (_colorSlotMap[k] < 0) {
                        m2a_plugin_diag_hit(_device, M2A_DIAG_SPARSE_COLOR_ATTACH,
                                            "SPARSE_COLOR_ATTACH",
                                            (uint64_t)colorMask, (uint64_t)maxColorCount);
                        break;
                    }
                }
            }
            if (descriptor.depthAttachment && descriptor.depthAttachment.texture &&
                [descriptor.depthAttachment.texture isKindOfClass:[M2ATexture class]]) {
                MTLRenderPassDepthAttachmentDescriptor *da = descriptor.depthAttachment;
                M2ATexture *dtex = (M2ATexture *)da.texture;
                if (rtW == 0u) {
                    rtW = (uint32_t)[dtex width];
                }
                if (rtH == 0u) {
                    rtH = (uint32_t)[dtex height];
                }
                BOOL dMemless = ([dtex storageMode] == MTLStorageModeMemoryless);
                _hasDepthAttachment = YES;
                _passDesc.has_ds = true;
                _passDesc.ds.bo = dMemless ? NULL : [dtex coreBO];
                _passDesc.ds.offset = (uint64_t)[dtex bufferOffset];
                _passDesc.ds.layout = [dtex hwLayout];
                _passDesc.ds.format = [dtex hwPixelFormat];
                _passDesc.ds.pitch = (uint32_t)[dtex bufferBytesPerRow];
                _passDesc.ds.depth_load_op = m2a_a7xx_load_from_mtl(da.loadAction);
                _passDesc.ds.stencil_load_op = A7XX_LOAD_DONT_CARE;
                _depthStoreOp = m2a_a7xx_store_from_mtl(da.storeAction);
                _passDesc.ds.store_op = _depthStoreOp;
                _passDesc.ds.clear_depth = (float)da.clearDepth;
                _passDesc.ds.samples = ([dtex sampleCount] > 0u) ? (uint32_t)[dtex sampleCount] : 1u;
                _passDesc.ds.memoryless = dMemless ? true : false;
                if (M2A_TRACE_ENABLED()) {
                    const struct a7xx_tex_layout *dl = [dtex hwLayout];
                    _traceDsUbwc = (dl && dl->ubwc_enabled) ? YES : NO;
                }
                [commandBuffer retainResourceForLifetime:dtex];
            }
            if (descriptor.stencilAttachment && descriptor.stencilAttachment.texture &&
                [descriptor.stencilAttachment.texture isKindOfClass:[M2ATexture class]]) {
                MTLRenderPassStencilAttachmentDescriptor *sa = descriptor.stencilAttachment;
                M2ATexture *stex = (M2ATexture *)sa.texture;
                BOOL sMemless = ([stex storageMode] == MTLStorageModeMemoryless);
                _hasStencilAttachment = YES;
                if (_passDesc.has_ds && descriptor.depthAttachment &&
                    descriptor.depthAttachment.texture != stex) {
                    m2a_plugin_diag_hit(_device, M2A_DIAG_SEP_DEPTH_STENCIL_DROP,
                                        "SEP_DEPTH_STENCIL_DROP",
                                        (uint64_t)[(M2ATexture *)descriptor.depthAttachment.texture pixelFormat],
                                        (uint64_t)[stex pixelFormat]);
                }
                if (!_passDesc.has_ds) {
                    if (rtW == 0u) {
                        rtW = (uint32_t)[stex width];
                    }
                    if (rtH == 0u) {
                        rtH = (uint32_t)[stex height];
                    }
                    _passDesc.has_ds = true;
                    _passDesc.ds.bo = sMemless ? NULL : [stex coreBO];
                    _passDesc.ds.offset = (uint64_t)[stex bufferOffset];
                    _passDesc.ds.layout = [stex hwLayout];
                    _passDesc.ds.format = [stex hwPixelFormat];
                    _passDesc.ds.pitch = (uint32_t)[stex bufferBytesPerRow];
                    _passDesc.ds.depth_load_op = A7XX_LOAD_DONT_CARE;
                    _passDesc.ds.samples = ([stex sampleCount] > 0u) ? (uint32_t)[stex sampleCount] : 1u;
                    _passDesc.ds.memoryless = sMemless ? true : false;
                    if (M2A_TRACE_ENABLED()) {
                        const struct a7xx_tex_layout *sl = [stex hwLayout];
                        _traceDsUbwc = (sl && sl->ubwc_enabled) ? YES : NO;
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
            _passDesc.emit_draw_breadcrumbs =
                (M2A_TRACE_ENABLED() || m2a_draw_breadcrumbs_enabled()) ? true : false;
            /* Metal NDC +Y maps to top (originY); pass Vulkan-equivalent negative height. */
            _vpDesc.viewports[0].y = (float)rtH;
            _vpDesc.viewports[0].width = (float)rtW;
            _vpDesc.viewports[0].height = -(float)rtH;
            _vpDesc.viewports[0].max_depth = 1.0f;
            _vpDesc.scissors[0].width = rtW;
            _vpDesc.scissors[0].height = rtH;
            if (M2A_TRACE_ENABLED() && commandBuffer && [commandBuffer traceRecorder]) {
                _traceRpIdx = m2a_cb_recorder_begin_rp(
                    [commandBuffer traceRecorder], &_passDesc, _traceColorMips,
                    _traceColorUbwc, _traceDsUbwc ? true : false, NULL, false);
                _traceHasRp = (_traceRpIdx != UINT32_MAX);
            }
        }
    }
    return self;
}

- (void)_releaseBoundStageResources {
    for (uint32_t i = 0u; i < 31u; i++) {
        if (_vbBOs[i]) {
            m2a_bo_release(_vbBOs[i]);
            _vbBOs[i] = NULL;
        }
        if (_vsBufBOs[i]) {
            m2a_bo_release(_vsBufBOs[i]);
            _vsBufBOs[i] = NULL;
        }
        if (_fsBufBOs[i]) {
            m2a_bo_release(_fsBufBOs[i]);
            _fsBufBOs[i] = NULL;
        }
    }
    _vbMask = 0u;
    _vsBufMask = 0u;
    _fsBufMask = 0u;
    for (uint32_t i = 0u; i < 32u; i++) {
        if (_vsTexs[i]) {
            [_vsTexs[i] release];
            _vsTexs[i] = nil;
        }
        if (_fsTexs[i]) {
            [_fsTexs[i] release];
            _fsTexs[i] = nil;
        }
    }
    _vsTexMask = 0u;
    _fsTexMask = 0u;
    for (uint32_t i = 0u; i < 16u; i++) {
        if (_vsSamps[i]) {
            [_vsSamps[i] release];
            _vsSamps[i] = nil;
        }
        if (_fsSamps[i]) {
            [_fsSamps[i] release];
            _fsSamps[i] = nil;
        }
    }
    _vsSampMask = 0u;
    _fsSampMask = 0u;
    for (uint32_t i = 0u; i < M2A_A7XX_MAX_MRTS; i++) {
        if (_colorResolveTextures[i]) {
            [_colorResolveTextures[i] release];
            _colorResolveTextures[i] = nil;
        }
        if (_colorSrcTextures[i]) {
            [_colorSrcTextures[i] release];
            _colorSrcTextures[i] = nil;
        }
    }
    _singleSampleResolveMask = 0u;
}

- (void)dealloc {
    if (_traceHasRp || M2A_TRACE_ENABLED()) {
        for (uint32_t i = 0u; i < 31u; i++) {
            if (_traceVsBufBOs[i]) {
                m2a_bo_release(_traceVsBufBOs[i]);
                _traceVsBufBOs[i] = NULL;
            }
            if (_traceFsBufBOs[i]) {
                m2a_bo_release(_traceFsBufBOs[i]);
                _traceFsBufBOs[i] = NULL;
            }
        }
        for (uint32_t i = 0u; i < 32u; i++) {
            [_traceVsTextures[i] release];
            _traceVsTextures[i] = nil;
            [_traceFsTextures[i] release];
            _traceFsTextures[i] = nil;
        }
        for (uint32_t i = 0u; i < 16u; i++) {
            [_traceVsSamplers[i] release];
            _traceVsSamplers[i] = nil;
            [_traceFsSamplers[i] release];
            _traceFsSamplers[i] = nil;
        }
    }
    if (_hwEnc && _hwEnc->active) {
        (void)a7xx_render_pass_end(_hwEnc);
        _hwEnc = NULL;
    }
    [self _releaseBoundStageResources];
    [_pipeline release];
    _pipeline = nil;
    [_depthStencil release];
    _depthStencil = nil;
    [super dealloc];
}

- (void)endEncoding {
    if (!_ended && !_hwEnc && _passDesc.width > 0u && _passDesc.height > 0u) {
        (void)[self _ensureHwEncoderStarted];
    }
    if (_hwEnc && _hwEnc->active) {
        if (M2A_TRACE_ENABLED() && _traceHasRp && _commandBuffer && [_commandBuffer traceRecorder]) {
            m2a_cb_recorder_end_rp([_commandBuffer traceRecorder], _traceRpIdx,
                                   &_hwEnc->gmem, _hwEnc->use_gmem, _passDesc.uses_fb_fetch);
        }
        (void)a7xx_render_pass_end(_hwEnc);
        _hwEnc = NULL;
        if (_singleSampleResolveMask != 0u && _commandBuffer && [_commandBuffer coreCmdBuf]) {
            struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
            const struct m2a_chip_info *chip =
                (st && st->core_dev) ? m2a_device_chip_info(st->core_dev) : NULL;
            struct m2a_cmdbuf *coreCB = [_commandBuffer coreCmdBuf];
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
                    op.flush_after = true;
                    a7xx_hw_emit_blit(coreCB, &op);
                }
            }
            _singleSampleResolveMask = 0u;
        }
        if (_commandBuffer && [_commandBuffer coreCmdBuf]) {
            a7xx_cb_ensure_end_flush([_commandBuffer coreCmdBuf]);
            [_commandBuffer markHasGpuWork];
        }
    }
    [self _releaseBoundStageResources];
    [super endEncoding];
}

- (void)_syncVertexBuffersToHw {
    if (!_hwEnc || !_hwEnc->active) {
        return;
    }
    const struct a7xx_vertex_input_cso *hvi = _pipeline ? [_pipeline hwVertexInput] : NULL;
    if (hvi && hvi->binding_count == 0u && hvi->attrib_count == 0u) {
        _vbDirty = NO;
        return;
    }
    BOOL hasExplicitBindings = (hvi && hvi->binding_count > 0u);
    for (uint32_t i = 0u; i < 31u; i++) {
        if ((_vbMask & (1u << i)) == 0u || !_vbBOs[i]) {
            continue;
        }
        int8_t vfdSlot = _pipeline ? [_pipeline vfdSlotForMtlBufferIndex:i] : -1;
        if (vfdSlot < 0) {
            if (!hasExplicitBindings && i < M2A_A7XX_MAX_VERTEX_ATTRS) {
                vfdSlot = (int8_t)i;
            } else {
                continue;
            }
        }
        uint32_t stride = _vbHasDynStride[i]
                              ? _vbStrides[i]
                              : (_pipeline ? [_pipeline strideForMtlBufferIndex:i] : _vbStrides[i]);
        a7xx_render_bind_vb(_hwEnc, (uint32_t)vfdSlot, _vbBOs[i],
                            _vbOffsets[i], _vbSizes[i], stride);
    }
    _vbDirty = NO;
}

static void m2a_pack_stage_buf_slots(struct m2a_cmdbuf *coreCB,
                                     uint8_t *map,
                                     uint32_t mask,
                                     struct m2a_bo *const *bos,
                                     const uint64_t *offsets,
                                     const uint64_t *sizes,
                                     uint32_t uboBase,
                                     uint32_t iboBase) {
    for (uint32_t s = 0u; s < 31u; s++) {
        if ((mask & (1u << s)) == 0u || !bos[s]) {
            continue;
        }
        uint64_t span = sizes[s];
        if (span == 0ULL && offsets[s] < bos[s]->logical_size) {
            span = bos[s]->logical_size - offsets[s];
        }
        uint64_t iova = bos[s]->iova + offsets[s];
        uint64_t uboIova = iova;
        uint64_t uboSpan = span;
        (void)m2a_cmdbuf_stage_aligned_ubo(coreCB, bos[s], offsets[s], span, &uboIova, &uboSpan);
        uint32_t desc[16];
        a7xx_pack_ubo_desc64(desc, uboIova, uboSpan);
        memcpy(map + (size_t)(uboBase + s) * M2A_BINDLESS_BUF_DESC_SIZE, desc, sizeof(desc));
        a7xx_pack_ibo_buf_desc64(desc, iova, span, 4u);
        memcpy(map + (size_t)(iboBase + s) * M2A_BINDLESS_BUF_DESC_SIZE, desc, sizeof(desc));
    }
}

- (void)_flushPendingState {
    if (!_hwEnc || !_hwEnc->active) {
        return;
    }
    if (_rastDirty) {
        _rastCSOSlot ^= 1u;
        if (a7xx_rasterizer_cso_bake(&_rastCSO[_rastCSOSlot], &_rastDesc) == M2A_OK) {
            a7xx_render_bind_rasterizer(_hwEnc, &_rastCSO[_rastCSOSlot]);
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
    BOOL needBuf = _stageBufDirty &&
                   (_vsBufMask != 0u || _fsBufMask != 0u ||
                    (_pipeline && ([_pipeline vsUsesBuf] || [_pipeline fsUsesBuf] ||
                                   [_pipeline vsNumImages] > 0u || [_pipeline fsNumImages] > 0u)));
    if (needBuf) {
        struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
        if (st && st->core_dev) {
            uint32_t maxSlot = 0u;
            if (_vsBufMask != 0u) {
                uint32_t vsHi = M2A_STAGE_BUF_IBO_BASE_VS + (31u - (uint32_t)__builtin_clz(_vsBufMask));
                if (vsHi > maxSlot) maxSlot = vsHi;
            } else if (_pipeline && [_pipeline vsUsesBuf]) {
                uint32_t vsMin = M2A_STAGE_BUF_UBO_BASE_VS;
                if (vsMin > maxSlot) maxSlot = vsMin;
            }
            if (_fsBufMask != 0u) {
                uint32_t fsHi = M2A_STAGE_BUF_IBO_BASE_FS + (31u - (uint32_t)__builtin_clz(_fsBufMask));
                if (fsHi > maxSlot) maxSlot = fsHi;
            } else if (_pipeline && [_pipeline fsUsesBuf]) {
                uint32_t fsMin = M2A_STAGE_BUF_UBO_BASE_FS;
                if (fsMin > maxSlot) maxSlot = fsMin;
            }
            if (_pipeline && [_pipeline vsNumImages] > 0u && _vsTexMask != 0u) {
                uint32_t viHi = M2A_STAGE_BUF_IMG_BASE_VS + (31u - (uint32_t)__builtin_clz(_vsTexMask));
                if (viHi > maxSlot) maxSlot = viHi;
            }
            if (_pipeline && [_pipeline fsNumImages] > 0u && _fsTexMask != 0u) {
                uint32_t fiHi = M2A_STAGE_BUF_IMG_BASE_FS + (31u - (uint32_t)__builtin_clz(_fsTexMask));
                if (fiHi > maxSlot) maxSlot = fiHi;
            }
            uint64_t tblBytes = (uint64_t)(maxSlot + 1u) * M2A_BINDLESS_BUF_DESC_SIZE;
            if (tblBytes < 64ULL) {
                tblBytes = 64ULL;
            }
            struct m2a_cmdbuf *coreCB = _commandBuffer ? [_commandBuffer coreCmdBuf] : NULL;
            struct m2a_bo *tblBO = NULL;
            uint64_t tblOff = 0ULL;
            uint8_t *map = NULL;
            BOOL fromSlab = NO;
            m2a_status_t allocSt = M2A_OK;
            if (m2a_alloc_transient_or_bo(coreCB, st->core_dev, tblBytes,
                                          M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                          &tblBO, &tblOff, (void **)&map, &fromSlab, &allocSt)) {
                memset(map, 0, (size_t)tblBytes);
                m2a_pack_stage_buf_slots(coreCB, map, _vsBufMask, _vsBufBOs,
                                         _vsBufOffsets, _vsBufSizes,
                                         M2A_STAGE_BUF_UBO_BASE_VS, M2A_STAGE_BUF_IBO_BASE_VS);
                m2a_pack_stage_buf_slots(coreCB, map, _fsBufMask, _fsBufBOs,
                                         _fsBufOffsets, _fsBufSizes,
                                         M2A_STAGE_BUF_UBO_BASE_FS, M2A_STAGE_BUF_IBO_BASE_FS);
                if (_pipeline && [_pipeline vsNumImages] > 0u) {
                    for (uint32_t s = 0u; s < 32u; s++) {
                        uint32_t desc[16];
                        if ((_vsTexMask & (1u << s)) != 0u && _vsTexs[s] &&
                            [_vsTexs[s] packHwStorageConst64:desc]) {
                            memcpy(map + (size_t)(M2A_STAGE_BUF_IMG_BASE_VS + s) * M2A_BINDLESS_BUF_DESC_SIZE,
                                   desc, sizeof(desc));
                        }
                    }
                }
                if (_pipeline && [_pipeline fsNumImages] > 0u) {
                    for (uint32_t s = 0u; s < 32u; s++) {
                        uint32_t desc[16];
                        if ((_fsTexMask & (1u << s)) != 0u && _fsTexs[s] &&
                            [_fsTexs[s] packHwStorageConst64:desc]) {
                            memcpy(map + (size_t)(M2A_STAGE_BUF_IMG_BASE_FS + s) * M2A_BINDLESS_BUF_DESC_SIZE,
                                   desc, sizeof(desc));
                        }
                    }
                    if (_fsTexMask != 0u) {
                        m2a_plugin_diag_hit(_device, M2A_DIAG_FS_STORAGE_IMAGE,
                                            "FS_STORAGE_IMAGE",
                                            (uint64_t)[_pipeline fsNumImages],
                                            (uint64_t)_fsTexMask);
                    }
                }
                if (!fromSlab) {
                    m2a_bo_sync_cache(tblBO, 0ULL, tblBytes, M2A_CACHE_CLEAN);
                }
                a7xx_render_bind_bindless(_hwEnc, M2A_PLUGIN_SET_STAGE_BUF,
                                          tblBO, tblOff, M2A_BINDLESS_DESCRIPTOR_64B);
                if (!fromSlab) {
                    m2a_bo_release(tblBO);
                }
            } else {
                m2a_note_transient_oom(_device, st->core_dev, tblBytes, allocSt);
                _encodingFailed = YES;
                return;
            }
        }
        _stageBufDirty = NO;
    }

    int32_t vsNullTex = _pipeline ? [_pipeline vsNullTexIdx] : -1;
    int32_t fsNullTex = _pipeline ? [_pipeline fsNullTexIdx] : -1;
    uint32_t vsNumTex = _pipeline ? [_pipeline vsNumTex] : 0u;
    uint32_t fsNumTex = _pipeline ? [_pipeline fsNumTex] : 0u;
    BOOL vsNeedsTex = (_vsTexMask != 0u || (_pipeline && ([_pipeline vsUsesTex] || vsNullTex >= 0 || vsNumTex > 0u)));
    BOOL fsNeedsTex = (_fsTexMask != 0u || (_pipeline && ([_pipeline fsUsesTex] || fsNullTex >= 0 || fsNumTex > 0u)));
    if (_stageTexDirty && (vsNeedsTex || fsNeedsTex)) {
        struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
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
            struct m2a_bo *nullTexBO = NULL;
            uint32_t nullConst[16];
            memset(nullConst, 0, sizeof(nullConst));
            BOOL hasNull = m2a_plugin_ensure_null_tex(st, &nullTexBO, nullConst);
            uint64_t tblBytes = (uint64_t)(maxSlot + 1u) * 64ULL;
            struct m2a_cmdbuf *coreCB = _commandBuffer ? [_commandBuffer coreCmdBuf] : NULL;
            struct m2a_bo *tblBO = NULL;
            uint64_t tblOff = 0ULL;
            uint8_t *map = NULL;
            BOOL fromSlab = NO;
            m2a_status_t allocSt = M2A_OK;
            if (m2a_alloc_transient_or_bo(coreCB, st->core_dev, tblBytes,
                                          M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                          &tblBO, &tblOff, (void **)&map, &fromSlab, &allocSt)) {
                if (hasNull && nullTexBO && coreCB && !_nullTexAttached) {
                    (void)m2a_cmdbuf_attach_bo(coreCB, nullTexBO);
                    _nullTexAttached = YES;
                }
                if (vsNeedsTex) {
                    for (uint32_t s = 0u; s <= vsMax; s++) {
                        uint8_t *slotPtr = map + (size_t)(M2A_STAGE_TEX_BASE_VS + s) * 64u;
                        uint32_t desc[16];
                        if ((_vsTexMask & (1u << s)) != 0u && _vsTexs[s] &&
                            [_vsTexs[s] packHwTexConst64:desc]) {
                            memcpy(slotPtr, desc, sizeof(desc));
                        } else if (hasNull) {
                            memcpy(slotPtr, nullConst, sizeof(nullConst));
                        } else {
                            memset(slotPtr, 0, sizeof(desc));
                        }
                    }
                }
                if (fsNeedsTex) {
                    for (uint32_t s = 0u; s <= fsMax; s++) {
                        uint8_t *slotPtr = map + (size_t)(M2A_STAGE_TEX_BASE_FS + s) * 64u;
                        uint32_t desc[16];
                        if ((_fsTexMask & (1u << s)) != 0u && _fsTexs[s] &&
                            [_fsTexs[s] packHwTexConst64:desc]) {
                            memcpy(slotPtr, desc, sizeof(desc));
                        } else if (hasNull) {
                            memcpy(slotPtr, nullConst, sizeof(nullConst));
                        } else {
                            memset(slotPtr, 0, sizeof(desc));
                        }
                    }
                }
                if (!fromSlab) {
                    m2a_bo_sync_cache(tblBO, 0ULL, tblBytes, M2A_CACHE_CLEAN);
                }
                a7xx_render_bind_bindless(_hwEnc, M2A_PLUGIN_SET_STAGE_TEX,
                                          tblBO, tblOff, M2A_BINDLESS_DESCRIPTOR_64B);
                if (!fromSlab) {
                    m2a_bo_release(tblBO);
                }
            } else {
                m2a_note_transient_oom(_device, st->core_dev, tblBytes, allocSt);
                _encodingFailed = YES;
                return;
            }
        }
        _stageTexDirty = NO;
    }

#ifdef M2A_ENABLE_COMPILER
    const struct m2a_inline_sampler *vsInlines = NULL;
    const struct m2a_inline_sampler *fsInlines = NULL;
    uint32_t vsInlineCnt = _pipeline ? [_pipeline vsInlineSamplers:&vsInlines] : 0u;
    uint32_t fsInlineCnt = _pipeline ? [_pipeline fsInlineSamplers:&fsInlines] : 0u;
#else
    uint32_t vsInlineCnt = 0u;
    uint32_t fsInlineCnt = 0u;
#endif
    BOOL vsNeedsSamp = (_vsSampMask != 0u || vsInlineCnt > 0u || (_pipeline && [_pipeline vsUsesSamp]));
    BOOL fsNeedsSamp = (_fsSampMask != 0u || fsInlineCnt > 0u || (_pipeline && [_pipeline fsUsesSamp]));
    if (_stageSampDirty && (vsNeedsSamp || fsNeedsSamp)) {
        struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
        if (st && st->core_dev) {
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
            uint32_t defSamp[4];
            m2a_plugin_ensure_default_samp(st, defSamp);
            uint64_t tblBytes = (uint64_t)(maxSlot + 1u) * 16ULL;
            if (tblBytes < 64ULL) {
                tblBytes = 64ULL;
            }
            struct m2a_cmdbuf *coreCB = _commandBuffer ? [_commandBuffer coreCmdBuf] : NULL;
            struct m2a_bo *tblBO = NULL;
            uint64_t tblOff = 0ULL;
            uint8_t *map = NULL;
            BOOL fromSlab = NO;
            m2a_status_t allocSt = M2A_OK;
            if (m2a_alloc_transient_or_bo(coreCB, st->core_dev, tblBytes,
                                          M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                          &tblBO, &tblOff, (void **)&map, &fromSlab, &allocSt)) {
                if (vsNeedsSamp) {
                    for (uint32_t s = 0u; s <= vsMaxS; s++) {
                        uint8_t *slotPtr = map + (size_t)(M2A_STAGE_SAMP_BASE_VS + s) * 16u;
                        if (s < 16u && (_vsSampMask & (1u << s)) != 0u && _vsSamps[s]) {
                            uint32_t desc[4];
                            [_vsSamps[s] packHwSamp16:desc];
                            memcpy(slotPtr, desc, sizeof(desc));
                        } else {
                            memcpy(slotPtr, defSamp, sizeof(defSamp));
                        }
                    }
                }
                if (fsNeedsSamp) {
                    for (uint32_t s = 0u; s <= fsMaxS; s++) {
                        uint8_t *slotPtr = map + (size_t)(M2A_STAGE_SAMP_BASE_FS + s) * 16u;
                        if (s < 16u && (_fsSampMask & (1u << s)) != 0u && _fsSamps[s]) {
                            uint32_t desc[4];
                            [_fsSamps[s] packHwSamp16:desc];
                            memcpy(slotPtr, desc, sizeof(desc));
                        } else {
                            memcpy(slotPtr, defSamp, sizeof(defSamp));
                        }
                    }
                }
#ifdef M2A_ENABLE_COMPILER
                for (uint32_t k = 0u; k < vsInlineCnt; k++) {
                    uint32_t slot = M2A_STAGE_SAMP_BASE_VS + vsInlines[k].slot;
                    if (slot <= maxSlot) {
                        uint32_t desc[4];
                        m2a_plugin_pack_inline_sampler(&vsInlines[k], desc);
                        memcpy(map + (size_t)slot * 16u, desc, sizeof(desc));
                    }
                }
                for (uint32_t k = 0u; k < fsInlineCnt; k++) {
                    uint32_t slot = M2A_STAGE_SAMP_BASE_FS + fsInlines[k].slot;
                    if (slot <= maxSlot) {
                        uint32_t desc[4];
                        m2a_plugin_pack_inline_sampler(&fsInlines[k], desc);
                        memcpy(map + (size_t)slot * 16u, desc, sizeof(desc));
                    }
                }
#endif
                if (!fromSlab) {
                    m2a_bo_sync_cache(tblBO, 0ULL, tblBytes, M2A_CACHE_CLEAN);
                }
                a7xx_render_bind_bindless(_hwEnc, M2A_PLUGIN_SET_STAGE_SAMP,
                                          tblBO, tblOff, M2A_BINDLESS_DESCRIPTOR_16B);
                if (!fromSlab) {
                    m2a_bo_release(tblBO);
                }
            } else {
                m2a_note_transient_oom(_device, st->core_dev, tblBytes, allocSt);
                _encodingFailed = YES;
                return;
            }
        }
        _stageSampDirty = NO;
    }
}

- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipelineState {
    if (_pipeline == (id)pipelineState && _hwEnc && _hwEnc->active) {
        return;
    }
    if (_pipeline != (id)pipelineState) {
        [_pipeline release];
        _pipeline = [(M2ARenderPipelineState *)pipelineState retain];
    }
    [_commandBuffer retainResourceForLifetime:pipelineState];
    if (_pipeline && [_pipeline usesFramebufferFetch] && [self _deviceSupportsFramebufferRead]) {
        _passDesc.uses_fb_fetch = true;
    }
    _vbDirty = YES;
    _stageBufDirty = YES;
    _stageTexDirty = YES;
    _stageSampDirty = YES;
    if (_hwEnc && _pipeline) {
        const struct a7xx_graphics_pipeline *hp = [_pipeline hwPipeline];
        const struct a7xx_blend_cso *hb = [_pipeline hwBlend];
        const struct a7xx_vertex_input_cso *hvi = [_pipeline hwVertexInput];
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
        if (_vbMask != 0u) {
            [self _syncVertexBuffersToHw];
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
    [self useResource:buffer
                usage:1u
               stages:isVertex ? MTLRenderStageVertex : MTLRenderStageFragment];
    if (!buffer || ![buffer isKindOfClass:[M2ABuffer class]]) {
        if (isVertex) {
            if ((_vbMask & (1u << index)) != 0u || _vbBOs[index]) {
                if (_vbBOs[index]) {
                    m2a_bo_release(_vbBOs[index]);
                    _vbBOs[index] = NULL;
                }
                _vbOffsets[index] = 0ULL;
                _vbSizes[index] = 0u;
                _vbStrides[index] = 0u;
                _vbHasDynStride[index] = NO;
                _vbMask &= ~(1u << index);
                _vbDirty = YES;
            }
            if ((_vsBufMask & (1u << index)) != 0u || _vsBufBOs[index]) {
                if (_vsBufBOs[index]) {
                    m2a_bo_release(_vsBufBOs[index]);
                    _vsBufBOs[index] = NULL;
                }
                _vsBufOffsets[index] = 0ULL;
                _vsBufSizes[index] = 0ULL;
                _vsBufMask &= ~(1u << index);
                _stageBufDirty = YES;
            }
        } else {
            if ((_fsBufMask & (1u << index)) != 0u || _fsBufBOs[index]) {
                if (_fsBufBOs[index]) {
                    m2a_bo_release(_fsBufBOs[index]);
                    _fsBufBOs[index] = NULL;
                }
                _fsBufOffsets[index] = 0ULL;
                _fsBufSizes[index] = 0ULL;
                _fsBufMask &= ~(1u << index);
                _stageBufDirty = YES;
            }
        }
        if (M2A_TRACE_ENABLED()) {
            struct m2a_bo **tarr = isVertex ? _traceVsBufBOs : _traceFsBufBOs;
            uint64_t *toff = isVertex ? _traceVsBufOffsets : _traceFsBufOffsets;
            uint64_t *tsz = isVertex ? _traceVsBufSizes : _traceFsBufSizes;
            uint32_t *tmask = isVertex ? &_traceVsBufMask : &_traceFsBufMask;
            if (tarr[index]) {
                m2a_bo_release(tarr[index]);
                tarr[index] = NULL;
            }
            toff[index] = 0ULL;
            tsz[index] = 0ULL;
            *tmask &= ~(1u << index);
        }
        return;
    }
    struct m2a_bo *bo = [(M2ABuffer *)buffer coreBO];
    if (!bo) {
        return;
    }
    uint64_t avail = (bo->logical_size > offset) ? (bo->logical_size - (uint64_t)offset) : 0ULL;
    if (isVertex) {
        uint32_t sz = (avail > UINT32_MAX) ? UINT32_MAX : (uint32_t)avail;
        uint32_t effStride = hasDynStride
                                 ? (uint32_t)stride
                                 : (_pipeline ? [_pipeline strideForMtlBufferIndex:index] : 0u);
        BOOL dynFlag = hasDynStride ? YES : NO;
        if (_vbBOs[index] != bo || _vbOffsets[index] != (uint64_t)offset ||
            _vbSizes[index] != sz || _vbStrides[index] != effStride ||
            _vbHasDynStride[index] != dynFlag || (_vbMask & (1u << index)) == 0u) {
            if (_vbBOs[index] != bo) {
                if (_vbBOs[index]) {
                    m2a_bo_release(_vbBOs[index]);
                }
                _vbBOs[index] = m2a_bo_retain(bo);
            }
            _vbOffsets[index] = (uint64_t)offset;
            _vbSizes[index] = sz;
            _vbHasDynStride[index] = dynFlag;
            _vbStrides[index] = effStride;
            _vbMask |= (1u << index);
            _vbDirty = YES;
        }

        if (_vsBufBOs[index] != bo || _vsBufOffsets[index] != (uint64_t)offset ||
            _vsBufSizes[index] != avail || (_vsBufMask & (1u << index)) == 0u) {
            if (_vsBufBOs[index] != bo) {
                if (_vsBufBOs[index]) {
                    m2a_bo_release(_vsBufBOs[index]);
                }
                _vsBufBOs[index] = m2a_bo_retain(bo);
            }
            _vsBufOffsets[index] = (uint64_t)offset;
            _vsBufSizes[index] = avail;
            _vsBufMask |= (1u << index);
            _stageBufDirty = YES;
        }
    } else {
        if (_fsBufBOs[index] != bo || _fsBufOffsets[index] != (uint64_t)offset ||
            _fsBufSizes[index] != avail || (_fsBufMask & (1u << index)) == 0u) {
            if (_fsBufBOs[index] != bo) {
                if (_fsBufBOs[index]) {
                    m2a_bo_release(_fsBufBOs[index]);
                }
                _fsBufBOs[index] = m2a_bo_retain(bo);
            }
            _fsBufOffsets[index] = (uint64_t)offset;
            _fsBufSizes[index] = avail;
            _fsBufMask |= (1u << index);
            _stageBufDirty = YES;
        }
    }
    if (M2A_TRACE_ENABLED()) {
        struct m2a_bo **tarr = isVertex ? _traceVsBufBOs : _traceFsBufBOs;
        uint64_t *toff = isVertex ? _traceVsBufOffsets : _traceFsBufOffsets;
        uint64_t *tsz = isVertex ? _traceVsBufSizes : _traceFsBufSizes;
        uint32_t *tmask = isVertex ? &_traceVsBufMask : &_traceFsBufMask;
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

- (void)_bindStageBytes:(const void *)bytes
                 length:(NSUInteger)length
                atIndex:(NSUInteger)index
               isVertex:(BOOL)isVertex
           hasDynStride:(BOOL)hasDynStride
                 stride:(NSUInteger)stride {
    if (index >= 31u || !bytes || length == 0u) {
        return;
    }
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
    if (!st || !st->core_dev) {
        return;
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
        }
        if (isVertex) {
            if (_vbBOs[index]) {
                m2a_bo_release(_vbBOs[index]);
            }
            _vbBOs[index] = m2a_bo_retain(bo);
            _vbOffsets[index] = off;
            _vbSizes[index] = (length > UINT32_MAX) ? UINT32_MAX : (uint32_t)length;
            if (hasDynStride) {
                _vbHasDynStride[index] = YES;
                _vbStrides[index] = (uint32_t)stride;
            } else {
                _vbHasDynStride[index] = NO;
                _vbStrides[index] = _pipeline ? [_pipeline strideForMtlBufferIndex:index] : 0u;
            }
            _vbMask |= (1u << index);
            _vbDirty = YES;

            if (_vsBufBOs[index]) {
                m2a_bo_release(_vsBufBOs[index]);
            }
            _vsBufBOs[index] = fromSlab ? m2a_bo_retain(bo) : bo;
            _vsBufOffsets[index] = off;
            _vsBufSizes[index] = (uint64_t)length;
            _vsBufMask |= (1u << index);
        } else {
            if (_fsBufBOs[index]) {
                m2a_bo_release(_fsBufBOs[index]);
            }
            _fsBufBOs[index] = fromSlab ? m2a_bo_retain(bo) : bo;
            _fsBufOffsets[index] = off;
            _fsBufSizes[index] = (uint64_t)length;
            _fsBufMask |= (1u << index);
        }
        _stageBufDirty = YES;
        if (M2A_TRACE_ENABLED()) {
            struct m2a_bo **tarr = isVertex ? _traceVsBufBOs : _traceFsBufBOs;
            uint64_t *toff = isVertex ? _traceVsBufOffsets : _traceFsBufOffsets;
            uint64_t *tsz = isVertex ? _traceVsBufSizes : _traceFsBufSizes;
            uint32_t *tmask = isVertex ? &_traceVsBufMask : &_traceFsBufMask;
            if (tarr[index]) {
                m2a_bo_release(tarr[index]);
            }
            tarr[index] = m2a_bo_retain(bo);
            toff[index] = off;
            tsz[index] = (uint64_t)length;
            *tmask |= (1u << index);
        }
    } else {
        m2a_note_transient_oom(_device, st->core_dev, (uint64_t)length, allocSt);
        _encodingFailed = YES;
    }
}

- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self _bindStageBuffer:buffer offset:offset atIndex:index isVertex:YES hasDynStride:NO stride:0u];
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
        _stageBufDirty = YES;
    }
    if (M2A_TRACE_ENABLED() && _traceVsBufBOs[index]) {
        uint64_t avail = (_traceVsBufBOs[index]->logical_size > offset)
                             ? (_traceVsBufBOs[index]->logical_size - (uint64_t)offset)
                             : 0ULL;
        _traceVsBufOffsets[index] = (uint64_t)offset;
        _traceVsBufSizes[index] = avail;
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
    [self _bindStageBytes:bytes length:length atIndex:index isVertex:YES hasDynStride:NO stride:0u];
}

- (void)setFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self _bindStageBuffer:buffer offset:offset atIndex:index isVertex:NO hasDynStride:NO stride:0u];
}

- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index < 31u && _fsBufBOs[index]) {
        uint64_t avail = (_fsBufBOs[index]->logical_size > offset)
                             ? (_fsBufBOs[index]->logical_size - (uint64_t)offset)
                             : 0ULL;
        _fsBufOffsets[index] = (uint64_t)offset;
        _fsBufSizes[index] = avail;
        _stageBufDirty = YES;
    }
    if (M2A_TRACE_ENABLED() && index < 31u && _traceFsBufBOs[index]) {
        uint64_t avail = (_traceFsBufBOs[index]->logical_size > offset)
                             ? (_traceFsBufBOs[index]->logical_size - (uint64_t)offset)
                             : 0ULL;
        _traceFsBufOffsets[index] = (uint64_t)offset;
        _traceFsBufSizes[index] = avail;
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
    [self _bindStageBytes:bytes length:length atIndex:index isVertex:NO hasDynStride:NO stride:0u];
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
    [self useResource:texture usage:1u stages:stages];
    M2ATexture *mtex = (texture && [texture isKindOfClass:[M2ATexture class]])
                           ? (M2ATexture *)texture : nil;
    uint32_t bit = (1u << (uint32_t)index);
    BOOL changed = NO;
    if ((stages & MTLRenderStageVertex) != 0u || stages == 0u) {
        uint32_t newMask = mtex ? (_vsTexMask | bit) : (_vsTexMask & ~bit);
        if (_vsTexs[index] != mtex || newMask != _vsTexMask) {
            changed = YES;
            [_vsTexs[index] release];
            _vsTexs[index] = [mtex retain];
            _vsTexMask = newMask;
        }
    }
    if ((stages & MTLRenderStageFragment) != 0u || stages == 0u) {
        uint32_t newMask = mtex ? (_fsTexMask | bit) : (_fsTexMask & ~bit);
        if (_fsTexs[index] != mtex || newMask != _fsTexMask) {
            changed = YES;
            [_fsTexs[index] release];
            _fsTexs[index] = [mtex retain];
            _fsTexMask = newMask;
        }
    }
    if (changed) {
        _stageTexDirty = YES;
        if (!_pipeline || [_pipeline vsNumImages] > 0u || [_pipeline fsNumImages] > 0u) {
            _stageBufDirty = YES;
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
    [_commandBuffer retainResourceForLifetime:sampler];
    M2ASamplerState *msamp = (sampler && [sampler isKindOfClass:[M2ASamplerState class]])
                                 ? (M2ASamplerState *)sampler : nil;
    uint32_t bit = (1u << (uint32_t)index);
    BOOL changed = NO;
    if ((stages & MTLRenderStageVertex) != 0u || stages == 0u) {
        uint32_t newMask = msamp ? (_vsSampMask | bit) : (_vsSampMask & ~bit);
        if (_vsSamps[index] != msamp || newMask != _vsSampMask) {
            changed = YES;
            [_vsSamps[index] release];
            _vsSamps[index] = [msamp retain];
            _vsSampMask = newMask;
        }
    }
    if ((stages & MTLRenderStageFragment) != 0u || stages == 0u) {
        uint32_t newMask = msamp ? (_fsSampMask | bit) : (_fsSampMask & ~bit);
        if (_fsSamps[index] != msamp || newMask != _fsSampMask) {
            changed = YES;
            [_fsSamps[index] release];
            _fsSamps[index] = [msamp retain];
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
        M2ATexture *nt = [texture isKindOfClass:[M2ATexture class]] ? (M2ATexture *)texture : nil;
        if (_traceVsTextures[index] != nt) {
            [_traceVsTextures[index] release];
            _traceVsTextures[index] = [nt retain];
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
    [self _bindStageTexture:texture atIndex:index stages:MTLRenderStageFragment];
    if (M2A_TRACE_ENABLED() && index < 32u) {
        M2ATexture *nt = [texture isKindOfClass:[M2ATexture class]] ? (M2ATexture *)texture : nil;
        if (_traceFsTextures[index] != nt) {
            [_traceFsTextures[index] release];
            _traceFsTextures[index] = [nt retain];
        }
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

- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    [self _bindStageSampler:sampler atIndex:index stages:MTLRenderStageVertex];
    if (M2A_TRACE_ENABLED() && index < 16u) {
        M2ASamplerState *ns = [sampler isKindOfClass:[M2ASamplerState class]] ? (M2ASamplerState *)sampler : nil;
        if (_traceVsSamplers[index] != ns) {
            [_traceVsSamplers[index] release];
            _traceVsSamplers[index] = [ns retain];
        }
    }
}

- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    [self _bindStageSampler:sampler atIndex:index stages:MTLRenderStageFragment];
    if (M2A_TRACE_ENABLED() && index < 16u) {
        M2ASamplerState *ns = [sampler isKindOfClass:[M2ASamplerState class]] ? (M2ASamplerState *)sampler : nil;
        if (_traceFsSamplers[index] != ns) {
            [_traceFsSamplers[index] release];
            _traceFsSamplers[index] = [ns retain];
        }
    }
}

- (void)setDepthStencilState:(id<MTLDepthStencilState>)depthStencilState {
    if (_depthStencil != (id)depthStencilState) {
        [_depthStencil release];
        _depthStencil = [(M2ADepthStencilState *)depthStencilState retain];
    }
    [_commandBuffer retainResourceForLifetime:depthStencilState];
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
    uint32_t n = (uint32_t)count;
    if (n > M2A_A7XX_MAX_VIEWPORTS) {
        n = M2A_A7XX_MAX_VIEWPORTS;
    }
    _vpDesc.viewport_count = n;
    for (uint32_t i = 0u; i < n; i++) {
        _vpDesc.viewports[i].x = (float)viewports[i].originX;
        /* Metal NDC +Y maps to top (originY); convert to Vulkan-convention negative height. */
        _vpDesc.viewports[i].y = (float)(viewports[i].originY + viewports[i].height);
        _vpDesc.viewports[i].width = (float)viewports[i].width;
        _vpDesc.viewports[i].height = -(float)viewports[i].height;
        _vpDesc.viewports[i].min_depth = (float)viewports[i].znear;
        _vpDesc.viewports[i].max_depth = (float)viewports[i].zfar;
    }
    _vpDirty = YES;
}

- (void)setScissorRect:(MTLScissorRect)rect {
    [self setScissorRects:&rect count:1u];
}

- (void)setScissorRects:(const MTLScissorRect *)scissorRects count:(NSUInteger)count {
    if (!scissorRects || count == 0u) {
        return;
    }
    uint32_t n = (uint32_t)count;
    if (n > M2A_A7XX_MAX_VIEWPORTS) {
        n = M2A_A7XX_MAX_VIEWPORTS;
    }
    for (uint32_t i = 0u; i < n; i++) {
        _vpDesc.scissors[i].x = (uint32_t)scissorRects[i].x;
        _vpDesc.scissors[i].y = (uint32_t)scissorRects[i].y;
        _vpDesc.scissors[i].width = (uint32_t)scissorRects[i].width;
        _vpDesc.scissors[i].height = (uint32_t)scissorRects[i].height;
    }
    _vpDirty = YES;
}

- (void)setCullMode:(MTLCullMode)cullMode {
    if (cullMode == MTLCullModeFront) {
        _rastDesc.cull_mode = A7XX_CULL_FRONT;
    } else if (cullMode == MTLCullModeBack) {
        _rastDesc.cull_mode = A7XX_CULL_BACK;
    } else {
        _rastDesc.cull_mode = A7XX_CULL_NONE;
    }
    _rastDirty = YES;
}

- (void)setFrontFacingWinding:(MTLWinding)frontFacingWinding {
    _rastDesc.front_cw = (frontFacingWinding == MTLWindingClockwise);
    _rastDirty = YES;
}

- (void)setTriangleFillMode:(MTLTriangleFillMode)fillMode {
    _rastDesc.polygon_mode = (fillMode == MTLTriangleFillModeLines) ? A7XX_POLY_LINE : A7XX_POLY_FILL;
    _rastDirty = YES;
}

- (void)setDepthBias:(float)depthBias slopeScale:(float)slopeScale clamp:(float)clamp {
    _rastDesc.depth_bias_enable = (depthBias != 0.0f || slopeScale != 0.0f);
    _depthBias = depthBias;
    _depthBiasSlope = slopeScale;
    _depthBiasClamp = clamp;
    _rastDirty = YES;
}

- (void)setDepthClipMode:(MTLDepthClipMode)depthClipMode {
    _rastDesc.depth_clip_enable = (depthClipMode == MTLDepthClipModeClip);
    _rastDesc.depth_clamp_enable = (depthClipMode == MTLDepthClipModeClamp);
    _vpDesc.depth_clamp_enable = _rastDesc.depth_clamp_enable;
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
    if (!rec || !_traceHasRp) {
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

    uint32_t opIdx = m2a_cb_recorder_begin_draw(rec, _traceRpIdx, &dr);
    if (opIdx == UINT32_MAX) {
        return;
    }

#ifdef M2A_ENABLE_COMPILER
    if (M2A_TRACE_ENABLED() && _traceRpIdx == 0u && opIdx < 6u &&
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
        if ((_traceVsBufMask & (1u << s)) != 0u && _traceVsBufBOs[s]) {
            uint64_t off = _traceVsBufOffsets[s];
            uint32_t sz = (_traceVsBufSizes[s] > UINT32_MAX) ? UINT32_MAX : (uint32_t)_traceVsBufSizes[s];
            uint32_t stride = (_vbMask & (1u << s)) ? _vbStrides[s] : 0u;
            const void *ptr = m2a_bo_cpu_map(_traceVsBufBOs[s]);
            const void *slicePtr = (ptr && off <= _traceVsBufBOs[s]->logical_size)
                                       ? (const uint8_t *)ptr + off
                                       : NULL;
            uint32_t snapIdx = m2a_cb_recorder_add_buffer_snap(rec, _traceVsBufBOs[s], off,
                                                               slicePtr, sz, sz);
            m2a_cb_recorder_draw_bind_buf(rec, opIdx, M2A_TRACE_STAGE_VS, s, sz,
                                          stride, (uint32_t)off, snapIdx);
        }
        if ((_traceFsBufMask & (1u << s)) != 0u && _traceFsBufBOs[s]) {
            uint64_t off = _traceFsBufOffsets[s];
            uint32_t sz = (_traceFsBufSizes[s] > UINT32_MAX) ? UINT32_MAX : (uint32_t)_traceFsBufSizes[s];
            const void *ptr = m2a_bo_cpu_map(_traceFsBufBOs[s]);
            const void *slicePtr = (ptr && off <= _traceFsBufBOs[s]->logical_size)
                                       ? (const uint8_t *)ptr + off
                                       : NULL;
            uint32_t snapIdx = m2a_cb_recorder_add_buffer_snap(rec, _traceFsBufBOs[s], off,
                                                               slicePtr, sz, sz);
            m2a_cb_recorder_draw_bind_buf(rec, opIdx, M2A_TRACE_STAGE_FS, s, sz,
                                          0u, (uint32_t)off, snapIdx);
        }
    }

    for (uint32_t t = 0u; t < 32u; t++) {
        if (_traceVsTextures[t]) {
            M2ATexture *tx = _traceVsTextures[t];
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
            td.array_layers = (uint32_t)[tx arrayLength];
            td.pitch = (uint32_t)[tx bufferBytesPerRow];
            td.ubwc = ([tx hwLayout] && [tx hwLayout]->ubwc_enabled) ? 1u : 0u;
            uint32_t tidx = m2a_cb_recorder_add_texture(rec, tx, &td, NULL);
            m2a_cb_recorder_draw_bind_tex(rec, opIdx, M2A_TRACE_STAGE_VS, t, tidx);
        }
        if (_traceFsTextures[t]) {
            M2ATexture *tx = _traceFsTextures[t];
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
            td.array_layers = (uint32_t)[tx arrayLength];
            td.pitch = (uint32_t)[tx bufferBytesPerRow];
            td.ubwc = ([tx hwLayout] && [tx hwLayout]->ubwc_enabled) ? 1u : 0u;
            uint32_t tidx = m2a_cb_recorder_add_texture(rec, tx, &td, NULL);
            m2a_cb_recorder_draw_bind_tex(rec, opIdx, M2A_TRACE_STAGE_FS, t, tidx);
        }
    }

    for (uint32_t sp = 0u; sp < 16u; sp++) {
        if (_traceVsSamplers[sp]) {
            uint32_t sidx = m2a_cb_recorder_add_sampler(rec, [_traceVsSamplers[sp] hwSamplerDesc]);
            m2a_cb_recorder_draw_bind_samp(rec, opIdx, M2A_TRACE_STAGE_VS, sp, sidx);
        }
        if (_traceFsSamplers[sp]) {
            uint32_t sidx = m2a_cb_recorder_add_sampler(rec, [_traceFsSamplers[sp] hwSamplerDesc]);
            m2a_cb_recorder_draw_bind_samp(rec, opIdx, M2A_TRACE_STAGE_FS, sp, sidx);
        }
    }
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount
         instanceCount:(NSUInteger)instanceCount
          baseInstance:(NSUInteger)baseInstance {
    if (_ended || _encodingFailed || ![self _ensureHwEncoderStarted]) {
        return;
    }
    [self _flushPendingState];
    if (_encodingFailed) {
        return;
    }
    a7xx_render_bind_prim_type(_hwEnc, m2a_prim_type_from_mtl(primitiveType));
    if (M2A_TRACE_ENABLED() && _traceHasRp) {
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
    a7xx_render_draw(_hwEnc, (uint32_t)vertexCount, (uint32_t)instanceCount,
                     (uint32_t)vertexStart, (uint32_t)baseInstance);
    if (_hwEnc->encode_failed) {
        _encodingFailed = YES;
        return;
    }
    [_commandBuffer markHasGpuWork];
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

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
                instanceCount:(NSUInteger)instanceCount
                   baseVertex:(NSInteger)baseVertex
                 baseInstance:(NSUInteger)baseInstance {
    [self useResource:indexBuffer usage:1u stages:MTLRenderStageVertex];
    if (_ended || _encodingFailed || !indexBuffer || ![indexBuffer isKindOfClass:[M2ABuffer class]]) {
        return;
    }
    struct m2a_bo *ibo = [(M2ABuffer *)indexBuffer coreBO];
    if (!ibo || ![self _ensureHwEncoderStarted]) {
        return;
    }
    [self _flushPendingState];
    if (_encodingFailed) {
        return;
    }
    a7xx_render_bind_prim_type(_hwEnc, m2a_prim_type_from_mtl(primitiveType));
    enum a7xx_index_size isz = (indexType == MTLIndexTypeUInt32) ? A7XX_INDEX_32 : A7XX_INDEX_16;
    uint32_t elemBytes = (isz == A7XX_INDEX_32) ? 4u : 2u;
    uint32_t maxIdx = (ibo->logical_size > indexBufferOffset)
                          ? (uint32_t)((ibo->logical_size - indexBufferOffset) / elemBytes)
                          : 0u;
    a7xx_render_draw_indexed(_hwEnc, ibo, (uint64_t)indexBufferOffset, isz, maxIdx,
                             (uint32_t)indexCount, (uint32_t)instanceCount,
                             0u, (int32_t)baseVertex, (uint32_t)baseInstance);
    if (_hwEnc->encode_failed) {
        _encodingFailed = YES;
        return;
    }
    if (M2A_TRACE_ENABLED() && _traceHasRp) {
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
        _vbHasDynStride[index] = YES;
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
        struct m2a_bo *srcBO = [(M2ABuffer *)sourceBuffer coreBO];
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
            struct m2a_blit_op op;
            memset(&op, 0, sizeof(op));
            op.kind = A7XX_BLIT_COPY_TEX;
            op.chip = (st && st->core_dev) ? m2a_device_chip_info(st->core_dev) : NULL;
            op.src_bo = [srcTex coreBO];
            op.src_offset = (uint64_t)[srcTex bufferOffset];
            op.src_layout = [srcTex hwLayout];
            op.src_format = [srcTex hwPixelFormat];
            op.src_mip = (uint32_t)sourceLevel + (uint32_t)[srcTex parentRelativeLevel];
            op.src_layer = (uint32_t)sourceSlice + (uint32_t)[srcTex parentRelativeSlice];
            op.src_x = (uint32_t)sourceOrigin.x;
            op.src_y = (uint32_t)sourceOrigin.y;
            op.dst_bo = [dstTex coreBO];
            op.dst_offset = (uint64_t)[dstTex bufferOffset];
            op.dst_layout = [dstTex hwLayout];
            op.dst_format = [dstTex hwPixelFormat];
            op.dst_mip = (uint32_t)destinationLevel + (uint32_t)[dstTex parentRelativeLevel];
            op.dst_layer = (uint32_t)destinationSlice + (uint32_t)[dstTex parentRelativeSlice];
            op.dst_x = (uint32_t)destinationOrigin.x;
            op.dst_y = (uint32_t)destinationOrigin.y;
            op.width = (uint32_t)sourceSize.width;
            op.height = (uint32_t)sourceSize.height;
            op.flush_after = true;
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
        if ([srcBuf coreBO] && [dstTex coreBO]) {
            struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
            struct m2a_blit_op op;
            memset(&op, 0, sizeof(op));
            op.kind = A7XX_BLIT_COPY_BUF_TO_TEX;
            op.chip = (st && st->core_dev) ? m2a_device_chip_info(st->core_dev) : NULL;
            op.src_bo = [srcBuf coreBO];
            op.src_offset = (uint64_t)sourceOffset;
            op.src_format = [dstTex hwPixelFormat];
            op.src_pitch = (uint32_t)sourceBytesPerRow;
            op.dst_bo = [dstTex coreBO];
            op.dst_offset = (uint64_t)[dstTex bufferOffset];
            op.dst_layout = [dstTex hwLayout];
            op.dst_format = [dstTex hwPixelFormat];
            op.dst_mip = (uint32_t)destinationLevel + (uint32_t)[dstTex parentRelativeLevel];
            op.dst_layer = (uint32_t)destinationSlice + (uint32_t)[dstTex parentRelativeSlice];
            op.dst_x = (uint32_t)destinationOrigin.x;
            op.dst_y = (uint32_t)destinationOrigin.y;
            op.width = (uint32_t)sourceSize.width;
            op.height = (uint32_t)sourceSize.height;
            op.flush_after = true;
            a7xx_hw_emit_blit([_commandBuffer coreCmdBuf], &op);
            [_commandBuffer markHasGpuWork];
            uint32_t tm = [dstTex hwLayout] ? (uint32_t)[dstTex hwLayout]->tile_mode : 0u;
            uint32_t unalign = ((sourceOffset & 63u) != 0u || (sourceBytesPerRow & 63u) != 0u) ? 1u : 0u;
            char wbKey[64];
            snprintf(wbKey, sizeof(wbKey), "b2t:%u:%u:%u",
                     (unsigned)[dstTex hwPixelFormat], tm, unalign);
            char wbLine[192];
            snprintf(wbLine, sizeof(wbLine),
                     "M2A_WB pid=%d op=b2t fmt=%u sz=%ux%u p=%u off=%u tm=%u",
                     (int)getpid(), (unsigned)[dstTex hwPixelFormat],
                     (unsigned)sourceSize.width, (unsigned)sourceSize.height,
                     (unsigned)sourceBytesPerRow, (unsigned)(sourceOffset & 63u), tm);
            m2a_plugin_diag_note(_device, "WB", "b2t", wbKey, wbLine);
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
            op.src_bo = [srcTex coreBO];
            op.src_offset = (uint64_t)[srcTex bufferOffset];
            op.src_layout = [srcTex hwLayout];
            op.src_format = [srcTex hwPixelFormat];
            op.src_mip = (uint32_t)sourceLevel + (uint32_t)[srcTex parentRelativeLevel];
            op.src_layer = (uint32_t)sourceSlice + (uint32_t)[srcTex parentRelativeSlice];
            op.src_x = (uint32_t)sourceOrigin.x;
            op.src_y = (uint32_t)sourceOrigin.y;
            op.dst_bo = [dstBuf coreBO];
            op.dst_offset = (uint64_t)destinationOffset;
            op.dst_format = [srcTex hwPixelFormat];
            op.dst_pitch = (uint32_t)destinationBytesPerRow;
            op.width = (uint32_t)sourceSize.width;
            op.height = (uint32_t)sourceSize.height;
            op.flush_after = true;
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
    struct m2a_bo *bo = [tex coreBO];
    const struct a7xx_tex_layout *layout = [tex hwLayout];
    NSUInteger mips = [tex mipmapLevelCount];
    if (!bo || !layout || mips <= 1u) {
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
