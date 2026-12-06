#ifndef M2A_PLUGIN_H
#define M2A_PLUGIN_H

#include <pthread.h>
#include <stdatomic.h>

#include "m2a/m2a.h"
#include "m2a/m2a_cb_trace.h"
#include "m2a/m2a_ios_abi.h"
#ifdef M2A_ENABLE_COMPILER
#include "m2a/m2a_compiler.h"
#endif
#include "hw/a7xx/a7xx_bindless.h"
#include "hw/a7xx/a7xx_blit.h"
#include "hw/a7xx/a7xx_pipeline.h"
#include "hw/a7xx/a7xx_render.h"
#include "hw/a7xx/a7xx_texture.h"
#include "m2a_metal_shims.h"

#define M2A_PLUGIN_ENV_FORCE_DISABLE "M2A_PLUGIN_FORCE_DISABLE"
#define M2A_PLUGIN_SET_STAGE_BUF     0u
#define M2A_PLUGIN_SET_STAGE_TEX     1u
#define M2A_PLUGIN_SET_STAGE_SAMP    2u
#define M2A_PLUGIN_SET_HEAP_TEX      3u
#define M2A_PLUGIN_SET_HEAP_SAMP     4u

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
    uint32_t              null_tex_const[16];
    uint32_t              default_samp_const[4];
    BOOL                  has_null_tex_const;
    BOOL                  has_default_samp_const;
    BOOL                  init_hw_emitted;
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
    uint64_t              surface_cache_bytes;
    uint64_t              surface_cache_tick;
    atomic_uint_fast32_t  surface_trim_counter;
    atomic_uint_fast64_t  surface_cache_hits;
    atomic_uint_fast64_t  surface_cache_misses;
#ifdef M2A_ENABLE_COMPILER
    struct m2a_compiler_ctx *compiler_ctx;
    struct m2a_hw_limits     hw_limits;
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
};
void m2a_plugin_diag_hit(id<MTLDevice> dev, uint32_t bit, const char *tag, uint64_t a, uint64_t b);
void m2a_plugin_diag_compile_fail(id<MTLDevice> dev, const char *fn_name, int64_t code, uint64_t lib_bytes);
void m2a_plugin_diag_note(id<MTLDevice> dev, const char *kind, const char *key_a,
                          const char *key_b, const char *line);
#ifdef M2A_ENABLE_COMPILER
void m2a_plugin_pack_inline_sampler(const struct m2a_inline_sampler *is, uint32_t outDwords4[4]);
#endif
BOOL m2a_plugin_ensure_null_tex(struct m2a_plugin_device_state *st, struct m2a_bo **outBo,
                                uint32_t outDwords16[16]);
void m2a_plugin_ensure_default_samp(struct m2a_plugin_device_state *st, uint32_t outDwords4[4]);
bool m2a_plugin_copy_mirror_range(struct m2a_bo *bo, const void *extPtr, uint64_t totalLen,
                                  uint64_t offset, uint64_t bytes);
void m2a_plugin_register_mirrored_buffer(id<MTLDevice> dev, M2ABuffer *buf,
                                         void *extPtr, struct m2a_bo *bo, uint64_t bytes);
void m2a_plugin_unregister_mirrored_buffer(id<MTLDevice> dev, M2ABuffer *buf);
void m2a_plugin_sync_mirrored_buffers(id<MTLDevice> dev);
void m2a_plugin_maybe_log_perf(id<MTLDevice> dev);
BOOL m2a_plugin_single_sample_enabled(void);
m2a_status_t m2a_plugin_import_iosurface_cached(id<MTLDevice> dev, IOSurfaceRef surf,
                                                BOOL needsWrite, struct m2a_bo **outBO);
void m2a_plugin_trim_iosurface_cache(id<MTLDevice> dev, bool dropAll);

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
    uint64_t                  _generation;
    uint64_t                  _allocatedSize;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLResidencySetDescriptor *)descriptor
                         error:(NSError **)error;
- (struct m2a_residency_set *)coreResidencySet;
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
    struct m2a_queue *_coreQueue;
    dispatch_queue_t  _completionQueue;
    NSMutableArray   *_residencySets;
    NSUInteger        _fgPriority;
    NSUInteger        _bgPriority;
    NSUInteger        _maxCommandBufferCount;
    BOOL              _profilingEnabled;
    BOOL              _skipRender;
    BOOL              _executionEnabled;
    int               _backgroundTrackingPID;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device
                   maxBuffers:(NSUInteger)maxCommandBufferCount;
- (struct m2a_queue *)coreQueue;
- (dispatch_queue_t)completionQueue;
- (void)setCompletionQueue:(dispatch_queue_t)queue;
- (dispatch_queue_t)copyRetainedCompletionQueue;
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
@private
    M2ACommandQueue     *_queue;
    struct m2a_cmdbuf   *_coreCmdBuf;
    BOOL                 _retainedReferences;
    MTLCommandBufferStatus _status;
    MTLCommandBufferErrorOption _errorOptions;
    NSError             *_error;
    NSMutableDictionary *_userDictionary;
    NSMutableArray      *_scheduledHandlers;
    NSMutableArray      *_completedHandlers;
    NSMutableArray      *_retainedObjects;
    uintptr_t            _retainedCache[64];
    NSMutableArray      *_pendingSharedWaits;
    dispatch_group_t     _completionGroup;
    NSUInteger           _protectionOptions;
    double               _kernelStartTime;
    double               _kernelEndTime;
    double               _gpuStartTime;
    double               _gpuEndTime;
    BOOL                 _committed;
    BOOL                 _hasGpuWork;
    BOOL                 _scheduledDelivered;
    BOOL                 _schedRunning;
    pthread_t            _schedThread;
    pthread_mutex_t      _schedLock;
    pthread_cond_t       _schedCond;
    pthread_mutex_t      _retainLock;
    struct m2a_cb_recorder *_traceRec;
}
- (instancetype)initWithQueue:(M2ACommandQueue *)queue retainedReferences:(BOOL)retained;
- (struct m2a_cmdbuf *)coreCmdBuf;
- (struct m2a_cb_recorder *)traceRecorder;
- (void)markHasGpuWork;
- (void)retainResourceForLifetime:(id)resource;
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

