#ifndef M2A_METAL_SHIMS_H
#define M2A_METAL_SHIMS_H

#ifdef __APPLE__

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#import <TargetConditionals.h>
#import <dispatch/dispatch.h>
#import <objc/message.h>
#import <objc/runtime.h>

#else /* !__APPLE__: Minimal Objective-C / Metal 3 declarations for Linux host syntax checking */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef YES
#define YES ((BOOL)1)
#endif
#ifndef NO
#define NO ((BOOL)0)
#endif
#ifndef nil
#define nil ((id)0)
#endif
#ifndef Nil
#define Nil ((Class)0)
#endif

typedef signed char BOOL;
typedef unsigned long NSUInteger;
typedef long NSInteger;
typedef double NSTimeInterval;
typedef struct _NSZone NSZone;
typedef struct __IOSurface *IOSurfaceRef;
typedef uint32_t IOSurfaceID;
typedef struct dispatch_queue_s *dispatch_queue_t;
typedef struct dispatch_group_s *dispatch_group_t;
typedef struct dispatch_queue_attr_s *dispatch_queue_attr_t;
typedef void (*dispatch_function_t)(void *);
#define DISPATCH_QUEUE_SERIAL NULL
#define DISPATCH_TIME_FOREVER (~0ULL)

typedef struct objc_class *Class;
typedef struct objc_selector *SEL;
typedef id (*IMP)(id, SEL, ...);
typedef struct objc_method *Method;
typedef struct objc_ivar *Ivar;
@class Protocol;
struct objc_super {
    id receiver;
    Class super_class;
};

Class object_getClass(id obj);
Class class_getSuperclass(Class cls);
id objc_msgSendSuper(struct objc_super *super, SEL op, ...);

Class objc_getClass(const char *name);
Protocol *objc_getProtocol(const char *name);
Class objc_allocateClassPair(Class superclass, const char *name, size_t extraBytes);
void objc_registerClassPair(Class cls);
BOOL class_addMethod(Class cls, SEL name, IMP imp, const char *types);
BOOL class_addProtocol(Class cls, Protocol *protocol);
Method *class_copyMethodList(Class cls, unsigned int *outCount);
Ivar *class_copyIvarList(Class cls, unsigned int *outCount);
Method class_getInstanceMethod(Class cls, SEL name);
size_t class_getInstanceSize(Class cls);
SEL method_getName(Method m);
IMP method_getImplementation(Method m);
const char *method_getTypeEncoding(Method m);
const char *ivar_getName(Ivar v);
ptrdiff_t ivar_getOffset(Ivar v);
const char *ivar_getTypeEncoding(Ivar v);

dispatch_queue_t dispatch_queue_create(const char *label, dispatch_queue_attr_t attr);
void dispatch_async_f(dispatch_queue_t queue, void *context, dispatch_function_t work);
void dispatch_async(dispatch_queue_t queue, void (^block)(void));
dispatch_group_t dispatch_group_create(void);
void dispatch_group_enter(dispatch_group_t group);
void dispatch_group_leave(dispatch_group_t group);
long dispatch_group_wait(dispatch_group_t group, uint64_t timeout);
void dispatch_release(void *object);
void dispatch_retain(void *object);

uint32_t IOSurfaceGetID(IOSurfaceRef buffer);
uint32_t IOSurfaceGetSeed(IOSurfaceRef buffer);
size_t IOSurfaceGetAllocSize(IOSurfaceRef buffer);
size_t IOSurfaceGetWidth(IOSurfaceRef buffer);
size_t IOSurfaceGetHeight(IOSurfaceRef buffer);
size_t IOSurfaceGetWidthOfPlane(IOSurfaceRef buffer, size_t planeIndex);
size_t IOSurfaceGetHeightOfPlane(IOSurfaceRef buffer, size_t planeIndex);
size_t IOSurfaceGetPlaneCount(IOSurfaceRef buffer);
uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef buffer);
size_t IOSurfaceGetBytesPerRowOfPlane(IOSurfaceRef buffer, size_t planeIndex);
void *IOSurfaceGetBaseAddress(IOSurfaceRef buffer);
void *IOSurfaceGetBaseAddressOfPlane(IOSurfaceRef buffer, size_t planeIndex);
int32_t IOSurfaceLock(IOSurfaceRef buffer, uint32_t options, uint32_t *seed);
int32_t IOSurfaceUnlock(IOSurfaceRef buffer, uint32_t options, uint32_t *seed);
#define kIOSurfaceLockReadOnly 0x00000001u
typedef const void *CFTypeRef;
typedef long CFIndex;
const void *CFRetain(const void *cf);
void CFRelease(const void *cf);
CFIndex CFGetRetainCount(CFTypeRef cf);

@protocol NSObject
- (BOOL)isEqual:(id)object;
- (Class)class;
- (id)self;
- (BOOL)isKindOfClass:(Class)aClass;
- (BOOL)conformsToProtocol:(Protocol *)aProtocol;
- (BOOL)respondsToSelector:(SEL)aSelector;
- (instancetype)retain;
- (oneway void)release;
- (instancetype)autorelease;
- (NSUInteger)retainCount;
- (NSUInteger)hash;
- (Class)superclass;
- (id)description;
@end

@interface NSObject <NSObject>
+ (void)load;
+ (instancetype)alloc;
- (instancetype)init;
- (void)dealloc;
- (id)copy;
- (id)methodSignatureForSelector:(SEL)aSelector;
- (void)forwardInvocation:(id)anInvocation;
@end

@interface NSString : NSObject
+ (instancetype)stringWithUTF8String:(const char *)nullTerminatedCString;
+ (instancetype)stringWithFormat:(NSString *)format, ...;
- (const char *)UTF8String;
- (NSUInteger)length;
- (BOOL)isEqualToString:(NSString *)aString;
@end

