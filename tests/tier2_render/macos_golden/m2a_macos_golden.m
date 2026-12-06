#import <CommonCrypto/CommonDigest.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "../diff_pack/m2a_diff_pack_fmt.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

typedef struct {
    NSMutableData *entries;
    NSMutableData *payload;
    uint32_t       count;
} MacOutPack;

static MacOutPack *gPack = NULL;
static BOOL        gNoBins = NO;
static uint32_t    gFc10Count = 256u;

static void pack_append(MacOutPack *pack,
                        NSString *scenarioId,
                        NSString *formatStr,
                        uint32_t width,
                        uint32_t height,
                        const void *bytes,
                        size_t byteLen,
                        uint32_t status,
                        uint64_t gpuTimeNs) {
    if (!pack) return;
    struct m2a_out_entry e;
    memset(&e, 0, sizeof(e));
    snprintf(e.id, sizeof(e.id), "%s", [scenarioId UTF8String]);
    if ([formatStr isEqualToString:@"u32_f32_pair"]) {
        e.out_format = M2A_PACK_OUT_U32_F32;
    } else if ([formatStr hasPrefix:@"RGBA8"]) {
        e.out_format = M2A_PACK_OUT_RGBA8;
    } else {
        e.out_format = M2A_PACK_OUT_RAW_BYTES;
    }
    e.width = width;
    e.height = height;
    e.bytes = (uint32_t)byteLen;
    e.status = status;
    e.gpu_time_ns = gpuTimeNs;
    e.payload_off = (uint64_t)[pack->payload length];
    [pack->entries appendBytes:&e length:sizeof(e)];
    if (byteLen > 0 && bytes) {
        [pack->payload appendBytes:bytes length:byteLen];
    } else if (byteLen > 0) {
        NSMutableData *zeros = [NSMutableData dataWithLength:byteLen];
        [pack->payload appendData:zeros];
    }
    pack->count++;
}

static BOOL pack_write_file(MacOutPack *pack, NSString *path) {
    if (!pack || !path) return YES;
    uint64_t hdrSize = sizeof(struct m2a_out_hdr);
    uint64_t entriesOff = hdrSize;
    uint64_t entriesBytes = (uint64_t)[pack->entries length];
    uint64_t payloadOff = entriesOff + entriesBytes;
    uint64_t totalBytes = payloadOff + (uint64_t)[pack->payload length];

    struct m2a_out_hdr hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = M2A_OUT_MAGIC;
    hdr.version = M2A_OUT_VERSION;
    hdr.num_entries = pack->count;
    hdr.entries_offset = entriesOff;
    hdr.payload_offset = payloadOff;
    hdr.total_bytes = totalBytes;

    NSMutableData *out = [NSMutableData dataWithCapacity:(NSUInteger)totalBytes];
    [out appendBytes:&hdr length:sizeof(hdr)];
    [out appendData:pack->entries];
    [out appendData:pack->payload];
    NSError *err = nil;
    if (![out writeToFile:path options:NSDataWritingAtomic error:&err]) {
        fprintf(stderr, "ERROR writing pack %s: %s\n",
                [path UTF8String], [[err localizedDescription] UTF8String]);
        return NO;
    }
    printf("WROTE_PACK %s entries=%u bytes=%llu\n",
           [path UTF8String], pack->count, (unsigned long long)totalBytes);
    return YES;
}

#define RT_W 128u
#define RT_H 128u

typedef struct {
    float x, y, z, w;
    float a[4];
    float b[4];
    float c[4];
} CpuVtx;

typedef struct {
    float pos[4];
    float a[4];
} VtxPosA;

typedef struct {
    float ox, oy, oz, ow;
    float r, g, b, a;
} InstVtx;

typedef struct {
    uint32_t u_val;
    float    f_val;
} ElemU32F32;

typedef struct {
    uint32_t u_mul;
    uint32_t u_add;
    float    f_scale;
    float    f_bias;
} C01Params;

typedef struct {
    float texel_step[2];
} BlurParams;

static void sha256_hex(const void *data, size_t len, char out_hex[65]) {
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data, (CC_LONG)len, digest);
    for (size_t i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) {
        snprintf(out_hex + i * 2, 3, "%02x", digest[i]);
    }
    out_hex[64] = '\0';
}

static BOOL write_bin_and_record(NSMutableArray *records,
                                 NSString *outDir,
                                 NSString *scenarioId,
                                 NSString *fileName,
                                 NSString *kind,
                                 uint32_t width,
                                 uint32_t height,
                                 NSString *format,
                                 const void *bytes,
                                 size_t byteLen,
                                 NSDictionary *extra) {
    pack_append(gPack, scenarioId, format, width, height, bytes, byteLen, 0u, 0ULL);
    if (!gNoBins && outDir) {
        NSString *fullPath = [outDir stringByAppendingPathComponent:fileName];
        NSData *d = [NSData dataWithBytes:bytes length:byteLen];
        NSError *err = nil;
        if (![d writeToFile:fullPath options:NSDataWritingAtomic error:&err]) {
            fprintf(stderr, "ERROR: failed to write %s: %s\n",
                    [fullPath UTF8String], [[err localizedDescription] UTF8String]);
            return NO;
        }
    }
    char hex[65];
    sha256_hex(bytes, byteLen, hex);

    NSMutableDictionary *entry = [NSMutableDictionary dictionary];
    entry[@"id"] = scenarioId;
    entry[@"artifact"] = fileName;
    entry[@"kind"] = kind;
    entry[@"width"] = @(width);
    entry[@"height"] = @(height);
    entry[@"format"] = format;
    entry[@"bytes"] = @((unsigned long long)byteLen);
    entry[@"sha256"] = [NSString stringWithUTF8String:hex];
    if (extra) {
        [entry addEntriesFromDictionary:extra];
    }
    [records addObject:entry];
    if (!gNoBins || !gPack) {
        printf("GOLDEN %-24s bytes=%-6zu sha256=%s\n", [scenarioId UTF8String], byteLen, hex);
    }
    return YES;
}

static id<MTLLibrary> load_metallib(id<MTLDevice> dev, NSString *dir, NSString *name) {
    NSString *path = [dir stringByAppendingPathComponent:name];
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:path] error:&err];
    if (!lib) {
        fprintf(stderr, "ERROR: failed to load %s: %s\n",
                [path UTF8String], [[err localizedDescription] UTF8String]);
    }
    return lib;
}

static id<MTLTexture> make_tex2d(id<MTLDevice> dev,
                                 MTLPixelFormat fmt,
                                 uint32_t w,
                                 uint32_t h,
                                 uint32_t mips,
                                 MTLTextureUsage usage) {
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                                    width:w
                                                                                   height:h
                                                                                mipmapped:(mips > 1)];
    desc.mipmapLevelCount = mips;
    desc.usage = usage;
    desc.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:desc];
}