@interface M2ARenderCommandEncoder : M2ABaseEncoder <MTLRenderCommandEncoder> {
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
    struct a7xx_depth_stencil_cso _defaultDsCSO;
    struct a7xx_blend_cso        _defaultBlendCSO;
    struct a7xx_vertex_input_cso _defaultViCSO;
    struct m2a_bo               *_vsBufBOs[31];
    uint64_t                     _vsBufOffsets[31];
    uint64_t                     _vsBufSizes[31];
    uint32_t                     _vsBufMask;
    struct m2a_bo               *_fsBufBOs[31];
    uint64_t                     _fsBufOffsets[31];
    uint64_t                     _fsBufSizes[31];
    uint32_t                     _fsBufMask;
    BOOL                         _stageBufDirty;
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
    BOOL                         _vbHasDynStride[31];
    uint32_t                     _vbMask;
    BOOL                         _vbDirty;
    int8_t                       _colorSlotMap[M2A_A7XX_MAX_MRTS];
    M2ATexture                  *_colorResolveTextures[M2A_A7XX_MAX_MRTS];
    uint32_t                     _colorResolveLevels[M2A_A7XX_MAX_MRTS];
    uint32_t                     _colorResolveSlices[M2A_A7XX_MAX_MRTS];
    M2ATexture                  *_colorSrcTextures[M2A_A7XX_MAX_MRTS];
    uint32_t                     _colorSrcLevels[M2A_A7XX_MAX_MRTS];
    uint32_t                     _colorSrcSlices[M2A_A7XX_MAX_MRTS];
    uint32_t                     _singleSampleResolveMask;
    BOOL                         _nullTexAttached;
    enum a7xx_store_op           _depthStoreOp;
    enum a7xx_store_op           _stencilStoreOp;
    BOOL                         _hasDepthAttachment;
    BOOL                         _hasStencilAttachment;
    BOOL                         _heapsBound;
    BOOL                         _encodingFailed;
    uint32_t                     _stencilRefFront;
    uint32_t                     _stencilRefBack;
    float                        _blendColor[4];
    BOOL                         _blendColorSet;
    BOOL                         _stencilRefSet;
    float                        _depthBias;
    float                        _depthBiasSlope;
    float                        _depthBiasClamp;
    uint32_t                     _traceRpIdx;
    BOOL                         _traceHasRp;
    uint32_t                     _traceColorMips[M2A_A7XX_MAX_MRTS];
    uint8_t                      _traceColorUbwc[M2A_A7XX_MAX_MRTS];
    BOOL                         _traceDsUbwc;
    struct m2a_bo               *_traceVsBufBOs[31];
    uint64_t                     _traceVsBufOffsets[31];
    uint64_t                     _traceVsBufSizes[31];
    uint32_t                     _traceVsBufMask;
    struct m2a_bo               *_traceFsBufBOs[31];
    uint64_t                     _traceFsBufOffsets[31];
    uint64_t                     _traceFsBufSizes[31];
    uint32_t                     _traceFsBufMask;
    M2ATexture                  *_traceVsTextures[32];
    M2ATexture                  *_traceFsTextures[32];
    M2ASamplerState             *_traceVsSamplers[16];
    M2ASamplerState             *_traceFsSamplers[16];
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
- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index;
- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index;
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
@private
    struct m2a_bo     *_bo;
    void              *_externalPtr;
    void             (^_deallocator)(void *pointer, NSUInteger length);
    NSUInteger         _length;
    MTLResourceOptions _options;
    id<MTLHeap>        _parentHeap;
    NSUInteger         _heapOffset;
    BOOL               _mirrored;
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
- (void)syncMirroredContents;
- (void)syncMirroredRange:(NSRange)range;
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
@private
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
@private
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
    BOOL       _vsUsesTex;
    BOOL       _fsUsesTex;
    BOOL       _vsUsesSamp;
    BOOL       _fsUsesSamp;
    uint32_t   _vsNumTex;
    uint32_t   _fsNumTex;
    uint32_t   _vsNumImages;
    uint32_t   _fsNumImages;
    int32_t    _vsNullTexIdx;
    int32_t    _fsNullTexIdx;
#ifdef M2A_ENABLE_COMPILER
    uint32_t   _vsInlineSampCount;
    struct m2a_inline_sampler _vsInlineSamps[M2A_MAX_INLINE_SAMPLERS];
    uint32_t   _fsInlineSampCount;
    struct m2a_inline_sampler _fsInlineSamps[M2A_MAX_INLINE_SAMPLERS];
#endif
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
@private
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

#endif /* M2A_PLUGIN_H */