@interface NSData : NSObject
+ (instancetype)dataWithBytes:(const void *)bytes length:(NSUInteger)length;
+ (instancetype)dataWithContentsOfURL:(id)url options:(NSUInteger)readOptionsMask error:(id *)errorPtr;
+ (instancetype)dataWithContentsOfFile:(NSString *)path options:(NSUInteger)readOptionsMask error:(id *)errorPtr;
- (const void *)bytes;
- (NSUInteger)length;
@end

@interface NSURL : NSObject
+ (instancetype)fileURLWithPath:(NSString *)path;
- (NSString *)path;
- (NSString *)absoluteString;
@end

@interface NSBundle : NSObject
+ (instancetype)mainBundle;
- (NSURL *)URLForResource:(NSString *)name withExtension:(NSString *)ext;
- (NSString *)pathForResource:(NSString *)name ofType:(NSString *)ext;
@end

@interface NSError : NSObject
+ (instancetype)errorWithDomain:(NSString *)domain code:(NSInteger)code userInfo:(id)dict;
@end

@interface NSArray : NSObject
+ (instancetype)array;
+ (instancetype)arrayWithObjects:(const id *)objects count:(NSUInteger)cnt;
- (NSUInteger)count;
- (id)objectAtIndex:(NSUInteger)index;
@end

@interface NSMutableArray : NSArray
- (void)addObject:(id)anObject;
- (void)removeObject:(id)anObject;
- (void)removeAllObjects;
@end

@interface NSDictionary : NSObject
- (NSUInteger)count;
- (id)objectForKey:(id)aKey;
@end

@interface NSMutableDictionary : NSDictionary
+ (instancetype)dictionary;
- (id)objectForKey:(id)aKey;
- (void)setObject:(id)anObject forKey:(id)aKey;
@end

@interface NSProcessInfo : NSObject
+ (NSProcessInfo *)processInfo;
- (unsigned long long)physicalMemory;
@end

@interface NSMethodSignature : NSObject
+ (NSMethodSignature *)signatureWithObjCTypes:(const char *)types;
- (NSUInteger)methodReturnLength;
@end

@interface NSInvocation : NSObject
- (NSMethodSignature *)methodSignature;
- (void)setReturnValue:(void *)retLoc;
@end

typedef struct _NSRange {
    NSUInteger location;
    NSUInteger length;
} NSRange;

typedef struct {
    NSUInteger width;
    NSUInteger height;
    NSUInteger depth;
} MTLSize;

typedef struct {
    NSUInteger x;
    NSUInteger y;
    NSUInteger z;
} MTLOrigin;

typedef struct {
    MTLOrigin origin;
    MTLSize size;
} MTLRegion;

typedef struct {
    double red;
    double green;
    double blue;
    double alpha;
} MTLClearColor;

typedef struct {
    double originX;
    double originY;
    double width;
    double height;
    double znear;
    double zfar;
} MTLViewport;

typedef struct {
    NSUInteger x;
    NSUInteger y;
    NSUInteger width;
    NSUInteger height;
} MTLScissorRect;

typedef struct {
    uint64_t _impl;
} MTLResourceID;

typedef struct {
    NSUInteger size;
    NSUInteger align;
} MTLSizeAndAlign;

typedef struct {
    uint8_t red;
    uint8_t green;
    uint8_t blue;
    uint8_t alpha;
} MTLTextureSwizzleChannels;

typedef NSUInteger MTLPixelFormat;
typedef NSUInteger MTLTextureType;
typedef NSUInteger MTLTextureUsage;
typedef NSUInteger MTLStorageMode;
typedef NSUInteger MTLCPUCacheMode;
typedef NSUInteger MTLHazardTrackingMode;
typedef NSUInteger MTLResourceOptions;
typedef NSUInteger MTLPurgeableState;
typedef NSUInteger MTLCommandBufferStatus;
typedef NSUInteger MTLDispatchType;
typedef NSUInteger MTLPrimitiveType;
typedef NSUInteger MTLIndexType;
typedef NSUInteger MTLCullMode;
typedef NSUInteger MTLWinding;
typedef NSUInteger MTLTriangleFillMode;
typedef NSUInteger MTLDepthClipMode;
typedef NSUInteger MTLRenderStages;
typedef NSUInteger MTLPipelineOption;
typedef NSUInteger MTLReadWriteTextureTier;
typedef NSUInteger MTLArgumentBuffersTier;
typedef NSInteger  MTLGPUFamily;
typedef NSUInteger MTLFeatureSet;
typedef NSUInteger MTLFunctionType;
typedef NSUInteger MTLLibraryType;
typedef NSUInteger MTLHeapType;
typedef NSUInteger MTLResourceUsage;
typedef NSUInteger MTLBarrierScope;
typedef NSUInteger MTLVisibilityResultMode;
typedef NSUInteger MTLTextureCompressionType;
typedef NSUInteger MTLCounterSamplingPoint;
typedef NSUInteger MTLFunctionOptions;
typedef NSUInteger MTLCommandBufferErrorOption;
typedef NSUInteger MTLStages;
typedef NSUInteger MTLStoreAction;
typedef NSUInteger MTLStoreActionOptions;
typedef NSUInteger MTLBlitOption;
typedef NSInteger  MTLBufferSparseTier;
typedef NSInteger  MTLTextureSparseTier;
typedef NSInteger  MTLForwardProgressUsage;
typedef NSInteger  MTLShaderValidation;
typedef NSInteger  MTLTensorPlaneType;
typedef NSUInteger MTLVertexFormat;
typedef NSUInteger MTLVertexStepFunction;
typedef NSUInteger MTLDataType;
typedef NSUInteger MTLBlendFactor;
typedef NSUInteger MTLBlendOperation;
typedef NSUInteger MTLColorWriteMask;
typedef NSUInteger MTLStencilOperation;
typedef NSUInteger MTLSamplerBorderColor;
typedef int        kern_return_t;
typedef unsigned int task_id_token_t;
typedef id         MTLAutoreleasedArgument;

typedef struct {
    uint32_t viewportArrayIndexOffset;
    uint32_t renderTargetArrayIndexOffset;
} MTLVertexAmplificationViewMapping;