static void read_tex_rg8_as_rgba8(id<MTLCommandQueue> q, id<MTLTexture> tex, uint32_t w, uint32_t h, uint8_t *out) {
    uint8_t *tmp = (uint8_t *)malloc((size_t)w * h * 2u);
    if (!tmp) {
        memset(out, 0, (size_t)w * h * 4u);
        return;
    }
    if (tex.storageMode == MTLStorageModePrivate) {
        id<MTLBuffer> readBuf = [tex.device newBufferWithLength:(NSUInteger)w * h * 2u
                                                        options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:tex
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(w, h, 1)
                     toBuffer:readBuf
            destinationOffset:0
       destinationBytesPerRow:w * 2u
     destinationBytesPerImage:w * h * 2u];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        memcpy(tmp, [readBuf contents], (size_t)w * h * 2u);
        [readBuf release];
    } else {
        [tex getBytes:tmp bytesPerRow:w * 2u fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    }
    for (size_t i = 0, n = (size_t)w * h; i < n; i++) {
        out[i * 4u + 0u] = tmp[i * 2u + 0u];
        out[i * 4u + 1u] = tmp[i * 2u + 1u];
        out[i * 4u + 2u] = 0u;
        out[i * 4u + 3u] = 255u;
    }
    free(tmp);
}

static void read_tex_rgba8(id<MTLCommandQueue> q, id<MTLTexture> tex, uint32_t w, uint32_t h, uint8_t *out) {
    if (tex.storageMode == MTLStorageModePrivate) {
        id<MTLBuffer> readBuf = [tex.device newBufferWithLength:(NSUInteger)w * h * 4u
                                                        options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:tex
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(w, h, 1)
                     toBuffer:readBuf
            destinationOffset:0
       destinationBytesPerRow:w * 4u
     destinationBytesPerImage:w * h * 4u];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        memcpy(out, [readBuf contents], (size_t)w * h * 4u);
        [readBuf release];
    } else {
        [tex getBytes:out bytesPerRow:w * 4u fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    }
}

static MTLVertexDescriptor *make_vd_pos_a(void) {
    MTLVertexDescriptor *vd = [[MTLVertexDescriptor alloc] init];
    vd.attributes[0].format = MTLVertexFormatFloat4;
    vd.attributes[0].offset = 0;
    vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatFloat4;
    vd.attributes[1].offset = 16;
    vd.attributes[1].bufferIndex = 0;
    vd.layouts[0].stride = sizeof(CpuVtx);
    vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
    return vd;
}

static id<MTLRenderPipelineState> make_rps(id<MTLDevice> dev,
                                           id<MTLLibrary> lib,
                                           NSString *vsName,
                                           NSString *fsName,
                                           MTLVertexDescriptor *vd,
                                           MTLPixelFormat colorFmt0,
                                           MTLPixelFormat colorFmt1,
                                           MTLPixelFormat dsFmt,
                                           NSUInteger sampleCount,
                                           BOOL blendEnable,
                                           BOOL premulBlend,
                                           NSError **outErr) {
    id<MTLFunction> vs = [lib newFunctionWithName:vsName];
    id<MTLFunction> fs = [lib newFunctionWithName:fsName];
    if (!vs || !fs) {
        [vs release];
        [fs release];
        return nil;
    }
    MTLRenderPipelineDescriptor *desc = [[MTLRenderPipelineDescriptor alloc] init];
    desc.vertexFunction = vs;
    desc.fragmentFunction = fs;
    desc.vertexDescriptor = vd;
    desc.rasterSampleCount = sampleCount;
    desc.colorAttachments[0].pixelFormat = colorFmt0;
    if (blendEnable) {
        desc.colorAttachments[0].blendingEnabled = YES;
        desc.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        desc.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        desc.colorAttachments[0].sourceRGBBlendFactor = premulBlend ? MTLBlendFactorOne : MTLBlendFactorSourceAlpha;
        desc.colorAttachments[0].sourceAlphaBlendFactor = premulBlend ? MTLBlendFactorOne : MTLBlendFactorSourceAlpha;
        desc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        desc.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    }
    if (colorFmt1 != MTLPixelFormatInvalid) {
        desc.colorAttachments[1].pixelFormat = colorFmt1;
    }
    if (dsFmt != MTLPixelFormatInvalid) {
        desc.depthAttachmentPixelFormat = dsFmt;
        desc.stencilAttachmentPixelFormat = dsFmt;
    }
    id<MTLRenderPipelineState> rps = [dev newRenderPipelineStateWithDescriptor:desc error:outErr];
    [desc release];
    [vs release];
    [fs release];
    return rps;
}

static BOOL run_c01(id<MTLDevice> dev, id<MTLCommandQueue> q, NSString *libDir,
                    NSString *outDir, NSMutableArray *records) {
    const uint32_t nElems = 4096u;
    id<MTLLibrary> lib = load_metallib(dev, libDir, @"c01_compute.metallib");
    if (!lib) return NO;
    id<MTLFunction> fn = [lib newFunctionWithName:@"c01_compute"];
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    [fn release];
    [lib release];
    if (!cps) {
        fprintf(stderr, "ERROR C01 cps: %s\n", [[err localizedDescription] UTF8String]);
        return NO;
    }

    size_t bufBytes = (size_t)nElems * sizeof(ElemU32F32);
    id<MTLBuffer> src = [dev newBufferWithLength:bufBytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> dst = [dev newBufferWithLength:bufBytes options:MTLResourceStorageModeShared];
    ElemU32F32 *inp = (ElemU32F32 *)[src contents];
    for (uint32_t i = 0; i < nElems; i++) {
        inp[i].u_val = 0x10203000u + (i * 7u);
        inp[i].f_val = (float)((int32_t)(i % 1024u) - 512) * 0.25f;
    }
    memset([dst contents], 0xEE, bufBytes);

    C01Params params = {0x00010003u, 0x13572468u, 1.75f, -3.25f};
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:cps];
    [enc setBuffer:src offset:0 atIndex:0];
    [enc setBuffer:dst offset:0 atIndex:1];
    [enc setBytes:&params length:sizeof(params) atIndex:2];
    [enc dispatchThreadgroups:MTLSizeMake(nElems / 64u, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    BOOL ok = write_bin_and_record(records, outDir, @"C01", @"c01_compute.bin",
                                   @"compute_ssbo_u32_f32", nElems, 1u, @"u32_f32_pair",
                                   [dst contents], bufBytes,
                                   @{@"metallib": @"c01_compute.metallib", @"entry": @"c01_compute"});
    [cps release];
    [dst release];
    [src release];
    return ok;
}

/* Flip Y from Adreno/Vulkan top-down NDC (-1=top) to Metal NDC (+1=top) */
static void flip_vtx_y(CpuVtx *v, size_t count) {
    for (size_t i = 0; i < count; i++) {
        v[i].y = -v[i].y;
    }
}

static BOOL run_c02(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> coreLib,
                    NSString *outDir, NSMutableArray *records) {
    MTLVertexDescriptor *vd = make_vd_pos_a();
    NSError *err = nil;
    id<MTLRenderPipelineState> rps = make_rps(dev, coreLib, @"vs_pos_col", @"fs_col", vd,
                                              MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                              MTLPixelFormatInvalid, 1, NO, NO, &err);
    [vd release];
    if (!rps) return NO;

    CpuVtx verts[3] = {
        {-0.75f,  0.75f, 0.5f, 1.0f, {1, 0, 0, 1}, {0}, {0}},
        { 0.75f,  0.75f, 0.5f, 1.0f, {0, 1, 0, 1}, {0}, {0}},
        { 0.00f, -0.75f, 0.5f, 1.0f, {0, 0, 1, 1}, {0}, {0}},
    };
    flip_vtx_y(verts, 3);
    id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
    id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, RT_W, RT_H, 1,
                                   MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.4, 1.0);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    [enc setRenderPipelineState:rps];
    [enc setCullMode:MTLCullModeNone];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    uint8_t *img = (uint8_t *)malloc((size_t)RT_W * RT_H * 4u);
    read_tex_rgba8(q, rt, RT_W, RT_H, img);
    BOOL ok = write_bin_and_record(records, outDir, @"C02", @"c02_triangle.bin",
                                   @"render_rgba8", RT_W, RT_H, @"RGBA8Unorm",
                                   img, (size_t)RT_W * RT_H * 4u,
                                   @{@"metallib": @"c02_c08_c10_core.metallib",
                                     @"vs": @"vs_pos_col", @"fs": @"fs_col"});
    free(img);
    [rt release];
    [vb release];
    [rps release];
    return ok;
}

static BOOL run_c03(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> coreLib,
                    NSString *outDir, NSMutableArray *records) {
    MTLVertexDescriptor *vd = make_vd_pos_a();
    NSError *err = nil;
    id<MTLRenderPipelineState> rps = make_rps(dev, coreLib, @"vs_pos_uv", @"fs_tex", vd,
                                              MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                              MTLPixelFormatInvalid, 1, NO, NO, &err);
    [vd release];
    if (!rps) return NO;

    const uint32_t TW = 32u, TH = 32u;
    uint8_t *srcPx = (uint8_t *)malloc((size_t)TW * TH * 4u);
    for (uint32_t y = 0; y < TH; y++) {
        for (uint32_t x = 0; x < TW; x++) {
            uint8_t *p = srcPx + ((size_t)y * TW + x) * 4u;
            bool blk = (((x / 8u) + (y / 8u)) & 1u) != 0u;
            p[0] = (uint8_t)(x * 8u);
            p[1] = (uint8_t)(y * 8u);
            p[2] = blk ? 220u : 40u;
            p[3] = 255u;
        }
    }
    id<MTLTexture> srcTex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, TW, TH, 1, MTLTextureUsageShaderRead);
    [srcTex replaceRegion:MTLRegionMake2D(0, 0, TW, TH) mipmapLevel:0 withBytes:srcPx bytesPerRow:TW * 4u];
    free(srcPx);

    MTLSamplerDescriptor *sd0 = [[MTLSamplerDescriptor alloc] init];
    sd0.minFilter = MTLSamplerMinMagFilterNearest;
    sd0.magFilter = MTLSamplerMinMagFilterNearest;
    sd0.sAddressMode = MTLSamplerAddressModeRepeat;
    sd0.tAddressMode = MTLSamplerAddressModeRepeat;
    id<MTLSamplerState> smp0 = [dev newSamplerStateWithDescriptor:sd0];
    [sd0 release];

    MTLSamplerDescriptor *sd1 = [[MTLSamplerDescriptor alloc] init];
    sd1.minFilter = MTLSamplerMinMagFilterLinear;
    sd1.magFilter = MTLSamplerMinMagFilterLinear;
    sd1.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd1.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp1 = [dev newSamplerStateWithDescriptor:sd1];
    [sd1 release];

    CpuVtx q0[4] = {
        {-1.0f, -1.0f, 0.5f, 1.0f, {0.0f, 0.0f, 0, 1}, {0}, {0}},
        { 0.0f, -1.0f, 0.5f, 1.0f, {2.0f, 0.0f, 0, 1}, {0}, {0}},
        { 0.0f,  1.0f, 0.5f, 1.0f, {2.0f, 2.0f, 0, 1}, {0}, {0}},
        {-1.0f,  1.0f, 0.5f, 1.0f, {0.0f, 2.0f, 0, 1}, {0}, {0}},
    };
    CpuVtx q1[4] = {
        { 0.0f, -1.0f, 0.5f, 1.0f, {-0.2f, -0.2f, 0, 1}, {0}, {0}},
        { 1.0f, -1.0f, 0.5f, 1.0f, { 1.2f, -0.2f, 0, 1}, {0}, {0}},
        { 1.0f,  1.0f, 0.5f, 1.0f, { 1.2f,  1.2f, 0, 1}, {0}, {0}},
        { 0.0f,  1.0f, 0.5f, 1.0f, {-0.2f,  1.2f, 0, 1}, {0}, {0}},
    };
    flip_vtx_y(q0, 4);
    flip_vtx_y(q1, 4);
    CpuVtx allV[12] = {q0[0], q0[1], q0[2], q0[0], q0[2], q0[3],
                       q1[0], q1[1], q1[2], q1[0], q1[2], q1[3]};
    id<MTLBuffer> vb = [dev newBufferWithBytes:allV length:sizeof(allV) options:MTLResourceStorageModeShared];
    id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, RT_W, RT_H, 1,
                                   MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    [enc setRenderPipelineState:rps];
    [enc setCullMode:MTLCullModeNone];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    [enc setFragmentTexture:srcTex atIndex:0];
    [enc setFragmentSamplerState:smp0 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc setFragmentSamplerState:smp1 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:6 vertexCount:6];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    uint8_t *img = (uint8_t *)malloc((size_t)RT_W * RT_H * 4u);
    read_tex_rgba8(q, rt, RT_W, RT_H, img);
    BOOL ok = write_bin_and_record(records, outDir, @"C03", @"c03_textured_quad.bin",
                                   @"render_rgba8", RT_W, RT_H, @"RGBA8Unorm",
                                   img, (size_t)RT_W * RT_H * 4u,
                                   @{@"metallib": @"c02_c08_c10_core.metallib",
                                     @"vs": @"vs_pos_uv", @"fs": @"fs_tex"});
    free(img);
    [rt release];
    [vb release];
    [smp1 release];
    [smp0 release];
    [srcTex release];
    [rps release];
    return ok;
}

static BOOL run_c04(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> coreLib,
                    NSString *outDir, NSMutableArray *records) {
    MTLVertexDescriptor *vd = make_vd_pos_a();
    NSError *err = nil;
    id<MTLRenderPipelineState> rpsOpaque = make_rps(dev, coreLib, @"vs_pos_col", @"fs_col", vd,
                                                    MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                                    MTLPixelFormatInvalid, 1, NO, NO, &err);
    id<MTLRenderPipelineState> rpsStraight = make_rps(dev, coreLib, @"vs_pos_col", @"fs_col", vd,
                                                      MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                                      MTLPixelFormatInvalid, 1, YES, NO, &err);
    id<MTLRenderPipelineState> rpsPremul = make_rps(dev, coreLib, @"vs_pos_col", @"fs_col", vd,
                                                    MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                                    MTLPixelFormatInvalid, 1, YES, YES, &err);
    [vd release];
    if (!rpsOpaque || !rpsStraight || !rpsPremul) return NO;

    CpuVtx q_bg[4] = {
        {-1, -1, 0.5f, 1, {0.0f, 0.9f, 0.1f, 1.0f}, {0}, {0}},
        { 1, -1, 0.5f, 1, {0.0f, 0.9f, 0.1f, 1.0f}, {0}, {0}},
        { 1,  1, 0.5f, 1, {0.0f, 0.9f, 0.1f, 1.0f}, {0}, {0}},
        {-1,  1, 0.5f, 1, {0.0f, 0.9f, 0.1f, 1.0f}, {0}, {0}},
    };
    CpuVtx q_straight[4] = {
        {-1, -1, 0.5f, 1, {1.0f, 0.4f, 0.0f, 0.5f}, {0}, {0}},
        { 1, -1, 0.5f, 1, {1.0f, 0.4f, 0.0f, 0.5f}, {0}, {0}},
        { 1,  1, 0.5f, 1, {1.0f, 0.4f, 0.0f, 0.5f}, {0}, {0}},
        {-1,  1, 0.5f, 1, {1.0f, 0.4f, 0.0f, 0.5f}, {0}, {0}},
    };
    CpuVtx q_premul[4] = {
        {-1, -1, 0.5f, 1, {0.0f, 0.3f, 0.45f, 0.5f}, {0}, {0}},
        { 1, -1, 0.5f, 1, {0.0f, 0.3f, 0.45f, 0.5f}, {0}, {0}},
        { 1,  1, 0.5f, 1, {0.0f, 0.3f, 0.45f, 0.5f}, {0}, {0}},
        {-1,  1, 0.5f, 1, {0.0f, 0.3f, 0.45f, 0.5f}, {0}, {0}},
    };
    flip_vtx_y(q_bg, 4);
    flip_vtx_y(q_straight, 4);
    flip_vtx_y(q_premul, 4);
    CpuVtx allV[18] = {
        q_bg[0], q_bg[1], q_bg[2], q_bg[0], q_bg[2], q_bg[3],
        q_straight[0], q_straight[1], q_straight[2], q_straight[0], q_straight[2], q_straight[3],
        q_premul[0], q_premul[1], q_premul[2], q_premul[0], q_premul[2], q_premul[3],
    };
    id<MTLBuffer> vb = [dev newBufferWithBytes:allV length:sizeof(allV) options:MTLResourceStorageModeShared];
    id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, RT_W, RT_H, 1,
                                   MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.25, 1.0);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    [enc setCullMode:MTLCullModeNone];
    [enc setViewport:(MTLViewport){8, 8, 112, 112, 0, 1}];
    [enc setVertexBuffer:vb offset:0 atIndex:0];

    [enc setRenderPipelineState:rpsOpaque];
    [enc setScissorRect:(MTLScissorRect){16, 16, 96, 96}];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

    [enc setRenderPipelineState:rpsStraight];
    [enc setScissorRect:(MTLScissorRect){24, 24, 80, 60}];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:6 vertexCount:6];

    [enc setRenderPipelineState:rpsPremul];
    [enc setScissorRect:(MTLScissorRect){40, 40, 64, 64}];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:12 vertexCount:6];

    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    uint8_t *img = (uint8_t *)malloc((size_t)RT_W * RT_H * 4u);
    read_tex_rgba8(q, rt, RT_W, RT_H, img);
    BOOL ok = write_bin_and_record(records, outDir, @"C04", @"c04_blend_scissor_vp.bin",
                                   @"render_rgba8", RT_W, RT_H, @"RGBA8Unorm",
                                   img, (size_t)RT_W * RT_H * 4u,
                                   @{@"metallib": @"c02_c08_c10_core.metallib",
                                     @"vs": @"vs_pos_col", @"fs": @"fs_col"});
    free(img);
    [rt release];
    [vb release];
    [rpsPremul release];
    [rpsStraight release];
    [rpsOpaque release];
    return ok;
}