enum {
    MTLCommandBufferErrorOptionNone = 0,
    MTLBufferSparseTierNone         = 0,
    MTLTextureSparseTierNone        = 0,
    MTLForwardProgressUsageAutomatic = 0,
    MTLShaderValidationDefault      = 0,
    MTLRenderStageVertex            = 1 << 0,
    MTLRenderStageFragment          = 1 << 1,
};

enum {
    MTLGPUFamilyApple1  = 1001,
    MTLGPUFamilyApple2  = 1002,
    MTLGPUFamilyApple3  = 1003,
    MTLGPUFamilyCommon1 = 3001,
    MTLGPUFamilyCommon2 = 3002,
    MTLGPUFamilyCommon3 = 3003,
};

enum {
    MTLCommandBufferStatusNotEnqueued = 0,
    MTLCommandBufferStatusEnqueued    = 1,
    MTLCommandBufferStatusCommitted   = 2,
    MTLCommandBufferStatusScheduled   = 3,
    MTLCommandBufferStatusCompleted   = 4,
    MTLCommandBufferStatusError       = 5,
};

enum {
    MTLStorageModeShared     = 0,
    MTLStorageModeManaged    = 1,
    MTLStorageModePrivate    = 2,
    MTLStorageModeMemoryless = 3,
};

enum {
    MTLResourceStorageModeShift     = 4,
    MTLResourceStorageModeMask      = 0xf << 4,
    MTLResourceCPUCacheModeShift    = 0,
    MTLResourceCPUCacheModeMask     = 0xf,
    MTLResourceHazardTrackingModeShift = 8,
    MTLResourceHazardTrackingModeMask  = 0x3 << 8,
};

enum {
    MTLReadWriteTextureTier2 = 2,
    MTLArgumentBuffersTier2  = 2,
    MTLHeapTypeAutomatic     = 0,
    MTLHeapTypePlacement     = 1,
    MTLTextureType1D         = 0,
    MTLTextureType1DArray    = 1,
    MTLTextureType2D         = 2,
    MTLTextureType2DArray    = 3,
    MTLTextureType2DMultisample = 4,
    MTLTextureTypeCube       = 5,
    MTLTextureTypeCubeArray  = 6,
    MTLTextureType3D         = 7,
    MTLTextureType2DMultisampleArray = 8,
    MTLPixelFormatInvalid    = 0,
    MTLPixelFormatA8Unorm    = 1,
    MTLPixelFormatR8Unorm    = 10,
    MTLPixelFormatR8Snorm    = 12,
    MTLPixelFormatR8Uint     = 13,
    MTLPixelFormatR8Sint     = 14,
    MTLPixelFormatR16Unorm   = 20,
    MTLPixelFormatR16Snorm   = 22,
    MTLPixelFormatR16Uint    = 23,
    MTLPixelFormatR16Sint    = 24,
    MTLPixelFormatR16Float   = 25,
    MTLPixelFormatRG8Unorm   = 30,
    MTLPixelFormatRG8Snorm   = 32,
    MTLPixelFormatRG8Uint    = 33,
    MTLPixelFormatRG8Sint    = 34,
    MTLPixelFormatBGR5A1Unorm = 43,
    MTLPixelFormatR32Uint    = 53,
    MTLPixelFormatR32Sint    = 54,
    MTLPixelFormatR32Float   = 55,
    MTLPixelFormatRG16Unorm  = 60,
    MTLPixelFormatRG16Snorm  = 62,
    MTLPixelFormatRG16Uint   = 63,
    MTLPixelFormatRG16Sint   = 64,
    MTLPixelFormatRG16Float  = 65,
    MTLPixelFormatRGBA8Unorm = 70,
    MTLPixelFormatRGBA8Unorm_sRGB = 71,
    MTLPixelFormatRGBA8Snorm = 72,
    MTLPixelFormatRGBA8Uint  = 73,
    MTLPixelFormatRGBA8Sint  = 74,
    MTLPixelFormatBGRA8Unorm = 80,
    MTLPixelFormatBGRA8Unorm_sRGB = 81,
    MTLPixelFormatRGB10A2Unorm = 90,
    MTLPixelFormatBGR10A2Unorm = 94,
    MTLPixelFormatRG32Uint   = 103,
    MTLPixelFormatRG32Sint   = 104,
    MTLPixelFormatRG32Float  = 105,
    MTLPixelFormatRGBA16Unorm = 110,
    MTLPixelFormatRGBA16Snorm = 112,
    MTLPixelFormatRGBA16Uint  = 113,
    MTLPixelFormatRGBA16Sint  = 114,
    MTLPixelFormatRGBA16Float = 115,
    MTLPixelFormatRGBA32Uint = 123,
    MTLPixelFormatRGBA32Sint = 124,
    MTLPixelFormatRGBA32Float = 125,
    MTLPixelFormatDepth16Unorm = 250,
    MTLPixelFormatDepth32Float = 252,
    MTLPixelFormatStencil8   = 253,
    MTLPixelFormatDepth24Unorm_Stencil8 = 255,
    MTLTextureUsageUnknown   = 0,
    MTLTextureUsageShaderRead = 1,
    MTLTextureUsageShaderWrite = 2,
    MTLTextureUsageRenderTarget = 4,
    MTLTextureUsagePixelFormatView = 16,
    MTLTextureCompressionTypeLossless = 0,
    MTLFunctionTypeVertex    = 1,
    MTLFunctionTypeFragment  = 2,
    MTLFunctionTypeKernel    = 3,
    MTLFunctionTypeVisible   = 5,
    MTLLibraryTypeExecutable = 0,
    MTLPurgeableStateKeepCurrent = 1,
    MTLPurgeableStateNonVolatile = 2,
    MTLDispatchTypeSerial    = 0,
    MTLPrimitiveTypePoint    = 0,
    MTLPrimitiveTypeLine     = 1,
    MTLPrimitiveTypeLineStrip = 2,
    MTLPrimitiveTypeTriangle = 3,
    MTLPrimitiveTypeTriangleStrip = 4,
    MTLIndexTypeUInt16       = 0,
    MTLIndexTypeUInt32       = 1,
    MTLCullModeNone          = 0,
    MTLCullModeFront         = 1,
    MTLCullModeBack          = 2,
    MTLWindingClockwise      = 0,
    MTLWindingCounterClockwise = 1,
    MTLTriangleFillModeFill  = 0,
    MTLTriangleFillModeLines = 1,
    MTLDepthClipModeClip     = 0,
    MTLDepthClipModeClamp    = 1,
    MTLCompareFunctionNever  = 0,
    MTLCompareFunctionLess   = 1,
    MTLCompareFunctionEqual  = 2,
    MTLCompareFunctionLessEqual = 3,
    MTLCompareFunctionGreater = 4,
    MTLCompareFunctionNotEqual = 5,
    MTLCompareFunctionGreaterEqual = 6,
    MTLCompareFunctionAlways = 7,
    MTLLoadActionDontCare    = 0,
    MTLLoadActionLoad        = 1,
    MTLLoadActionClear       = 2,
    MTLStoreActionDontCare   = 0,
    MTLStoreActionStore      = 1,
    MTLStoreActionMultisampleResolve = 2,
    MTLStoreActionStoreAndMultisampleResolve = 3,
    MTLStoreActionUnknown    = 4,
};

#ifndef NSUIntegerMax
#define NSUIntegerMax (~(NSUInteger)0)
#endif
static const NSUInteger MTLBufferLayoutStrideDynamic = NSUIntegerMax;

enum {
    MTLVertexFormatInvalid              = 0,
    MTLVertexFormatUChar2               = 1,
    MTLVertexFormatUChar3               = 2,
    MTLVertexFormatUChar4               = 3,
    MTLVertexFormatChar2                = 4,
    MTLVertexFormatChar3                = 5,
    MTLVertexFormatChar4                = 6,
    MTLVertexFormatUChar2Normalized     = 7,
    MTLVertexFormatUChar3Normalized     = 8,
    MTLVertexFormatUChar4Normalized     = 9,
    MTLVertexFormatChar2Normalized      = 10,
    MTLVertexFormatChar3Normalized      = 11,
    MTLVertexFormatChar4Normalized      = 12,
    MTLVertexFormatUShort2              = 13,
    MTLVertexFormatUShort3              = 14,
    MTLVertexFormatUShort4              = 15,
    MTLVertexFormatShort2               = 16,
    MTLVertexFormatShort3               = 17,
    MTLVertexFormatShort4               = 18,
    MTLVertexFormatUShort2Normalized    = 19,
    MTLVertexFormatUShort3Normalized    = 20,
    MTLVertexFormatUShort4Normalized    = 21,
    MTLVertexFormatShort2Normalized     = 22,
    MTLVertexFormatShort3Normalized     = 23,
    MTLVertexFormatShort4Normalized     = 24,
    MTLVertexFormatHalf2                = 25,
    MTLVertexFormatHalf3                = 26,
    MTLVertexFormatHalf4                = 27,
    MTLVertexFormatFloat                = 28,
    MTLVertexFormatFloat2               = 29,
    MTLVertexFormatFloat3               = 30,
    MTLVertexFormatFloat4               = 31,
    MTLVertexFormatInt                  = 32,
    MTLVertexFormatInt2                 = 33,
    MTLVertexFormatInt3                 = 34,
    MTLVertexFormatInt4                 = 35,
    MTLVertexFormatUInt                 = 36,
    MTLVertexFormatUInt2                = 37,
    MTLVertexFormatUInt3                = 38,
    MTLVertexFormatUInt4                = 39,
    MTLVertexFormatInt1010102Normalized  = 40,
    MTLVertexFormatUInt1010102Normalized = 41,
    MTLVertexFormatUChar4Normalized_BGRA = 42,
    MTLVertexFormatUChar                 = 45,
    MTLVertexFormatChar                  = 46,
    MTLVertexFormatUCharNormalized       = 47,
    MTLVertexFormatCharNormalized        = 48,
    MTLVertexFormatUShort                = 49,
    MTLVertexFormatShort                 = 50,
    MTLVertexFormatUShortNormalized      = 51,
    MTLVertexFormatShortNormalized       = 52,
    MTLVertexFormatHalf                  = 53,
};

enum {
    MTLVertexStepFunctionConstant    = 0,
    MTLVertexStepFunctionPerVertex   = 1,
    MTLVertexStepFunctionPerInstance = 2,
};

enum {
    MTLDataTypeNone    = 0,
    MTLDataTypeStruct  = 1,
    MTLDataTypeArray   = 2,
    MTLDataTypeFloat   = 3,
    MTLDataTypeFloat2  = 4,
    MTLDataTypeFloat3  = 5,
    MTLDataTypeFloat4  = 6,
    MTLDataTypeHalf    = 16,
    MTLDataTypeHalf2   = 17,
    MTLDataTypeHalf3   = 18,
    MTLDataTypeHalf4   = 19,
    MTLDataTypeInt     = 29,
    MTLDataTypeInt2    = 30,
    MTLDataTypeInt3    = 31,
    MTLDataTypeInt4    = 32,
    MTLDataTypeUInt    = 33,
    MTLDataTypeUInt2   = 34,
    MTLDataTypeUInt3   = 35,
    MTLDataTypeUInt4   = 36,
    MTLDataTypeShort   = 37,
    MTLDataTypeShort2  = 38,
    MTLDataTypeShort3  = 39,
    MTLDataTypeShort4  = 40,
    MTLDataTypeUShort  = 41,
    MTLDataTypeUShort2 = 42,
    MTLVertexFormatSentinelUnused = 0,
    MTLDataTypeUShort3 = 43,
    MTLDataTypeUShort4 = 44,
    MTLDataTypeChar    = 45,
    MTLDataTypeChar2   = 46,
    MTLDataTypeChar3   = 47,
    MTLDataTypeChar4   = 48,
    MTLDataTypeUChar   = 49,
    MTLDataTypeUChar2  = 50,
    MTLDataTypeUChar3  = 51,
    MTLDataTypeUChar4  = 52,
    MTLDataTypeBool    = 53,
    MTLDataTypeBool2   = 54,
    MTLDataTypeBool3   = 55,
    MTLDataTypeBool4   = 56,
    MTLDataTypeTexture = 58,
    MTLDataTypeSampler = 59,
    MTLDataTypePointer = 60,
};