static BOOL run_c05(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> coreLib,
                    NSString *outDir, NSMutableArray *records) {
    MTLPixelFormat dsFmt = MTLPixelFormatDepth32Float_Stencil8;
    MTLVertexDescriptor *vd = make_vd_pos_a();
    NSError *err = nil;
    id<MTLRenderPipelineState> rps = make_rps(dev, coreLib, @"vs_pos_col", @"fs_col", vd,
                                              MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                              dsFmt, 1, NO, NO, &err);
    [vd release];
    if (!rps) return NO;

    MTLDepthStencilDescriptor *dsd = [[MTLDepthStencilDescriptor alloc] init];
    dsd.depthCompareFunction = MTLCompareFunctionLess;
    dsd.depthWriteEnabled = YES;
    MTLStencilDescriptor *stWrite = [[MTLStencilDescriptor alloc] init];
    stWrite.stencilCompareFunction = MTLCompareFunctionAlways;
    stWrite.stencilFailureOperation = MTLStencilOperationKeep;
    stWrite.depthFailureOperation = MTLStencilOperationReplace;
    stWrite.depthStencilPassOperation = MTLStencilOperationKeep;
    stWrite.depthStencilPassOperation = MTLStencilOperationReplace;
    stWrite.depthFailureOperation = MTLStencilOperationKeep;
    stWrite.readMask = 0xffu;
    stWrite.writeMask = 0xffu;
    dsd.frontFaceStencil = stWrite;
    dsd.backFaceStencil = stWrite;
    id<MTLDepthStencilState> dsWrite = [dev newDepthStencilStateWithDescriptor:dsd];
    [stWrite release];

    MTLStencilDescriptor *stTest = [[MTLStencilDescriptor alloc] init];
    stTest.stencilCompareFunction = MTLCompareFunctionEqual;
    stTest.stencilFailureOperation = MTLStencilOperationKeep;
    stTest.depthFailureOperation = MTLStencilOperationKeep;
    stTest.depthStencilPassOperation = MTLStencilOperationKeep;
    stTest.readMask = 0xffu;
    stTest.writeMask = 0x00u;
    dsd.frontFaceStencil = stTest;
    dsd.backFaceStencil = stTest;
    id<MTLDepthStencilState> dsTest = [dev newDepthStencilStateWithDescriptor:dsd];
    [stTest release];
    [dsd release];

    CpuVtx q0[4] = {
        {-0.625f, -0.625f, 0.50f, 1, {0, 1, 0, 1}, {0}, {0}},
        { 0.625f, -0.625f, 0.50f, 1, {0, 1, 0, 1}, {0}, {0}},
        { 0.625f,  0.625f, 0.50f, 1, {0, 1, 0, 1}, {0}, {0}},
        {-0.625f,  0.625f, 0.50f, 1, {0, 1, 0, 1}, {0}, {0}},
    };
    CpuVtx q1[4] = {
        {-1.0f, -1.0f, 0.25f, 1, {1, 0, 0, 1}, {0}, {0}},
        { 1.0f, -1.0f, 0.25f, 1, {1, 0, 0, 1}, {0}, {0}},
        { 1.0f,  1.0f, 0.25f, 1, {1, 0, 0, 1}, {0}, {0}},
        {-1.0f,  1.0f, 0.25f, 1, {1, 0, 0, 1}, {0}, {0}},
    };
    CpuVtx q2[4] = {
        {-0.375f, -0.375f, 0.75f, 1, {0, 0, 1, 1}, {0}, {0}},
        { 0.375f, -0.375f, 0.75f, 1, {0, 0, 1, 1}, {0}, {0}},
        { 0.375f,  0.375f, 0.75f, 1, {0, 0, 1, 1}, {0}, {0}},
        {-0.375f,  0.375f, 0.75f, 1, {0, 0, 1, 1}, {0}, {0}},
    };
    flip_vtx_y(q0, 4);
    flip_vtx_y(q1, 4);
    flip_vtx_y(q2, 4);
    CpuVtx allV[18] = {
        q0[0], q0[1], q0[2], q0[0], q0[2], q0[3],
        q1[0], q1[1], q1[2], q1[0], q1[2], q1[3],
        q2[0], q2[1], q2[2], q2[0], q2[2], q2[3],
    };
    id<MTLBuffer> vb = [dev newBufferWithBytes:allV length:sizeof(allV) options:MTLResourceStorageModeShared];
    id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, RT_W, RT_H, 1,
                                   MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    MTLTextureDescriptor *dsTexDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:dsFmt
                                                                                         width:RT_W
                                                                                        height:RT_H
                                                                                     mipmapped:NO];
    dsTexDesc.usage = MTLTextureUsageRenderTarget;
    dsTexDesc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> dsTex = [dev newTextureWithDescriptor:dsTexDesc];

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.15, 1.0);
    rpd.depthAttachment.texture = dsTex;
    rpd.depthAttachment.loadAction = MTLLoadActionClear;
    rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
    rpd.depthAttachment.clearDepth = 1.0;
    rpd.stencilAttachment.texture = dsTex;
    rpd.stencilAttachment.loadAction = MTLLoadActionClear;
    rpd.stencilAttachment.storeAction = MTLStoreActionDontCare;
    rpd.stencilAttachment.clearStencil = 0;

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    [enc setRenderPipelineState:rps];
    [enc setCullMode:MTLCullModeNone];
    [enc setStencilReferenceValue:1];
    [enc setVertexBuffer:vb offset:0 atIndex:0];

    [enc setDepthStencilState:dsWrite];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

    [enc setDepthStencilState:dsTest];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:6 vertexCount:6];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:12 vertexCount:6];

    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    uint8_t *img = (uint8_t *)malloc((size_t)RT_W * RT_H * 4u);
    read_tex_rgba8(q, rt, RT_W, RT_H, img);
    BOOL ok = write_bin_and_record(records, outDir, @"C05", @"c05_depth_stencil.bin",
                                   @"render_rgba8", RT_W, RT_H, @"RGBA8Unorm",
                                   img, (size_t)RT_W * RT_H * 4u,
                                   @{@"metallib": @"c02_c08_c10_core.metallib",
                                     @"vs": @"vs_pos_col", @"fs": @"fs_col"});
    free(img);
    [dsTex release];
    [rt release];
    [vb release];
    [dsTest release];
    [dsWrite release];
    [rps release];
    return ok;
}

static BOOL run_c06(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> coreLib,
                    NSString *outDir, NSMutableArray *records) {
    MTLVertexDescriptor *vd = make_vd_pos_a();
    NSError *err = nil;
    id<MTLRenderPipelineState> rps = make_rps(dev, coreLib, @"vs_pos_col", @"fs_mrt2", vd,
                                              MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Unorm,
                                              MTLPixelFormatInvalid, 1, NO, NO, &err);
    [vd release];
    if (!rps) return NO;

    CpuVtx verts[3] = {
        {-0.80f,  0.80f, 0.5f, 1.0f, {1, 0, 0, 1}, {0}, {0}},
        { 0.80f,  0.80f, 0.5f, 1.0f, {0, 1, 0, 1}, {0}, {0}},
        { 0.00f, -0.80f, 0.5f, 1.0f, {0, 0, 1, 1}, {0}, {0}},
    };
    flip_vtx_y(verts, 3);
    id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
    id<MTLTexture> rt0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, RT_W, RT_H, 1,
                                    MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    id<MTLTexture> rt1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, RT_W, RT_H, 1,
                                    MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt0;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.05, 1.0);
    rpd.colorAttachments[1].texture = rt1;
    rpd.colorAttachments[1].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[1].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.20, 0.10, 0.05, 1.0);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    [enc setRenderPipelineState:rps];
    [enc setCullMode:MTLCullModeNone];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    uint8_t *img0 = (uint8_t *)malloc((size_t)RT_W * RT_H * 4u);
    uint8_t *img1 = (uint8_t *)malloc((size_t)RT_W * RT_H * 4u);
    read_tex_rgba8(q, rt0, RT_W, RT_H, img0);
    read_tex_rgba8(q, rt1, RT_W, RT_H, img1);
    BOOL ok = write_bin_and_record(records, outDir, @"C06_RT0", @"c06_mrt_rt0.bin",
                                   @"render_rgba8", RT_W, RT_H, @"RGBA8Unorm",
                                   img0, (size_t)RT_W * RT_H * 4u,
                                   @{@"metallib": @"c02_c08_c10_core.metallib",
                                     @"vs": @"vs_pos_col", @"fs": @"fs_mrt2"});
    ok &= write_bin_and_record(records, outDir, @"C06_RT1", @"c06_mrt_rt1.bin",
                               @"render_rgba8", RT_W, RT_H, @"RGBA8Unorm",
                               img1, (size_t)RT_W * RT_H * 4u,
                               @{@"metallib": @"c02_c08_c10_core.metallib",
                                 @"vs": @"vs_pos_col", @"fs": @"fs_mrt2"});
    free(img1);
    free(img0);
    [rt1 release];
    [rt0 release];
    [vb release];
    [rps release];
    return ok;
}

static BOOL run_c07(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> coreLib,
                    NSString *outDir, NSMutableArray *records) {
    MTLVertexDescriptor *vd = [[MTLVertexDescriptor alloc] init];
    vd.attributes[0].format = MTLVertexFormatFloat4;
    vd.attributes[0].offset = 0;
    vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatFloat4;
    vd.attributes[1].offset = 0;
    vd.attributes[1].bufferIndex = 1;
    vd.attributes[2].format = MTLVertexFormatFloat4;
    vd.attributes[2].offset = 16;
    vd.attributes[2].bufferIndex = 1;
    vd.layouts[0].stride = 16;
    vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
    vd.layouts[1].stride = sizeof(InstVtx);
    vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
    vd.layouts[1].stepRate = 1;

    NSError *err = nil;
    id<MTLRenderPipelineState> rps = make_rps(dev, coreLib, @"vs_instanced", @"fs_col", vd,
                                              MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                              MTLPixelFormatInvalid, 1, NO, NO, &err);
    [vd release];
    if (!rps) return NO;

    float v_pos[4][4] = {
        {-0.22f,  0.22f, 0.5f, 1.0f}, {0.22f,  0.22f, 0.5f, 1.0f},
        { 0.22f, -0.22f, 0.5f, 1.0f}, {-0.22f, -0.22f, 0.5f, 1.0f},
    };
    uint16_t indices[6] = {0u, 1u, 2u, 0u, 2u, 3u};
    InstVtx insts[4] = {
        {-0.5f,  0.5f, 0, 0, 1.0f, 0.1f, 0.1f, 1.0f},
        { 0.5f,  0.5f, 0, 0, 0.1f, 1.0f, 0.1f, 1.0f},
        {-0.5f, -0.5f, 0, 0, 0.1f, 0.2f, 1.0f, 1.0f},
        { 0.5f, -0.5f, 0, 0, 1.0f, 0.9f, 0.1f, 1.0f},
    };
    id<MTLBuffer> vb0 = [dev newBufferWithBytes:v_pos length:sizeof(v_pos) options:MTLResourceStorageModeShared];
    id<MTLBuffer> vb1 = [dev newBufferWithBytes:insts length:sizeof(insts) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibo = [dev newBufferWithBytes:indices length:sizeof(indices) options:MTLResourceStorageModeShared];
    id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, RT_W, RT_H, 1,
                                   MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.08, 0.12, 1.0);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    [enc setRenderPipelineState:rps];
    [enc setCullMode:MTLCullModeNone];
    [enc setVertexBuffer:vb0 offset:0 atIndex:0];
    [enc setVertexBuffer:vb1 offset:0 atIndex:1];
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                    indexCount:6
                     indexType:MTLIndexTypeUInt16
                   indexBuffer:ibo
             indexBufferOffset:0
                 instanceCount:4];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    uint8_t *img = (uint8_t *)malloc((size_t)RT_W * RT_H * 4u);
    read_tex_rgba8(q, rt, RT_W, RT_H, img);
    BOOL ok = write_bin_and_record(records, outDir, @"C07", @"c07_indexed_instanced.bin",
                                   @"render_rgba8", RT_W, RT_H, @"RGBA8Unorm",
                                   img, (size_t)RT_W * RT_H * 4u,
                                   @{@"metallib": @"c02_c08_c10_core.metallib",
                                     @"vs": @"vs_instanced", @"fs": @"fs_col"});
    free(img);
    [rt release];
    [ibo release];
    [vb1 release];
    [vb0 release];
    [rps release];
    return ok;
}