enum {
    MTLBlendFactorZero                     = 0,
    MTLBlendFactorOne                      = 1,
    MTLBlendFactorSourceColor              = 2,
    MTLBlendFactorOneMinusSourceColor      = 3,
    MTLBlendFactorSourceAlpha              = 4,
    MTLBlendFactorOneMinusSourceAlpha      = 5,
    MTLBlendFactorDestinationColor         = 6,
    MTLBlendFactorOneMinusDestinationColor = 7,
    MTLBlendFactorDestinationAlpha         = 8,
    MTLBlendFactorOneMinusDestinationAlpha = 9,
    MTLBlendFactorSourceAlphaSaturated     = 10,
    MTLBlendFactorBlendColor               = 11,
    MTLBlendFactorOneMinusBlendColor       = 12,
    MTLBlendFactorBlendAlpha               = 13,
    MTLBlendFactorOneMinusBlendAlpha       = 14,
    MTLBlendFactorSource1Color             = 15,
    MTLBlendFactorOneMinusSource1Color     = 16,
    MTLBlendFactorSource1Alpha             = 17,
    MTLBlendFactorOneMinusSource1Alpha     = 18,
};

enum {
    MTLStencilOperationKeep           = 0,
    MTLStencilOperationZero           = 1,
    MTLStencilOperationReplace        = 2,
    MTLStencilOperationIncrementClamp = 3,
    MTLStencilOperationDecrementClamp = 4,
    MTLStencilOperationInvert         = 5,
    MTLStencilOperationIncrementWrap  = 6,
    MTLStencilOperationDecrementWrap  = 7,
};

enum {
    MTLSamplerBorderColorTransparentBlack = 0,
    MTLSamplerBorderColorOpaqueBlack      = 1,
    MTLSamplerBorderColorOpaqueWhite      = 2,
};

enum {
    MTLBlendOperationAdd             = 0,
    MTLBlendOperationSubtract        = 1,
    MTLBlendOperationReverseSubtract = 2,
    MTLBlendOperationMin             = 3,
    MTLBlendOperationMax             = 4,
};

enum {
    MTLColorWriteMaskNone  = 0,
    MTLColorWriteMaskRed   = 0x1 << 3,
    MTLColorWriteMaskGreen = 0x1 << 2,
    MTLColorWriteMaskBlue  = 0x1 << 1,
    MTLColorWriteMaskAlpha = 0x1 << 0,
    MTLColorWriteMaskAll   = 0xf,
};

@protocol MTLDevice;
@protocol MTLCommandQueue;
@protocol MTLCommandBuffer;
@protocol MTLCommandEncoder;
@protocol MTLComputeCommandEncoder;
@protocol MTLRenderCommandEncoder;
@protocol MTLBlitCommandEncoder;
@protocol MTLResource;
@protocol MTLBuffer;
@protocol MTLTexture;
@protocol MTLLibrary;
@protocol MTLFunction;
@protocol MTLRenderPipelineState;
@protocol MTLComputePipelineState;
@protocol MTLSamplerState;
@protocol MTLDepthStencilState;
@protocol MTLHeap;
@protocol MTLEvent;
@protocol MTLSharedEvent;
@protocol MTLFence;
@protocol MTLResidencySet;
@protocol MTLDrawable;
@protocol MTLAllocation;
@protocol MTLParallelRenderCommandEncoder;
@protocol MTLResourceStateCommandEncoder;
@protocol MTLAccelerationStructureCommandEncoder;
@protocol MTLVisibleFunctionTable;
@protocol MTLIntersectionFunctionTable;
@protocol MTLAccelerationStructure;
@protocol MTLIndirectCommandBuffer;
@protocol MTLCounterSampleBuffer;
@protocol MTLTensor;
@protocol MTLArgumentEncoder;
@protocol MTLFunctionHandle;
@protocol MTL4BinaryFunction;

@protocol MTLAllocation <NSObject>
@property (readonly) NSUInteger allocatedSize;
@end

@protocol MTLResource <MTLAllocation>
@property (readonly) id<MTLDevice> device;
@property (copy) NSString *label;
@property (readonly) MTLStorageMode storageMode;
@property (readonly) MTLCPUCacheMode cpuCacheMode;
@property (readonly) MTLHazardTrackingMode hazardTrackingMode;
@property (readonly) MTLResourceOptions resourceOptions;
@property (readonly) id<MTLHeap> heap;
@property (readonly) NSUInteger heapOffset;
@end

@protocol MTLBuffer <MTLResource>
@property (readonly) NSUInteger length;
@property (readonly) uint64_t gpuAddress;
- (void *)contents;
- (void)didModifyRange:(NSRange)range;
@end

@protocol MTLTexture <MTLResource>
@property (readonly) MTLTextureType textureType;
@property (readonly) MTLPixelFormat pixelFormat;
@property (readonly) NSUInteger width;
@property (readonly) NSUInteger height;
@property (readonly) NSUInteger depth;
@property (readonly) NSUInteger mipmapLevelCount;
@property (readonly) NSUInteger sampleCount;
@property (readonly) NSUInteger arrayLength;
@property (readonly) MTLTextureUsage usage;
@property (readonly) IOSurfaceRef iosurface;
@property (readonly) NSUInteger iosurfacePlane;
@property (readonly) MTLResourceID gpuResourceID;
@end