static BOOL run_c08(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> coreLib,
                    NSString *outDir, NSMutableArray *records) {
    MTLVertexDescriptor *vd = make_vd_pos_a();
    NSError *err = nil;
    id<MTLRenderPipelineState> rps = make_rps(dev, coreLib, @"vs_pos_uv", @"fs_tex_lod", vd,
                                              MTLPixelFormatRGBA8Unorm_sRGB, MTLPixelFormatInvalid,
                                              MTLPixelFormatInvalid, 1, NO, NO, &err);
    [vd release];
    if (!rps) return NO;

    const uint32_t SRC_W = 64u, SRC_H = 64u;
    const uint8_t mip_cols[3][4] = {
        {240u, 80u, 40u, 255u}, {40u, 220u, 140u, 255u}, {50u, 100u, 240u, 255u},
    };
    uint32_t stg_off[3] = {0u, 64u * 64u * 4u, (64u * 64u + 32u * 32u) * 4u};
    size_t stg_bytes = (64u * 64u + 32u * 32u + 16u * 16u) * 4u;
    id<MTLBuffer> stg = [dev newBufferWithLength:stg_bytes options:MTLResourceStorageModeShared];
    uint8_t *sp = (uint8_t *)[stg contents];
    for (uint32_t m = 0; m < 3; m++) {
        uint32_t mw = SRC_W >> m;
        for (uint32_t p = 0; p < mw * mw; p++) {
            memcpy(sp + stg_off[m] + (size_t)p * 4u, mip_cols[m], 4u);
        }
    }

    id<MTLTexture> srcTex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm_sRGB, SRC_W, SRC_H, 3,
                                       MTLTextureUsageShaderRead);
    id<MTLTexture> rtTex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm_sRGB, RT_W, RT_H, 1,
                                      MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    id<MTLTexture> outTex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm_sRGB, RT_W, RT_H, 1,
                                       MTLTextureUsageShaderRead);

    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
    sd.minFilter = MTLSamplerMinMagFilterNearest;
    sd.magFilter = MTLSamplerMinMagFilterNearest;
    sd.mipFilter = MTLSamplerMipFilterNearest;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.lodMaxClamp = 3.0f;
    id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
    [sd release];

    CpuVtx q0[4] = {
        {-1.00f, -1, 0.5f, 1, {0.5f, 0.5f, 0.0f, 1}, {0}, {0}},
        {-0.33f, -1, 0.5f, 1, {0.5f, 0.5f, 0.0f, 1}, {0}, {0}},
        {-0.33f,  1, 0.5f, 1, {0.5f, 0.5f, 0.0f, 1}, {0}, {0}},
        {-1.00f,  1, 0.5f, 1, {0.5f, 0.5f, 0.0f, 1}, {0}, {0}},
    };
    CpuVtx q1[4] = {
        {-0.33f, -1, 0.5f, 1, {0.5f, 0.5f, 1.0f, 1}, {0}, {0}},
        { 0.33f, -1, 0.5f, 1, {0.5f, 0.5f, 1.0f, 1}, {0}, {0}},
        { 0.33f,  1, 0.5f, 1, {0.5f, 0.5f, 1.0f, 1}, {0}, {0}},
        {-0.33f,  1, 0.5f, 1, {0.5f, 0.5f, 1.0f, 1}, {0}, {0}},
    };
    CpuVtx q2[4] = {
        { 0.33f, -1, 0.5f, 1, {0.5f, 0.5f, 2.0f, 1}, {0}, {0}},
        { 1.00f, -1, 0.5f, 1, {0.5f, 0.5f, 2.0f, 1}, {0}, {0}},
        { 1.00f,  1, 0.5f, 1, {0.5f, 0.5f, 2.0f, 1}, {0}, {0}},
        { 0.33f,  1, 0.5f, 1, {0.5f, 0.5f, 2.0f, 1}, {0}, {0}},
    };
    flip_vtx_y(q0, 4);
    flip_vtx_y(q1, 4);
    flip_vtx_y(q2, 4);
    CpuVtx allV[18] = {
        q0[0], q0[1], q0[2], q0[0], q0[2], q0[3],
        q1[0], q1[1], q1[2], q1[0], q1[2], q1[3],
        q2[0], q2[1], q2[2], q2[0], q2[2], q2[3],
    };
    id<MTLBuffer> vb = [dev newBufferWithBytes:allV length:sizeof(allV) options:MTLResourceStorageModeShared];

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> blit1 = [cb blitCommandEncoder];
    for (uint32_t m = 0; m < 3; m++) {
        uint32_t mw = SRC_W >> m;
        [blit1 copyFromBuffer:stg
                 sourceOffset:stg_off[m]
            sourceBytesPerRow:mw * 4u
          sourceBytesPerImage:mw * mw * 4u
                   sourceSize:MTLSizeMake(mw, mw, 1)
                    toTexture:srcTex
             destinationSlice:0
             destinationLevel:m
            destinationOrigin:MTLOriginMake(0, 0, 0)];
    }
    [blit1 endEncoding];

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rtTex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    [enc setRenderPipelineState:rps];
    [enc setCullMode:MTLCullModeNone];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    [enc setFragmentTexture:srcTex atIndex:0];
    [enc setFragmentSamplerState:smp atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:18];
    [enc endEncoding];

    id<MTLBlitCommandEncoder> blit2 = [cb blitCommandEncoder];
    [blit2 copyFromTexture:rtTex
               sourceSlice:0
               sourceLevel:0
              sourceOrigin:MTLOriginMake(0, 0, 0)
                sourceSize:MTLSizeMake(RT_W, RT_H, 1)
                 toTexture:outTex
          destinationSlice:0
          destinationLevel:0
         destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit2 endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    uint8_t *img = (uint8_t *)malloc((size_t)RT_W * RT_H * 4u);
    read_tex_rgba8(q, outTex, RT_W, RT_H, img);
    BOOL ok = write_bin_and_record(records, outDir, @"C08", @"c08_blit_srgb_mip.bin",
                                   @"render_rgba8", RT_W, RT_H, @"RGBA8Unorm_sRGB",
                                   img, (size_t)RT_W * RT_H * 4u,
                                   @{@"metallib": @"c02_c08_c10_core.metallib",
                                     @"vs": @"vs_pos_uv", @"fs": @"fs_tex_lod"});
    free(img);
    [vb release];
    [smp release];
    [outTex release];
    [rtTex release];
    [srcTex release];
    [stg release];
    [rps release];
    return ok;
}

static BOOL run_c09(id<MTLDevice> dev, id<MTLCommandQueue> q, NSString *libDir,
                    NSString *outDir, NSMutableArray *records) {
    id<MTLLibrary> lib = load_metallib(dev, libDir, @"c09_blur.metallib");
    if (!lib) return NO;
    NSError *err = nil;
    id<MTLRenderPipelineState> rps = make_rps(dev, lib, @"vs_fullscreen_tri", @"fs_separable_blur9",
                                              nil, MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                              MTLPixelFormatInvalid, 1, NO, NO, &err);
    [lib release];
    if (!rps) return NO;

    uint8_t *srcPx = (uint8_t *)malloc((size_t)RT_W * RT_H * 4u);
    for (uint32_t y = 0; y < RT_H; y++) {
        for (uint32_t x = 0; x < RT_W; x++) {
            uint8_t *p = srcPx + ((size_t)y * RT_W + x) * 4u;
            bool inBox1 = (x >= 20 && x < 60 && y >= 24 && y < 64);
            bool inBox2 = (x >= 68 && x < 108 && y >= 64 && y < 104);
            bool checker = (((x / 16u) + (y / 16u)) & 1u) != 0u;
            if (inBox1) {
                p[0] = 245; p[1] = 60; p[2] = 40; p[3] = 255;
            } else if (inBox2) {
                p[0] = 40; p[1] = 230; p[2] = 170; p[3] = 255;
            } else if (checker) {
                p[0] = 210; p[1] = 210; p[2] = 235; p[3] = 255;
            } else {
                p[0] = 30; p[1] = 35; p[2] = 55; p[3] = 255;
            }
        }
    }
    id<MTLTexture> srcTex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, RT_W, RT_H, 1, MTLTextureUsageShaderRead);
    [srcTex replaceRegion:MTLRegionMake2D(0, 0, RT_W, RT_H) mipmapLevel:0 withBytes:srcPx bytesPerRow:RT_W * 4u];
    free(srcPx);

    id<MTLTexture> tmpTex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, RT_W, RT_H, 1,
                                       MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    id<MTLTexture> dstTex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, RT_W, RT_H, 1,
                                       MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);

    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
    [sd release];

    id<MTLCommandBuffer> cb = [q commandBuffer];
    // Pass 1: horizontal blur
    MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
    rp1.colorAttachments[0].texture = tmpTex;
    rp1.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc1 = [cb renderCommandEncoderWithDescriptor:rp1];
    [enc1 setRenderPipelineState:rps];
    [enc1 setFragmentTexture:srcTex atIndex:0];
    [enc1 setFragmentSamplerState:smp atIndex:0];
    BlurParams bpH = {{1.0f / (float)RT_W, 0.0f}};
    [enc1 setFragmentBytes:&bpH length:sizeof(bpH) atIndex:0];
    [enc1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc1 endEncoding];

    // Pass 2: vertical blur
    MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
    rp2.colorAttachments[0].texture = dstTex;
    rp2.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc2 = [cb renderCommandEncoderWithDescriptor:rp2];
    [enc2 setRenderPipelineState:rps];
    [enc2 setFragmentTexture:tmpTex atIndex:0];
    [enc2 setFragmentSamplerState:smp atIndex:0];
    BlurParams bpV = {{0.0f, 1.0f / (float)RT_H}};
    [enc2 setFragmentBytes:&bpV length:sizeof(bpV) atIndex:0];
    [enc2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc2 endEncoding];

    [cb commit];
    [cb waitUntilCompleted];

    uint8_t *img = (uint8_t *)malloc((size_t)RT_W * RT_H * 4u);
    read_tex_rgba8(q, dstTex, RT_W, RT_H, img);
    BOOL ok = write_bin_and_record(records, outDir, @"C09", @"c09_separable_blur.bin",
                                   @"render_rgba8", RT_W, RT_H, @"RGBA8Unorm",
                                   img, (size_t)RT_W * RT_H * 4u,
                                   @{@"metallib": @"c09_blur.metallib",
                                     @"vs": @"vs_fullscreen_tri", @"fs": @"fs_separable_blur9"});
    free(img);
    [smp release];
    [dstTex release];
    [tmpTex release];
    [srcTex release];
    [rps release];
    return ok;
}

static BOOL run_c10(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> coreLib,
                    NSString *outDir, NSMutableArray *records) {
    MTLVertexDescriptor *vd = [[MTLVertexDescriptor alloc] init];
    for (NSUInteger i = 0; i < 4; i++) {
        vd.attributes[i].format = MTLVertexFormatFloat4;
        vd.attributes[i].offset = i * 16u;
        vd.attributes[i].bufferIndex = 0;
    }
    vd.layouts[0].stride = sizeof(CpuVtx);
    vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;

    NSError *err = nil;
    id<MTLRenderPipelineState> rps = make_rps(dev, coreLib, @"vs_ui_quad", @"fs_sdf_rounded_rect", vd,
                                              MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                              MTLPixelFormatInvalid, 1, YES, YES, &err);
    [vd release];
    if (!rps) return NO;

    CpuVtx q0[4] = {
        {-0.8125f, -0.75f, 0.5f, 1, {0, 0, 0, 0}, {52.0f, 48.0f, 18.0f, 1.2f}, {0.15f, 0.35f, 0.75f, 0.95f}},
        { 0.8125f, -0.75f, 0.5f, 1, {1, 0, 0, 0}, {52.0f, 48.0f, 18.0f, 1.2f}, {0.15f, 0.35f, 0.75f, 0.95f}},
        { 0.8125f,  0.75f, 0.5f, 1, {1, 1, 0, 0}, {52.0f, 48.0f, 18.0f, 1.2f}, {0.15f, 0.35f, 0.75f, 0.95f}},
        {-0.8125f,  0.75f, 0.5f, 1, {0, 1, 0, 0}, {52.0f, 48.0f, 18.0f, 1.2f}, {0.15f, 0.35f, 0.75f, 0.95f}},
    };
    CpuVtx q1[4] = {
        {-0.5625f, -0.3125f, 0.5f, 1, {0, 0, 0, 0}, {36.0f, 20.0f, 20.0f, 1.0f}, {0.98f, 0.45f, 0.18f, 0.85f}},
        { 0.5625f, -0.3125f, 0.5f, 1, {1, 0, 0, 0}, {36.0f, 20.0f, 20.0f, 1.0f}, {0.98f, 0.45f, 0.18f, 0.85f}},
        { 0.5625f,  0.3125f, 0.5f, 1, {1, 1, 0, 0}, {36.0f, 20.0f, 20.0f, 1.0f}, {0.98f, 0.45f, 0.18f, 0.85f}},
        {-0.5625f,  0.3125f, 0.5f, 1, {0, 1, 0, 0}, {36.0f, 20.0f, 20.0f, 1.0f}, {0.98f, 0.45f, 0.18f, 0.85f}},
    };
    flip_vtx_y(q0, 4);
    flip_vtx_y(q1, 4);
    CpuVtx allV[12] = {q0[0], q0[1], q0[2], q0[0], q0[2], q0[3],
                       q1[0], q1[1], q1[2], q1[0], q1[2], q1[3]};
    id<MTLBuffer> vb = [dev newBufferWithBytes:allV length:sizeof(allV) options:MTLResourceStorageModeShared];
    id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, RT_W, RT_H, 1,
                                   MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.85, 0.88, 0.92, 1.0);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    [enc setRenderPipelineState:rps];
    [enc setCullMode:MTLCullModeNone];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    uint8_t *img = (uint8_t *)malloc((size_t)RT_W * RT_H * 4u);
    read_tex_rgba8(q, rt, RT_W, RT_H, img);
    BOOL ok = write_bin_and_record(records, outDir, @"C10", @"c10_sdf_rounded_rect.bin",
                                   @"render_rgba8", RT_W, RT_H, @"RGBA8Unorm",
                                   img, (size_t)RT_W * RT_H * 4u,
                                   @{@"metallib": @"c02_c08_c10_core.metallib",
                                     @"vs": @"vs_ui_quad", @"fs": @"fs_sdf_rounded_rect"});
    free(img);
    [rt release];
    [vb release];
    [rps release];
    return ok;
}