@protocol MTLResidencySet <NSObject>
@property (readonly) id<MTLDevice> device;
@property (readonly) NSString *label;
@property (readonly) uint64_t allocatedSize;
@property (readonly) NSUInteger allocationCount;
- (void)addAllocation:(id<MTLAllocation>)allocation;
- (void)addAllocations:(const id<MTLAllocation> *)allocations count:(NSUInteger)count;
- (void)removeAllocation:(id<MTLAllocation>)allocation;
- (void)removeAllocations:(const id<MTLAllocation> *)allocations count:(NSUInteger)count;
- (void)removeAllAllocations;
- (void)commit;
@end

@protocol MTLFence <NSObject>
@property (readonly) id<MTLDevice> device;
@property (copy) NSString *label;
@end

@protocol MTLEvent <NSObject>
@property (readonly) id<MTLDevice> device;
@property (copy) NSString *label;
@end

@protocol MTLSharedEvent <MTLEvent>
@property uint64_t signaledValue;
- (id)newSharedEventHandle;
@end

@protocol MTLDrawable <NSObject>
- (void)present;
@end

@protocol MTLCommandQueue <NSObject>
@property (readonly) id<MTLDevice> device;
@property (copy) NSString *label;
- (id<MTLCommandBuffer>)commandBuffer;
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences;
- (void)addResidencySet:(id<MTLResidencySet>)residencySet;
- (void)addResidencySets:(const id<MTLResidencySet> *)residencySets count:(NSUInteger)count;
- (void)removeResidencySet:(id<MTLResidencySet>)residencySet;
- (void)removeResidencySets:(const id<MTLResidencySet> *)residencySets count:(NSUInteger)count;
@end

@protocol MTLCommandBuffer <NSObject>
@property (readonly) id<MTLDevice> device;
@property (readonly) id<MTLCommandQueue> commandQueue;
@property (readonly) BOOL retainedReferences;
@property (copy) NSString *label;
@property (readonly) MTLCommandBufferStatus status;
@property (readonly) NSError *error;
- (void)enqueue;
- (void)commit;
- (void)waitUntilScheduled;
- (void)waitUntilCompleted;
- (void)addScheduledHandler:(void (^)(id<MTLCommandBuffer>))block;
- (void)addCompletedHandler:(void (^)(id<MTLCommandBuffer>))block;
- (void)useResidencySet:(id<MTLResidencySet>)residencySet;
- (void)useResidencySets:(const id<MTLResidencySet> *)residencySets count:(NSUInteger)count;
@end

@protocol MTLCommandEncoder <NSObject>
@property (readonly) id<MTLDevice> device;
@property (copy) NSString *label;
- (void)endEncoding;
- (void)insertDebugSignpost:(NSString *)string;
- (void)pushDebugGroup:(NSString *)string;
- (void)popDebugGroup;
@end

@protocol MTLComputeCommandEncoder <MTLCommandEncoder>
@end
@protocol MTLRenderCommandEncoder <MTLCommandEncoder>
@end
@protocol MTLBlitCommandEncoder <MTLCommandEncoder>
@end
@protocol MTLLibrary <NSObject>
@end
@protocol MTLFunction <NSObject>
@end
@protocol MTLRenderPipelineState <NSObject>
@end
@protocol MTLComputePipelineState <NSObject>
@end
@protocol MTLSamplerState <NSObject>
@end
@protocol MTLDepthStencilState <NSObject>
@end
@protocol MTLHeap <NSObject>
@end
@protocol MTLDevice <NSObject>
@end

@interface MTLTextureDescriptor : NSObject
@property (nonatomic) MTLTextureType textureType;
@property (nonatomic) MTLPixelFormat pixelFormat;
@property (nonatomic) NSUInteger width;
@property (nonatomic) NSUInteger height;
@property (nonatomic) NSUInteger depth;
@property (nonatomic) NSUInteger mipmapLevelCount;
@property (nonatomic) NSUInteger sampleCount;
@property (nonatomic) NSUInteger arrayLength;
@property (nonatomic) MTLResourceOptions resourceOptions;
@property (nonatomic) MTLStorageMode storageMode;
@property (nonatomic) MTLCPUCacheMode cpuCacheMode;
@property (nonatomic) MTLTextureUsage usage;
@property (nonatomic) BOOL allowGPUOptimizedContents;
@property (nonatomic) MTLTextureSwizzleChannels swizzle;
+ (MTLTextureDescriptor *)texture2DDescriptorWithPixelFormat:(MTLPixelFormat)pixelFormat
                                                       width:(NSUInteger)width
                                                      height:(NSUInteger)height
                                                   mipmapped:(BOOL)mipmapped;
@end

@interface MTLResidencySetDescriptor : NSObject
@property (nonatomic, copy) NSString *label;
@property (nonatomic) NSUInteger initialCapacity;
@end

@interface MTLHeapDescriptor : NSObject
@property (nonatomic) NSUInteger size;
@property (nonatomic) MTLStorageMode storageMode;
@property (nonatomic) MTLCPUCacheMode cpuCacheMode;
@property (nonatomic) MTLHazardTrackingMode hazardTrackingMode;
@property (nonatomic) MTLResourceOptions resourceOptions;
@property (nonatomic) MTLHeapType type;
@end

@interface MTLVertexBufferLayoutDescriptor : NSObject
@property (nonatomic) NSUInteger stride;
@property (nonatomic) MTLVertexStepFunction stepFunction;
@property (nonatomic) NSUInteger stepRate;
@end

@interface MTLVertexBufferLayoutDescriptorArray : NSObject
- (MTLVertexBufferLayoutDescriptor *)objectAtIndexedSubscript:(NSUInteger)index;
@end

@interface MTLVertexAttributeDescriptor : NSObject
@property (nonatomic) MTLVertexFormat format;
@property (nonatomic) NSUInteger offset;
@property (nonatomic) NSUInteger bufferIndex;
@end

@interface MTLVertexAttributeDescriptorArray : NSObject
- (MTLVertexAttributeDescriptor *)objectAtIndexedSubscript:(NSUInteger)index;
@end

@interface MTLVertexDescriptor : NSObject
+ (MTLVertexDescriptor *)vertexDescriptor;
@property (readonly) MTLVertexBufferLayoutDescriptorArray *layouts;
@property (readonly) MTLVertexAttributeDescriptorArray *attributes;
@end

@interface MTLRenderPipelineColorAttachmentDescriptor : NSObject
@property (nonatomic) MTLPixelFormat pixelFormat;
@property (nonatomic, getter=isBlendingEnabled) BOOL blendingEnabled;
@property (nonatomic) MTLBlendFactor sourceRGBBlendFactor;
@property (nonatomic) MTLBlendFactor destinationRGBBlendFactor;
@property (nonatomic) MTLBlendOperation rgbBlendOperation;
@property (nonatomic) MTLBlendFactor sourceAlphaBlendFactor;
@property (nonatomic) MTLBlendFactor destinationAlphaBlendFactor;
@property (nonatomic) MTLBlendOperation alphaBlendOperation;
@property (nonatomic) MTLColorWriteMask writeMask;
@end

@interface MTLRenderPipelineColorAttachmentDescriptorArray : NSObject
- (MTLRenderPipelineColorAttachmentDescriptor *)objectAtIndexedSubscript:(NSUInteger)attachmentIndex;
@end

@interface MTLLinkedFunctions : NSObject
@property (nonatomic, copy) NSArray *functions;
@property (nonatomic, copy) NSArray *privateFunctions;
@property (nonatomic, copy) NSArray *binaryFunctions;
@property (nonatomic, copy) NSDictionary *groups;
@end

@interface MTLRenderPipelineDescriptor : NSObject
@property (nonatomic, copy) NSString *label;
@property (nonatomic, retain) id<MTLFunction> vertexFunction;
@property (nonatomic, retain) id<MTLFunction> fragmentFunction;
@property (nonatomic, copy) MTLVertexDescriptor *vertexDescriptor;
@property (readonly) MTLRenderPipelineColorAttachmentDescriptorArray *colorAttachments;
@property (nonatomic) MTLPixelFormat depthAttachmentPixelFormat;
@property (nonatomic) MTLPixelFormat stencilAttachmentPixelFormat;
@property (nonatomic) NSUInteger rasterSampleCount;
@property (nonatomic, copy) MTLLinkedFunctions *vertexLinkedFunctions;
@property (nonatomic, copy) MTLLinkedFunctions *fragmentLinkedFunctions;
@end

@interface MTLComputePipelineDescriptor : NSObject
@property (nonatomic, copy) NSString *label;
@property (nonatomic, retain) id<MTLFunction> computeFunction;
@property (nonatomic, copy) MTLLinkedFunctions *linkedFunctions;
@end

@interface MTLSamplerDescriptor : NSObject
@property (nonatomic, copy) NSString *label;
@property (nonatomic) NSUInteger minFilter;
@property (nonatomic) NSUInteger magFilter;
@property (nonatomic) NSUInteger mipFilter;
@property (nonatomic) NSUInteger sAddressMode;
@property (nonatomic) NSUInteger tAddressMode;
@property (nonatomic) NSUInteger rAddressMode;
@property (nonatomic) NSUInteger maxAnisotropy;
@property (nonatomic) float lodMinClamp;
@property (nonatomic) float lodMaxClamp;
@property (nonatomic) NSUInteger compareFunction;
@property (nonatomic) BOOL normalizedCoordinates;
@property (nonatomic) MTLSamplerBorderColor borderColor;
@end

@interface MTLStencilDescriptor : NSObject
@property (nonatomic) NSUInteger stencilCompareFunction;
@property (nonatomic) MTLStencilOperation stencilFailureOperation;
@property (nonatomic) MTLStencilOperation depthFailureOperation;
@property (nonatomic) MTLStencilOperation depthStencilPassOperation;
@property (nonatomic) uint32_t readMask;
@property (nonatomic) uint32_t writeMask;
@end

@interface MTLDepthStencilDescriptor : NSObject
@property (nonatomic, copy) NSString *label;
@property (nonatomic) NSUInteger depthCompareFunction;
@property (nonatomic, getter=isDepthWriteEnabled) BOOL depthWriteEnabled;
@property (nonatomic, copy) MTLStencilDescriptor *frontFaceStencil;
@property (nonatomic, copy) MTLStencilDescriptor *backFaceStencil;
@end

@interface MTLRenderPassAttachmentDescriptor : NSObject
@property (nonatomic, retain) id<MTLTexture> texture;
@property (nonatomic) NSUInteger level;
@property (nonatomic) NSUInteger slice;
@property (nonatomic) NSUInteger loadAction;
@property (nonatomic) NSUInteger storeAction;
@property (nonatomic, retain) id<MTLTexture> resolveTexture;
@property (nonatomic) NSUInteger resolveLevel;
@property (nonatomic) NSUInteger resolveSlice;
@end

@interface MTLRenderPassColorAttachmentDescriptor : MTLRenderPassAttachmentDescriptor
@property (nonatomic) MTLClearColor clearColor;
@end

@interface MTLRenderPassColorAttachmentDescriptorArray : NSObject
- (MTLRenderPassColorAttachmentDescriptor *)objectAtIndexedSubscript:(NSUInteger)attachmentIndex;
@end

@interface MTLRenderPassDepthAttachmentDescriptor : MTLRenderPassAttachmentDescriptor
@property (nonatomic) double clearDepth;
@end

@interface MTLRenderPassStencilAttachmentDescriptor : MTLRenderPassAttachmentDescriptor
@property (nonatomic) uint32_t clearStencil;
@end