static BOOL run_c11(id<MTLDevice> dev, id<MTLCommandQueue> q, NSString *libDir,
                    NSString *outDir, NSMutableArray *records) {
    id<MTLLibrary> lib = load_metallib(dev, libDir, @"c11_msaa.metallib");
    if (!lib) return NO;

    MTLVertexDescriptor *vd = [[MTLVertexDescriptor alloc] init];
    vd.attributes[0].format = MTLVertexFormatFloat4;
    vd.attributes[0].offset = 0;
    vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatFloat4;
    vd.attributes[1].offset = 16;
    vd.attributes[1].bufferIndex = 0;
    vd.layouts[0].stride = sizeof(VtxPosA);
    vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;

    NSError *err = nil;
    id<MTLRenderPipelineState> rpsDraw = make_rps(dev, lib, @"vs_msaa", @"fs_msaa", vd,
                                                  MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                                  MTLPixelFormatInvalid, 4, NO, NO, &err);
    [vd release];
    id<MTLRenderPipelineState> rpsResolve = make_rps(dev, lib, @"vs_msaa_resolve", @"fs_msaa_resolve", nil,
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                                     MTLPixelFormatInvalid, 1, NO, NO, &err);
    [lib release];
    if (!rpsDraw || !rpsResolve) return NO;

    MTLTextureDescriptor *msDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:RT_W
                                                                                     height:RT_H
                                                                                  mipmapped:NO];
    msDesc.textureType = MTLTextureType2DMultisample;
    msDesc.sampleCount = 4;
    msDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    msDesc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> msTex = [dev newTextureWithDescriptor:msDesc];

    id<MTLTexture> hwResolveTex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, RT_W, RT_H, 1,
                                             MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    id<MTLTexture> shResolveTex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, RT_W, RT_H, 1,
                                             MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);

    VtxPosA verts[6] = {
        {{-0.85f, -0.70f, 0.5f, 1}, {1.0f, 0.25f, 0.15f, 1}},
        {{ 0.82f, -0.35f, 0.5f, 1}, {0.95f, 0.85f, 0.15f, 1}},
        {{-0.15f,  0.88f, 0.5f, 1}, {0.15f, 0.70f, 1.0f, 1}},
        {{-0.75f,  0.65f, 0.5f, 1}, {0.20f, 0.95f, 0.45f, 1}},
        {{ 0.78f,  0.72f, 0.5f, 1}, {0.90f, 0.20f, 0.85f, 1}},
        {{ 0.10f, -0.82f, 0.5f, 1}, {0.20f, 0.85f, 0.95f, 1}},
    };
    id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];

    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
    rp1.colorAttachments[0].texture = msTex;
    rp1.colorAttachments[0].resolveTexture = hwResolveTex;
    rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp1.colorAttachments[0].storeAction = MTLStoreActionStoreAndMultisampleResolve;
    rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.10, 0.12, 0.16, 1.0);

    id<MTLRenderCommandEncoder> enc1 = [cb renderCommandEncoderWithDescriptor:rp1];
    [enc1 setRenderPipelineState:rpsDraw];
    [enc1 setCullMode:MTLCullModeNone];
    [enc1 setVertexBuffer:vb offset:0 atIndex:0];
    [enc1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc1 endEncoding];

    MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
    rp2.colorAttachments[0].texture = shResolveTex;
    rp2.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc2 = [cb renderCommandEncoderWithDescriptor:rp2];
    [enc2 setRenderPipelineState:rpsResolve];
    [enc2 setFragmentTexture:msTex atIndex:0];
    [enc2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc2 endEncoding];

    [cb commit];
    [cb waitUntilCompleted];

    uint8_t *imgHW = (uint8_t *)malloc((size_t)RT_W * RT_H * 4u);
    uint8_t *imgSH = (uint8_t *)malloc((size_t)RT_W * RT_H * 4u);
    read_tex_rgba8(q, hwResolveTex, RT_W, RT_H, imgHW);
    read_tex_rgba8(q, shResolveTex, RT_W, RT_H, imgSH);
    BOOL ok = write_bin_and_record(records, outDir, @"C11", @"c11_msaa4x_resolve.bin",
                                   @"render_rgba8", RT_W, RT_H, @"RGBA8Unorm",
                                   imgHW, (size_t)RT_W * RT_H * 4u,
                                   @{@"metallib": @"c11_msaa.metallib",
                                     @"vs": @"vs_msaa", @"fs": @"fs_msaa", @"samples": @4});
    ok &= write_bin_and_record(records, outDir, @"C11_SHADER_RESOLVE", @"c11_msaa4x_shader_resolve.bin",
                               @"render_rgba8", RT_W, RT_H, @"RGBA8Unorm",
                               imgSH, (size_t)RT_W * RT_H * 4u,
                               @{@"metallib": @"c11_msaa.metallib",
                                 @"vs": @"vs_msaa_resolve", @"fs": @"fs_msaa_resolve", @"samples": @4});
    free(imgSH);
    free(imgHW);
    [vb release];
    [shResolveTex release];
    [hwResolveTex release];
    [msTex release];
    [rpsResolve release];
    [rpsDraw release];
    return ok;
}