@interface MTLRenderPassDescriptor : NSObject
@property (readonly) MTLRenderPassColorAttachmentDescriptorArray *colorAttachments;
@property (nonatomic, copy) MTLRenderPassDepthAttachmentDescriptor *depthAttachment;
@property (nonatomic, copy) MTLRenderPassStencilAttachmentDescriptor *stencilAttachment;
@property (nonatomic) NSUInteger renderTargetWidth;
@property (nonatomic) NSUInteger renderTargetHeight;
@end

@interface MTLCommandBufferDescriptor : NSObject
@property (nonatomic) BOOL retainedReferences;
@property (nonatomic) MTLCommandBufferErrorOption errorOptions;
@end

@interface MTLComputePassDescriptor : NSObject
@property (nonatomic) MTLDispatchType dispatchType;
@end

@interface MTLBlitPassDescriptor : NSObject
@end

@interface MTLResourceStatePassDescriptor : NSObject
@end

@interface MTLAccelerationStructurePassDescriptor : NSObject
@end

@interface MTLLogicalToPhysicalColorAttachmentMap : NSObject
@end

@interface MTLTensorDescriptor : NSObject
@end

@interface MTLTensorExtents : NSObject
@end

@interface MTLSharedTextureHandle : NSObject
@end

@interface MTLTextureViewDescriptor : NSObject
@property (nonatomic) MTLPixelFormat pixelFormat;
@end

@interface MTLFunctionReflection : NSObject
@end

@interface MTLIntersectionFunctionDescriptor : NSObject
@end

@interface MTLRenderPipelineReflection : NSObject
@end

@interface MTLComputePipelineReflection : NSObject
@end

@interface MTL4RenderPipelineBinaryFunctionsDescriptor : NSObject
@end

@interface MTL4PipelineDescriptor : NSObject
@end

@interface MTLVisibleFunctionTableDescriptor : NSObject
@end

@interface MTLIntersectionFunctionTableDescriptor : NSObject
@end

@interface MTLRenderPipelineFunctionsDescriptor : NSObject
@end

@interface MTLAccelerationStructureDescriptor : NSObject
@end

@interface MTLCompileOptions : NSObject
@end

@interface MTLFunctionConstantValues : NSObject
- (void)setConstantValue:(const void *)value type:(MTLDataType)type atIndex:(NSUInteger)index;
- (void)setConstantValues:(const void *)values type:(MTLDataType)type withRange:(NSRange)range;
- (void)setConstantValue:(const void *)value type:(MTLDataType)type withName:(NSString *)name;
- (void)reset;
@end

@interface MTLFunctionDescriptor : NSObject
@property (nonatomic, copy) NSString *name;
@property (nonatomic, copy) NSString *specializedName;
@property (nonatomic, copy) MTLFunctionConstantValues *constantValues;
@property (nonatomic, copy) MTLLinkedFunctions *linkedFunctions;
@end

@interface MTLSharedEventHandle : NSObject
@end

@interface MTLSharedEventListener : NSObject
- (dispatch_queue_t)dispatchQueue;
@end

@interface MTLTileRenderPipelineDescriptor : NSObject
@end

@interface MTLMeshRenderPipelineDescriptor : NSObject
@end

@interface MTLFunctionStitchingGraph : NSObject
@property (nonatomic, copy) NSString *functionName;
@end

@interface MTLStitchedLibraryDescriptor : NSObject
@property (nonatomic, copy) NSArray *functionGraphs;
@property (nonatomic, copy) NSArray *functions;
@end

@interface MTLArgumentDescriptor : NSObject
+ (MTLArgumentDescriptor *)argumentDescriptor;
@property (nonatomic) MTLDataType dataType;
@property (nonatomic) NSUInteger index;
@property (nonatomic) NSUInteger arrayLength;
@property (nonatomic) NSUInteger access;
@property (nonatomic) MTLTextureType textureType;
@property (nonatomic) NSUInteger constantBlockAlignment;
@end

@protocol MTLArgumentEncoder <NSObject>
@property (readonly) id<MTLDevice> device;
@property (copy) NSString *label;
@property (readonly) NSUInteger encodedLength;
@property (readonly) NSUInteger alignment;
- (void)setArgumentBuffer:(id<MTLBuffer>)argumentBuffer offset:(NSUInteger)offset;
- (void)setArgumentBuffer:(id<MTLBuffer>)argumentBuffer
              startOffset:(NSUInteger)startOffset
             arrayElement:(NSUInteger)arrayElement;
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setBuffers:(const id<MTLBuffer> *)buffers
           offsets:(const NSUInteger *)offsets
         withRange:(NSRange)range;
- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index;
- (void)setTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range;
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index;
- (void)setSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range;
- (void *)constantDataAtIndex:(NSUInteger)index;
- (id<MTLArgumentEncoder>)newArgumentEncoderForBufferAtIndex:(NSUInteger)index;
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipeline atIndex:(NSUInteger)index;
- (void)setRenderPipelineStates:(const id<MTLRenderPipelineState> *)pipelines withRange:(NSRange)range;
- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipeline atIndex:(NSUInteger)index;
- (void)setComputePipelineStates:(const id<MTLComputePipelineState> *)pipelines withRange:(NSRange)range;
- (void)setIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer atIndex:(NSUInteger)index;
- (void)setIndirectCommandBuffers:(const id<MTLIndirectCommandBuffer> *)buffers withRange:(NSRange)range;
- (void)setAccelerationStructure:(id<MTLAccelerationStructure>)accelerationStructure atIndex:(NSUInteger)index;
- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)visibleFunctionTable atIndex:(NSUInteger)index;
- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> *)visibleFunctionTables withRange:(NSRange)range;
- (void)setIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)intersectionFunctionTable atIndex:(NSUInteger)index;
- (void)setIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> *)intersectionFunctionTables withRange:(NSRange)range;
- (void)setDepthStencilState:(id<MTLDepthStencilState>)depthStencilState atIndex:(NSUInteger)index;
- (void)setDepthStencilStates:(const id<MTLDepthStencilState> *)depthStencilStates withRange:(NSRange)range;
@end

#endif /* __APPLE__ */

#endif /* M2A_METAL_SHIMS_H */