static BOOL run_c12(id<MTLDevice> dev, id<MTLCommandQueue> q, NSString *libDir,
                    NSString *outDir, NSMutableArray *records) {
    id<MTLLibrary> lib = load_metallib(dev, libDir, @"c12_fbfetch_bindless.metallib");
    if (!lib) return NO;

    MTLVertexDescriptor *vd = [[MTLVertexDescriptor alloc] init];
    vd.attributes[0].format = MTLVertexFormatFloat4;
    vd.attributes[0].offset = 0;
    vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatFloat4;
    vd.attributes[1].offset = 16;
    vd.attributes[1].bufferIndex = 0;
    vd.layouts[0].stride = sizeof(VtxPosA);
    vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;

    id<MTLFunction> fsBind = [lib newFunctionWithName:@"fs_c12_bindless"];
    id<MTLArgumentEncoder> argEnc = [fsBind newArgumentEncoderWithBufferIndex:0];
    [fsBind release];

    NSError *err = nil;
    id<MTLRenderPipelineState> rpsBindless = make_rps(dev, lib, @"vs_c12", @"fs_c12_bindless", vd,
                                                      MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                                      MTLPixelFormatInvalid, 1, NO, NO, &err);
    id<MTLRenderPipelineState> rpsFBFetch = make_rps(dev, lib, @"vs_c12", @"fs_c12_fbfetch", vd,
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                                     MTLPixelFormatInvalid, 1, NO, NO, &err);
    [vd release];
    [lib release];
    if (!rpsBindless || !rpsFBFetch || !argEnc) return NO;

    const uint32_t TW = 32u, TH = 32u;
    uint8_t *px0 = (uint8_t *)malloc((size_t)TW * TH * 4u);
    uint8_t *px1 = (uint8_t *)malloc((size_t)TW * TH * 4u);
    for (uint32_t y = 0; y < TH; y++) {
        for (uint32_t x = 0; x < TW; x++) {
            uint8_t *a = px0 + ((size_t)y * TW + x) * 4u;
            uint8_t *b = px1 + ((size_t)y * TW + x) * 4u;
            a[0] = (uint8_t)(x * 8u);
            a[1] = (uint8_t)(y * 8u);
            a[2] = 180u;
            a[3] = 255u;
            bool chk = (((x / 4u) + (y / 4u)) & 1u) != 0u;
            b[0] = chk ? 240u : 30u;
            b[1] = chk ? 120u : 200u;
            b[2] = chk ? 40u : 230u;
            b[3] = 255u;
        }
    }
    id<MTLTexture> tex0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, TW, TH, 1, MTLTextureUsageShaderRead);
    id<MTLTexture> tex1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, TW, TH, 1, MTLTextureUsageShaderRead);
    [tex0 replaceRegion:MTLRegionMake2D(0, 0, TW, TH) mipmapLevel:0 withBytes:px0 bytesPerRow:TW * 4u];
    [tex1 replaceRegion:MTLRegionMake2D(0, 0, TW, TH) mipmapLevel:0 withBytes:px1 bytesPerRow:TW * 4u];
    free(px1);
    free(px0);

    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.sAddressMode = MTLSamplerAddressModeRepeat;
    sd.tAddressMode = MTLSamplerAddressModeRepeat;
    sd.supportArgumentBuffers = YES;
    id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
    [sd release];

    float tint[4] = {1.0f, 0.95f, 0.90f, 1.0f};
    id<MTLBuffer> tintBuf = [dev newBufferWithBytes:tint length:sizeof(tint) options:MTLResourceStorageModeShared];
    id<MTLBuffer> argBuf = [dev newBufferWithLength:[argEnc encodedLength] options:MTLResourceStorageModeShared];
    [argEnc setArgumentBuffer:argBuf offset:0];
    [argEnc setTexture:tex0 atIndex:0];
    [argEnc setTexture:tex1 atIndex:1];
    [argEnc setSamplerState:smp atIndex:2];
    [argEnc setBuffer:tintBuf offset:0 atIndex:3];

    VtxPosA quad[6] = {
        {{-1, -1, 0.5f, 1}, {0, 1, 0, 0}},
        {{ 1, -1, 0.5f, 1}, {1, 1, 0, 0}},
        {{ 1,  1, 0.5f, 1}, {1, 0, 0, 0}},
        {{-1, -1, 0.5f, 1}, {0, 1, 0, 0}},
        {{ 1,  1, 0.5f, 1}, {1, 0, 0, 0}},
        {{-1,  1, 0.5f, 1}, {0, 0, 0, 0}},
    };
    id<MTLBuffer> vb = [dev newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];
    id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, RT_W, RT_H, 1,
                                   MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    [enc setCullMode:MTLCullModeNone];
    [enc setVertexBuffer:vb offset:0 atIndex:0];

    [enc setRenderPipelineState:rpsBindless];
    [enc useResource:tex0 usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
    [enc useResource:tex1 usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
    [enc useResource:tintBuf usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
    [enc setFragmentBuffer:argBuf offset:0 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

    [enc setRenderPipelineState:rpsFBFetch];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    uint8_t *img = (uint8_t *)malloc((size_t)RT_W * RT_H * 4u);
    read_tex_rgba8(q, rt, RT_W, RT_H, img);
    BOOL ok = write_bin_and_record(records, outDir, @"C12", @"c12_fbfetch_bindless.bin",
                                   @"render_rgba8", RT_W, RT_H, @"RGBA8Unorm",
                                   img, (size_t)RT_W * RT_H * 4u,
                                   @{@"metallib": @"c12_fbfetch_bindless.metallib",
                                     @"vs": @"vs_c12",
                                     @"fs_pass1": @"fs_c12_bindless",
                                     @"fs_pass2": @"fs_c12_fbfetch"});
    free(img);
    [rt release];
    [vb release];
    [argBuf release];
    [tintBuf release];
    [smp release];
    [tex1 release];
    [tex0 release];
    [argEnc release];
    [rpsFBFetch release];
    [rpsBindless release];
    return ok;
}

static uint32_t xorshift32(uint32_t *state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static BOOL run_fc10(id<MTLDevice> dev, id<MTLCommandQueue> q, NSString *libDir,
                     NSString *outDir, NSMutableArray *records) {
    id<MTLLibrary> lib = load_metallib(dev, libDir, @"fc10_super.metallib");
    if (!lib) return NO;

    const uint32_t nElems = 256u;
    size_t cBufBytes = (size_t)nElems * sizeof(ElemU32F32);
    id<MTLBuffer> src = [dev newBufferWithLength:cBufBytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> dst = [dev newBufferWithLength:cBufBytes options:MTLResourceStorageModeShared];
    ElemU32F32 *inp = (ElemU32F32 *)[src contents];
    for (uint32_t i = 0; i < nElems; i++) {
        inp[i].u_val = 0x24681357u ^ (i * 0x9e3779b1u);
        inp[i].f_val = (float)((int32_t)(i % 64u) - 32) * 0.375f;
    }

    const uint32_t fragW = 64u, fragH = 64u;
    id<MTLTexture> fragRT = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, fragW, fragH, 1,
                                       MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    uint8_t *fragImg = (uint8_t *)malloc((size_t)fragW * fragH * 4u);

    uint32_t rng = 0x5EED2026u;
    BOOL ok = YES;
    for (uint32_t c = 0; c < gFc10Count; c++) {
        bool b0 = (xorshift32(&rng) & 1u) != 0u;
        bool b1 = (xorshift32(&rng) & 1u) != 0u;
        bool b2 = (xorshift32(&rng) & 1u) != 0u;
        bool define_b3 = (c % 4u) != 0u;
        bool b3 = (xorshift32(&rng) & 1u) != 0u;
        uint32_t u0 = xorshift32(&rng) & 0xffu;
        uint32_t u1 = 1u + (xorshift32(&rng) % 4u);
        uint32_t u2 = xorshift32(&rng);
        float f0 = 0.25f + (float)(xorshift32(&rng) % 16u) * 0.25f;
        float f1 = -2.0f + (float)(xorshift32(&rng) % 17u) * 0.25f;
        float f2 = (float)(xorshift32(&rng) % 101u) * 0.01f;

        MTLFunctionConstantValues *fcv = [[MTLFunctionConstantValues alloc] init];
        [fcv setConstantValue:&b0 type:MTLDataTypeBool atIndex:0];
        [fcv setConstantValue:&b1 type:MTLDataTypeBool atIndex:1];
        [fcv setConstantValue:&b2 type:MTLDataTypeBool atIndex:2];
        if (define_b3) {
            [fcv setConstantValue:&b3 type:MTLDataTypeBool atIndex:3];
        }
        [fcv setConstantValue:&u0 type:MTLDataTypeUInt atIndex:4];
        [fcv setConstantValue:&u1 type:MTLDataTypeUInt atIndex:5];
        [fcv setConstantValue:&u2 type:MTLDataTypeUInt atIndex:6];
        [fcv setConstantValue:&f0 type:MTLDataTypeFloat atIndex:7];
        [fcv setConstantValue:&f1 type:MTLDataTypeFloat atIndex:8];
        [fcv setConstantValue:&f2 type:MTLDataTypeFloat atIndex:9];

        NSError *err = nil;
        id<MTLFunction> kFn = [lib newFunctionWithName:@"fc10_compute" constantValues:fcv error:&err];
        id<MTLComputePipelineState> cps = kFn ? [dev newComputePipelineStateWithFunction:kFn error:&err] : nil;
        if (!cps) {
            fprintf(stderr, "ERROR fc10_compute combo %u: %s\n", c, [[err localizedDescription] UTF8String]);
            [kFn release];
            [fcv release];
            ok = NO;
            break;
        }

        memset([dst contents], 0xEE, cBufBytes);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps];
        [enc setBuffer:src offset:0 atIndex:0];
        [enc setBuffer:dst offset:0 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(nElems / 64u, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        [cps release];
        [kFn release];

        NSMutableDictionary *fcMap = [NSMutableDictionary dictionaryWithDictionary:@{
            @"0": @(b0), @"1": @(b1), @"2": @(b2),
            @"4": @(u0), @"5": @(u1), @"6": @(u2),
            @"7": @(f0), @"8": @(f1), @"9": @(f2),
        }];
        if (define_b3) {
            fcMap[@"3"] = @(b3);
        }

        NSString *cid = [NSString stringWithFormat:@"fc10_compute_%02u", c];
        NSString *cfn = [NSString stringWithFormat:@"fc10_compute_%02u.bin", c];
        ok &= write_bin_and_record(records, outDir, cid, cfn,
                                   @"compute_ssbo_u32_f32", nElems, 1u, @"u32_f32_pair",
                                   [dst contents], cBufBytes,
                                   @{@"metallib": @"fc10_super.metallib",
                                     @"entry": @"fc10_compute",
                                     @"combo_index": @(c),
                                     @"function_constants": fcMap});

        id<MTLFunction> vsFn = [lib newFunctionWithName:@"vs_fc10_quad"];
        id<MTLFunction> fsFn = [lib newFunctionWithName:@"fs_fc10_frag" constantValues:fcv error:&err];
        MTLRenderPipelineDescriptor *rpdDesc = [[MTLRenderPipelineDescriptor alloc] init];
        rpdDesc.vertexFunction = vsFn;
        rpdDesc.fragmentFunction = fsFn;
        rpdDesc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> rps = (vsFn && fsFn)
                                             ? [dev newRenderPipelineStateWithDescriptor:rpdDesc error:&err]
                                             : nil;
        [rpdDesc release];
        [vsFn release];
        [fsFn release];
        [fcv release];
        if (!rps) {
            fprintf(stderr, "ERROR fc10_frag combo %u: %s\n", c, [[err localizedDescription] UTF8String]);
            ok = NO;
            break;
        }

        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = fragRT;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        id<MTLCommandBuffer> cb2 = [q commandBuffer];
        id<MTLRenderCommandEncoder> renc = [cb2 renderCommandEncoderWithDescriptor:rpd];
        [renc setRenderPipelineState:rps];
        [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [renc endEncoding];
        [cb2 commit];
        [cb2 waitUntilCompleted];
        [rps release];

        read_tex_rgba8(q, fragRT, fragW, fragH, fragImg);
        NSString *fid = [NSString stringWithFormat:@"fc10_frag_%02u", c];
        NSString *ffn = [NSString stringWithFormat:@"fc10_frag_%02u.bin", c];
        ok &= write_bin_and_record(records, outDir, fid, ffn,
                                   @"render_rgba8", fragW, fragH, @"RGBA8Unorm",
                                   fragImg, (size_t)fragW * fragH * 4u,
                                   @{@"metallib": @"fc10_super.metallib",
                                     @"vs": @"vs_fc10_quad",
                                     @"fs": @"fs_fc10_frag",
                                     @"combo_index": @(c),
                                     @"function_constants": fcMap});
    }

    free(fragImg);
    [fragRT release];
    [dst release];
    [src release];
    [lib release];
    return ok;
}

static MTLPixelFormat mspec_mtl_pixel_format(uint32_t fmt, uint32_t *outBpp) {
    switch (fmt) {
    case 1u:  *outBpp = 1u;  return MTLPixelFormatR8Unorm;
    case 2u:  *outBpp = 1u;  return MTLPixelFormatR8Snorm;
    case 3u:  *outBpp = 1u;  return MTLPixelFormatR8Uint;
    case 4u:  *outBpp = 2u;  return MTLPixelFormatRG8Unorm;
    case 6u:  *outBpp = 4u;  return MTLPixelFormatRGBA8Unorm_sRGB;
    case 7u:  *outBpp = 4u;  return MTLPixelFormatBGRA8Unorm;
    case 8u:  *outBpp = 4u;  return MTLPixelFormatBGRA8Unorm_sRGB;
    case 9u:  *outBpp = 4u;  return MTLPixelFormatRGB10A2Unorm;
    case 10u: *outBpp = 8u;  return MTLPixelFormatRGBA16Float;
    case 11u: *outBpp = 4u;  return MTLPixelFormatR32Float;
    case 12u: *outBpp = 8u;  return MTLPixelFormatRG32Float;
    case 14u: *outBpp = 16u; return MTLPixelFormatRGBA32Float;
    case 15u: *outBpp = 4u;  return MTLPixelFormatR32Uint;
    case 16u: *outBpp = 16u; return MTLPixelFormatRGBA32Uint;
    case 5u:
    default:  *outBpp = 4u;  return MTLPixelFormatRGBA8Unorm;
    }
}

static MTLSamplerAddressMode mspec_addr_mode(uint8_t wrap) {
    switch (wrap) {
    case 0u: return MTLSamplerAddressModeRepeat;
    case 2u: return MTLSamplerAddressModeMirrorRepeat;
    case 3u: return MTLSamplerAddressModeClampToZero;
    case 1u:
    default: return MTLSamplerAddressModeClampToEdge;
    }
}

static id<MTLSamplerState> mspec_make_sampler(id<MTLDevice> dev, const struct m2a_pack_sampler *s) {
    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
    sd.minFilter = s->min_linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    sd.magFilter = s->mag_linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    if (s->mip_filter == 2u) {
        sd.mipFilter = MTLSamplerMipFilterLinear;
    } else if (s->mip_filter == 1u) {
        sd.mipFilter = MTLSamplerMipFilterNearest;
    } else {
        sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
    }
    sd.sAddressMode = mspec_addr_mode(s->wrap_s);
    sd.tAddressMode = mspec_addr_mode(s->wrap_t);
    sd.normalizedCoordinates = (s->pixel_coord == 0u) ? YES : NO;
    if (sd.normalizedCoordinates && s->max_lod > 0.0f) {
        sd.lodMaxClamp = s->max_lod;
    }
    id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
    [sd release];
    return smp;
}

static id<MTLLibrary> mspec_get_lib(id<MTLDevice> dev, NSString *libDir,
                                    NSMutableDictionary *cache, const char *cname) {
    if (!cname || !cname[0]) return nil;
    NSString *key = [NSString stringWithUTF8String:cname];
    id<MTLLibrary> lib = cache[key];
    if (lib) return lib;
    NSString *path = [key isAbsolutePath] ? key : [libDir stringByAppendingPathComponent:key];
    NSError *err = nil;
    lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:path] error:&err];
    if (!lib) {
        fprintf(stderr, "ERROR loading library %s: %s\n",
                [path UTF8String], [[err localizedDescription] UTF8String]);
        return nil;
    }
    cache[key] = lib;
    [lib release];
    return lib;
}

static MTLFunctionConstantValues *mspec_build_fcv(const struct m2a_mspec_fc *fcs, uint32_t nfcs) {
    if (nfcs == 0u) return nil;
    MTLFunctionConstantValues *fcv = [[MTLFunctionConstantValues alloc] init];
    for (uint32_t i = 0u; i < nfcs; i++) {
        const struct m2a_mspec_fc *fc = &fcs[i];
        if (!fc->supplied) continue;
        switch (fc->type) {
        case M2A_MFC_BOOL: {
            uint8_t v = fc->bits_lo ? 1u : 0u;
            [fcv setConstantValue:&v type:MTLDataTypeBool atIndex:fc->index];
            break;
        }
        case M2A_MFC_UINT: {
            uint32_t v = (uint32_t)fc->bits_lo;
            [fcv setConstantValue:&v type:MTLDataTypeUInt atIndex:fc->index];
            break;
        }
        case M2A_MFC_INT: {
            int32_t v = (int32_t)fc->bits_lo;
            [fcv setConstantValue:&v type:MTLDataTypeInt atIndex:fc->index];
            break;
        }
        case M2A_MFC_FLOAT: {
            uint32_t v = (uint32_t)fc->bits_lo;
            [fcv setConstantValue:&v type:MTLDataTypeFloat atIndex:fc->index];
            break;
        }
        case M2A_MFC_HALF: {
            uint16_t v = (uint16_t)fc->bits_lo;
            [fcv setConstantValue:&v type:MTLDataTypeHalf atIndex:fc->index];
            break;
        }
        case M2A_MFC_UCHAR: {
            uint8_t v = (uint8_t)fc->bits_lo;
            [fcv setConstantValue:&v type:MTLDataTypeUChar atIndex:fc->index];
            break;
        }
        case M2A_MFC_USHORT: {
            uint16_t v = (uint16_t)fc->bits_lo;
            [fcv setConstantValue:&v type:MTLDataTypeUShort atIndex:fc->index];
            break;
        }
        case M2A_MFC_FLOAT2: {
            uint32_t v[2] = {(uint32_t)(fc->bits_lo & 0xffffffffu),
                             (uint32_t)(fc->bits_lo >> 32)};
            [fcv setConstantValue:v type:MTLDataTypeFloat2 atIndex:fc->index];
            break;
        }
        case M2A_MFC_FLOAT4: {
            uint64_t v[2] = {fc->bits_lo, fc->bits_hi};
            [fcv setConstantValue:v type:MTLDataTypeFloat4 atIndex:fc->index];
            break;
        }
        case M2A_MFC_UINT4: {
            uint64_t v[2] = {fc->bits_lo, fc->bits_hi};
            [fcv setConstantValue:v type:MTLDataTypeUInt4 atIndex:fc->index];
            break;
        }
        default:
            break;
        }
    }
    return fcv;
}

static BOOL run_batch_spec(id<MTLDevice> dev, id<MTLCommandQueue> q, NSString *libDir,
                           NSString *specPath, MacOutPack *pack) {
    NSData *data = [NSData dataWithContentsOfFile:specPath];
    if (!data || [data length] < sizeof(struct m2a_mspec_hdr)) {
        fprintf(stderr, "ERROR reading mspec: %s\n", [specPath UTF8String]);
        return NO;
    }
    const uint8_t *base = (const uint8_t *)[data bytes];
    size_t totalLen = [data length];
    const struct m2a_mspec_hdr *hdr = (const struct m2a_mspec_hdr *)base;
    if (hdr->magic != M2A_MSPEC_MAGIC || hdr->version != M2A_MSPEC_VERSION ||
        hdr->total_bytes > totalLen) {
        fprintf(stderr, "ERROR invalid mspec header\n");
        return NO;
    }
    const struct m2a_pack_tex *texSpecs =
        (const struct m2a_pack_tex *)(base + hdr->textures_offset);
    const struct m2a_pack_buf *bufSpecs =
        (const struct m2a_pack_buf *)(base + hdr->buffers_offset);
    const struct m2a_mspec_case *cases =
        (const struct m2a_mspec_case *)(base + hdr->cases_offset);
    const uint8_t *payload = base + hdr->payload_offset;

    NSMutableArray *roTextures = [NSMutableArray arrayWithCapacity:hdr->num_textures];
    for (uint32_t i = 0u; i < hdr->num_textures; i++) {
        uint32_t bpp = 4u;
        MTLPixelFormat fmt = mspec_mtl_pixel_format(texSpecs[i].format, &bpp);
        id<MTLTexture> tex = make_tex2d(dev, fmt, texSpecs[i].width, texSpecs[i].height,
                                        texSpecs[i].mip_levels ? texSpecs[i].mip_levels : 1u,
                                        MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        uint32_t mips = texSpecs[i].mip_levels ? texSpecs[i].mip_levels : 1u;
        for (uint32_t m = 0u; m < mips; m++) {
            uint32_t mw = texSpecs[i].width >> m;
            uint32_t mh = texSpecs[i].height >> m;
            if (mw == 0u) mw = 1u;
            if (mh == 0u) mh = 1u;
            const uint8_t *src = payload + texSpecs[i].data_payload_off + texSpecs[i].mip_offsets[m];
            [tex replaceRegion:MTLRegionMake2D(0, 0, mw, mh)
                   mipmapLevel:m
                     withBytes:src
                   bytesPerRow:mw * bpp];
        }
        [roTextures addObject:tex];
        [tex release];
    }

    NSMutableArray *roBuffers = [NSMutableArray arrayWithCapacity:hdr->num_buffers];
    for (uint32_t i = 0u; i < hdr->num_buffers; i++) {
        size_t sz = (size_t)(bufSpecs[i].data_bytes ? bufSpecs[i].data_bytes : 64u);
        id<MTLBuffer> buf = [dev newBufferWithLength:sz options:MTLResourceStorageModeShared];
        if (bufSpecs[i].data_bytes > 0u) {
            memcpy([buf contents], payload + bufSpecs[i].data_payload_off,
                   (size_t)bufSpecs[i].data_bytes);
        } else {
            memset([buf contents], 0, sz);
        }
        [roBuffers addObject:buf];
        [buf release];
    }

    NSMutableDictionary *libCache = [NSMutableDictionary dictionary];
    uint32_t okCount = 0u, failCount = 0u;

    for (uint32_t ci = 0u; ci < hdr->num_cases; ci++) {
        @autoreleasepool {
            const struct m2a_mspec_case *c = &cases[ci];
            uint64_t t0 = now_ns();
            id<MTLLibrary> lib = mspec_get_lib(dev, libDir, libCache, c->metallib_name);
            NSString *fnName = [NSString stringWithUTF8String:c->fn_name];
            NSString *cid = [NSString stringWithUTF8String:c->id];
            MTLFunctionConstantValues *fcv = mspec_build_fcv(c->fcs, c->num_fcs);
            NSError *err = nil;
            id<MTLFunction> fn = nil;
            if (lib) {
                if (fcv) {
                    fn = [lib newFunctionWithName:fnName constantValues:fcv error:&err];
                } else {
                    fn = [lib newFunctionWithName:fnName];
                }
            }
            [fcv release];

            if (!fn) {
                fprintf(stderr, "MSPEC skip %s (%s): %s\n", c->id, c->fn_name,
                        err ? [[err localizedDescription] UTF8String] : "fn missing");
                pack_append(pack, cid, @"RAW_BYTES", c->out_width, c->out_height,
                            NULL, c->out_bytes, 1u, now_ns() - t0);
                failCount++;
                continue;
            }

            if (c->kind == M2A_PACK_CASE_COMPUTE) {
                id<MTLComputePipelineState> cps =
                    [dev newComputePipelineStateWithFunction:fn error:&err];
                [fn release];
                if (!cps) {
                    fprintf(stderr, "MSPEC compute PSO fail %s (%s): %s\n", c->id, c->fn_name,
                            err ? [[err localizedDescription] UTF8String] : "cps fail");
                    pack_append(pack, cid, @"RAW_BYTES", c->out_width, c->out_height,
                                NULL, c->out_bytes, 2u, now_ns() - t0);
                    failCount++;
                    continue;
                }

                id<MTLBuffer> outBuf = nil;
                id<MTLTexture> outTex = nil;
                NSMutableArray *tempObjs = [NSMutableArray array];

                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:cps];

                for (uint32_t bi = 0u; bi < c->num_binds; bi++) {
                    const struct m2a_pack_bind *b = &c->binds[bi];
                    if (b->kind == M2A_PACK_BIND_UBO || b->kind == M2A_PACK_BIND_IBO_RO) {
                        if (b->res_idx < [roBuffers count]) {
                            id<MTLBuffer> buf = roBuffers[b->res_idx];
                            [enc setBuffer:buf offset:0 atIndex:b->slot];
                        }
                    } else if (b->kind == M2A_PACK_BIND_IBO_RW) {
                        size_t sz = 64u;
                        const void *initPtr = NULL;
                        if (b->res_idx < hdr->num_buffers) {
                            sz = (size_t)(bufSpecs[b->res_idx].data_bytes ? bufSpecs[b->res_idx].data_bytes : 64u);
                            initPtr = bufSpecs[b->res_idx].data_bytes ? (payload + bufSpecs[b->res_idx].data_payload_off) : NULL;
                        }
                        id<MTLBuffer> rwBuf = [dev newBufferWithLength:sz options:MTLResourceStorageModeShared];
                        if (initPtr) {
                            memcpy([rwBuf contents], initPtr, sz);
                        } else {
                            memset([rwBuf contents], 0, sz);
                        }
                        [enc setBuffer:rwBuf offset:0 atIndex:b->slot];
                        if (b->is_output && !outBuf) {
                            outBuf = rwBuf;
                        }
                        [tempObjs addObject:rwBuf];
                        [rwBuf release];
                    } else if (b->kind == M2A_PACK_BIND_TEX_2D) {
                        if (b->res_idx < [roTextures count]) {
                            [enc setTexture:roTextures[b->res_idx] atIndex:b->slot];
                        }
                    } else if (b->kind == M2A_PACK_BIND_IMAGE_RW) {
                        uint32_t w = c->out_width ? c->out_width : 64u;
                        uint32_t h = c->out_height ? c->out_height : 64u;
                        uint32_t bpp = 4u;
                        MTLPixelFormat fmt = MTLPixelFormatRGBA8Unorm;
                        if (b->res_idx < hdr->num_textures) {
                            w = texSpecs[b->res_idx].width;
                            h = texSpecs[b->res_idx].height;
                            fmt = mspec_mtl_pixel_format(texSpecs[b->res_idx].format, &bpp);
                        }
                        id<MTLTexture> rwTex = make_tex2d(dev, fmt, w, h, 1u,
                                                          MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
                        if (b->res_idx < hdr->num_textures) {
                            const uint8_t *src = payload + texSpecs[b->res_idx].data_payload_off;
                            [rwTex replaceRegion:MTLRegionMake2D(0, 0, w, h)
                                     mipmapLevel:0
                                       withBytes:src
                                     bytesPerRow:w * bpp];
                        }
                        [enc setTexture:rwTex atIndex:b->slot];
                        if (b->is_output && !outTex) {
                            outTex = rwTex;
                        }
                        [tempObjs addObject:rwTex];
                        [rwTex release];
                    } else if (b->kind == M2A_PACK_BIND_SAMPLER) {
                        id<MTLSamplerState> smp = mspec_make_sampler(dev, &b->sampler);
                        [enc setSamplerState:smp atIndex:b->slot];
                        [tempObjs addObject:smp];
                        [smp release];
                    }
                }

                if (c->clear_color[0] > 0.5f) {
                    [enc setThreadgroupMemoryLength:(NSUInteger)c->clear_color[0] atIndex:0];
                }
                uint32_t ls0 = c->local_size[0] ? c->local_size[0] : 8u;
                uint32_t ls1 = c->local_size[1] ? c->local_size[1] : 8u;
                uint32_t ls2 = c->local_size[2] ? c->local_size[2] : 1u;
                uint32_t wg0 = c->workgroups[0] ? c->workgroups[0] : 1u;
                uint32_t wg1 = c->workgroups[1] ? c->workgroups[1] : 1u;
                uint32_t wg2 = c->workgroups[2] ? c->workgroups[2] : 1u;
                [enc dispatchThreadgroups:MTLSizeMake(wg0, wg1, wg2)
                    threadsPerThreadgroup:MTLSizeMake(ls0, ls1, ls2)];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                [cps release];

                uint64_t dt = now_ns() - t0;
                if ([cb status] != MTLCommandBufferStatusCompleted) {
                    fprintf(stderr, "MSPEC compute cmdbuf error %s\n", c->id);
                    pack_append(pack, cid, @"RAW_BYTES", c->out_width, c->out_height,
                                NULL, c->out_bytes, 3u, dt);
                    failCount++;
                    continue;
                }
                if (outTex && c->out_bytes > 0u) {
                    uint8_t *img = (uint8_t *)malloc(c->out_bytes);
                    read_tex_rgba8(q, outTex, c->out_width, c->out_height, img);
                    pack_append(pack, cid, @"RGBA8Unorm", c->out_width, c->out_height,
                                img, c->out_bytes, 0u, dt);
                    free(img);
                    okCount++;
                } else if (outBuf && c->out_bytes > 0u) {
                    size_t copyLen = c->out_bytes;
                    if (copyLen > [outBuf length]) copyLen = [outBuf length];
                    pack_append(pack, cid,
                                c->out_format == M2A_PACK_OUT_U32_F32 ? @"u32_f32_pair" : @"RAW_BYTES",
                                c->out_width, c->out_height, [outBuf contents], copyLen, 0u, dt);
                    okCount++;
                } else {
                    pack_append(pack, cid, @"RAW_BYTES", c->out_width, c->out_height,
                                NULL, c->out_bytes, 4u, dt);
                    failCount++;
                }
            } else {
                id<MTLLibrary> vsLib = mspec_get_lib(dev, libDir, libCache, c->vs_metallib_name);
                id<MTLFunction> vsFn = vsLib ? [vsLib newFunctionWithName:[NSString stringWithUTF8String:c->vs_fn_name]] : nil;
                if (!vsFn) {
                    fprintf(stderr, "MSPEC missing VS %s:%s for %s\n",
                            c->vs_metallib_name, c->vs_fn_name, c->id);
                    [fn release];
                    pack_append(pack, cid, @"RGBA8Unorm", c->out_width, c->out_height,
                                NULL, c->out_bytes, 2u, now_ns() - t0);
                    failCount++;
                    continue;
                }

                MTLVertexDescriptor *vd = nil;
                if (c->attr_count > 0u && c->vb_buf_idx != ~0u) {
                    vd = [[MTLVertexDescriptor alloc] init];
                    for (uint32_t a = 0u; a < c->attr_count && a < M2A_PACK_MAX_ATTRS; a++) {
                        uint32_t loc = c->attr_loc[a];
                        vd.attributes[loc].format = MTLVertexFormatFloat4;
                        vd.attributes[loc].offset = c->attr_offset[a];
                        vd.attributes[loc].bufferIndex = 0u;
                    }
                    vd.layouts[0].stride = c->vb_stride;
                    vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
                }

                uint32_t rtCount = (c->uses_fb_fetch >> 4) & 0x3u;
                if (rtCount == 0u) rtCount = 1u;
                if (rtCount > 3u) rtCount = 3u;
                uint32_t readRt = (c->uses_fb_fetch >> 6) & 0x3u;
                if (readRt >= rtCount) readRt = 0u;
                BOOL rt0Invalid = ((c->uses_fb_fetch & 0x100u) != 0u);
                BOOL rt1Rg8 = ((c->uses_fb_fetch & 0x200u) != 0u);

                MTLRenderPipelineDescriptor *rpdDesc = [[MTLRenderPipelineDescriptor alloc] init];
                rpdDesc.vertexFunction = vsFn;
                rpdDesc.fragmentFunction = fn;
                rpdDesc.vertexDescriptor = vd;
                rpdDesc.rasterSampleCount = 1;
                for (uint32_t m = 0u; m < rtCount; m++) {
                    if (m == 0u && rt0Invalid) {
                        rpdDesc.colorAttachments[m].pixelFormat = MTLPixelFormatInvalid;
                    } else if (m == 1u && rt1Rg8) {
                        rpdDesc.colorAttachments[m].pixelFormat = MTLPixelFormatRG8Unorm;
                    } else {
                        rpdDesc.colorAttachments[m].pixelFormat = MTLPixelFormatRGBA8Unorm;
                    }
                }
                id<MTLRenderPipelineState> rps =
                    [dev newRenderPipelineStateWithDescriptor:rpdDesc error:&err];
                [rpdDesc release];
                [vd release];
                [vsFn release];
                [fn release];

                if (!rps) {
                    fprintf(stderr, "MSPEC render PSO fail %s (%s): %s\n", c->id, c->fn_name,
                            err ? [[err localizedDescription] UTF8String] : "rps fail");
                    pack_append(pack, cid, @"RGBA8Unorm", c->out_width, c->out_height,
                                NULL, c->out_bytes, 2u, now_ns() - t0);
                    failCount++;
                    continue;
                }

                uint32_t w = c->out_width ? c->out_width : 64u;
                uint32_t h = c->out_height ? c->out_height : 64u;
                id<MTLTexture> rts[3] = {nil, nil, nil};
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                for (uint32_t m = 0u; m < rtCount; m++) {
                    if (m == 0u && rt0Invalid) {
                        continue;
                    }
                    MTLPixelFormat pfmt = (m == 1u && rt1Rg8)
                                              ? MTLPixelFormatRG8Unorm
                                              : MTLPixelFormatRGBA8Unorm;
                    rts[m] = make_tex2d(dev, pfmt, w, h, 1u,
                                        MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
                    rpd.colorAttachments[m].texture = rts[m];
                    rpd.colorAttachments[m].loadAction = MTLLoadActionClear;
                    rpd.colorAttachments[m].storeAction = (m == readRt) ? MTLStoreActionStore : MTLStoreActionDontCare;
                    rpd.colorAttachments[m].clearColor = MTLClearColorMake(
                        c->clear_color[0], c->clear_color[1], c->clear_color[2], c->clear_color[3]);
                }

                NSMutableArray *tempSmps = [NSMutableArray array];
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setRenderPipelineState:rps];
                [enc setCullMode:MTLCullModeNone];
                if (c->vb_buf_idx < [roBuffers count]) {
                    [enc setVertexBuffer:roBuffers[c->vb_buf_idx] offset:0 atIndex:0];
                }
                for (uint32_t bi = 0u; bi < c->num_binds; bi++) {
                    const struct m2a_pack_bind *b = &c->binds[bi];
                    if (b->kind == M2A_PACK_BIND_UBO || b->kind == M2A_PACK_BIND_IBO_RO ||
                        b->kind == M2A_PACK_BIND_IBO_RW) {
                        if (b->res_idx < [roBuffers count]) {
                            [enc setFragmentBuffer:roBuffers[b->res_idx] offset:0 atIndex:b->slot];
                        }
                    } else if (b->kind == M2A_PACK_BIND_TEX_2D) {
                        if (b->res_idx < [roTextures count]) {
                            [enc setFragmentTexture:roTextures[b->res_idx] atIndex:b->slot];
                        }
                    } else if (b->kind == M2A_PACK_BIND_SAMPLER) {
                        id<MTLSamplerState> smp = mspec_make_sampler(dev, &b->sampler);
                        [enc setFragmentSamplerState:smp atIndex:b->slot];
                        [tempSmps addObject:smp];
                        [smp release];
                    }
                }
                [enc drawPrimitives:MTLPrimitiveTypeTriangle
                        vertexStart:0
                        vertexCount:c->vertex_count ? c->vertex_count : 3u];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                [rps release];

                uint64_t dt = now_ns() - t0;
                if ([cb status] != MTLCommandBufferStatusCompleted) {
                    fprintf(stderr, "MSPEC render cmdbuf error %s\n", c->id);
                    for (uint32_t m = 0u; m < rtCount; m++) [rts[m] release];
                    pack_append(pack, cid, @"RGBA8Unorm", w, h, NULL, (size_t)w * h * 4u, 3u, dt);
                    failCount++;
                    continue;
                }
                uint8_t *img = (uint8_t *)malloc((size_t)w * h * 4u);
                if (readRt == 1u && rt1Rg8) {
                    read_tex_rg8_as_rgba8(q, rts[readRt], w, h, img);
                } else {
                    read_tex_rgba8(q, rts[readRt], w, h, img);
                }
                for (uint32_t m = 0u; m < rtCount; m++) if (rts[m]) [rts[m] release];
                pack_append(pack, cid, @"RGBA8Unorm", w, h, img, (size_t)w * h * 4u, 0u, dt);
                free(img);
                okCount++;
            }
        }
    }

    printf("MSPEC_DONE total=%u ok=%u fail=%u\n", hdr->num_cases, okCount, failCount);
    return okCount > 0u;
}

int main(int argc, const char *argv[]) {
    NSAutoreleasePool *pool = [[NSAutoreleasePool alloc] init];
    NSString *libDir = @".";
    NSString *outDir = @"./out";
    NSString *packPath = nil;
    NSString *batchSpecPath = nil;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--metallib-dir") == 0 && i + 1 < argc) {
            libDir = [NSString stringWithUTF8String:argv[++i]];
        } else if (strcmp(argv[i], "--out-dir") == 0 && i + 1 < argc) {
            outDir = [NSString stringWithUTF8String:argv[++i]];
        } else if (strcmp(argv[i], "--pack") == 0 && i + 1 < argc) {
            packPath = [NSString stringWithUTF8String:argv[++i]];
        } else if (strcmp(argv[i], "--batch-spec") == 0 && i + 1 < argc) {
            batchSpecPath = [NSString stringWithUTF8String:argv[++i]];
        } else if (strcmp(argv[i], "--fc10-count") == 0 && i + 1 < argc) {
            gFc10Count = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "--no-bins") == 0) {
            gNoBins = YES;
        }
    }

    NSError *err = nil;
    if (!gNoBins && !batchSpecPath) {
        NSFileManager *fm = [NSFileManager defaultManager];
        if (![fm createDirectoryAtPath:outDir withIntermediateDirectories:YES attributes:nil error:&err]) {
            fprintf(stderr, "ERROR creating outDir: %s\n", [[err localizedDescription] UTF8String]);
            [pool drain];
            return 1;
        }
    }

    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) {
        fprintf(stderr, "ERROR: no Metal device available\n");
        [pool drain];
        return 1;
    }
    id<MTLCommandQueue> q = [dev newCommandQueue];
    printf("Metal Device: %s (registryID=0x%llx)\n",
           [[dev name] UTF8String], (unsigned long long)[dev registryID]);

    MacOutPack packStorage;
    if (packPath) {
        packStorage.entries = [[NSMutableData alloc] init];
        packStorage.payload = [[NSMutableData alloc] init];
        packStorage.count = 0u;
        gPack = &packStorage;
    }

    if (batchSpecPath) {
        uint64_t t0 = now_ns();
        BOOL ok = run_batch_spec(dev, q, libDir, batchSpecPath, gPack);
        if (packPath) {
            ok &= pack_write_file(gPack, packPath);
            [packStorage.entries release];
            [packStorage.payload release];
        }
        printf("BATCH_ELAPSED_MS=%.2f\n", (double)(now_ns() - t0) / 1e6);
        [q release];
        [pool drain];
        return ok ? 0 : 1;
    }

    id<MTLLibrary> coreLib = load_metallib(dev, libDir, @"c02_c08_c10_core.metallib");
    if (!coreLib) {
        if (packPath) {
            [packStorage.entries release];
            [packStorage.payload release];
        }
        [q release];
        [pool drain];
        return 1;
    }

    NSMutableArray *records = [NSMutableArray array];
    BOOL ok = YES;
    uint64_t t0 = now_ns();
    ok &= run_c01(dev, q, libDir, outDir, records);
    ok &= run_c02(dev, q, coreLib, outDir, records);
    ok &= run_c03(dev, q, coreLib, outDir, records);
    ok &= run_c04(dev, q, coreLib, outDir, records);
    ok &= run_c05(dev, q, coreLib, outDir, records);
    ok &= run_c06(dev, q, coreLib, outDir, records);
    ok &= run_c07(dev, q, coreLib, outDir, records);
    ok &= run_c08(dev, q, coreLib, outDir, records);
    ok &= run_c09(dev, q, libDir, outDir, records);
    ok &= run_c10(dev, q, coreLib, outDir, records);
    ok &= run_c11(dev, q, libDir, outDir, records);
    ok &= run_c12(dev, q, libDir, outDir, records);
    ok &= run_fc10(dev, q, libDir, outDir, records);
    printf("PART1_MAC_ELAPSED_MS=%.2f\n", (double)(now_ns() - t0) / 1e6);

    if (packPath) {
        ok &= pack_write_file(gPack, packPath);
        [packStorage.entries release];
        [packStorage.payload release];
    }

    if (!gNoBins) {
        // Record SHA256s of all metallib artifacts too
        NSArray *metallibNames = @[
            @"c01_compute.metallib",
            @"c02_c08_c10_core.metallib",
            @"c09_blur.metallib",
            @"c11_msaa.metallib",
            @"c12_fbfetch_bindless.metallib",
            @"fc10_super.metallib",
        ];
        NSMutableArray *metallibsInfo = [NSMutableArray array];
        for (NSString *mn in metallibNames) {
            NSString *mp = [libDir stringByAppendingPathComponent:mn];
            NSData *md = [NSData dataWithContentsOfFile:mp];
            if (!md) {
                ok = NO;
                continue;
            }
            char mhex[65];
            sha256_hex([md bytes], [md length], mhex);
            [metallibsInfo addObject:@{
                @"file": mn,
                @"bytes": @((unsigned long long)[md length]),
                @"sha256": [NSString stringWithUTF8String:mhex],
            }];
        }

        NSDictionary *manifest = @{
            @"schema": @"m2a.tier2_render.scenarios.v1",
            @"gpu_device": @"Apple Silicon",
            @"metal_std": @"metal3.2",
            @"metallib_sdk": @"iphoneos",
            @"metallibs": metallibsInfo,
            @"scenarios": records,
        };
        NSData *jsonData = [NSJSONSerialization dataWithJSONObject:manifest
                                                           options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys
                                                             error:&err];
        if (!jsonData) {
            fprintf(stderr, "ERROR serializing manifest: %s\n", [[err localizedDescription] UTF8String]);
            ok = NO;
        } else {
            NSString *manifestPath = [outDir stringByAppendingPathComponent:@"manifest.json"];
            if (![jsonData writeToFile:manifestPath options:NSDataWritingAtomic error:&err]) {
                fprintf(stderr, "ERROR writing manifest: %s\n", [[err localizedDescription] UTF8String]);
                ok = NO;
            }
        }
    }

    [coreLib release];
    [q release];
    [pool drain];
    return ok ? 0 : 1;
}
