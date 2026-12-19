#include "m2a/m2a.h"
#include "m2a/m2a_ios_abi.h"
#include "m2a/m2a_transport.h"
#ifdef M2A_ENABLE_COMPILER
#include "m2a/m2a_compiler.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "util/ralloc.h"
#endif
#include "hw/adreno/adreno_bindless.h"
#include "hw/adreno/adreno_blit.h"
#include "hw/adreno/adreno_gmem.h"
#include "hw/adreno/adreno_pipeline.h"
#include "hw/adreno/adreno_pm4.h"
#include "hw/adreno/adreno_render.h"
#include "hw/adreno/adreno_texture.h"
#include "hw/common/m2a_cs.h"
#include "m2a_a750_shaders.h"
#include "m2a_scenario_runner.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef M2A_ENABLE_COMPILER
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dlfcn.h>
#include <unistd.h>
#endif

struct probe_options {
    bool                  use_fake;
    bool                  run_caps;
    bool                  run_c01;
    bool                  run_render_smoke;
    bool                  run_gmem_smoke;
    bool                  run_iosurface_rt;
    bool                  run_compile_smoke;
    bool                  run_plugin_smoke;
    bool                  wait_service;
    bool                  json_out;
    uint32_t              elements;
    const char           *service_name;
    bool                  has_open_type;
    uint32_t              open_type;
    bool                  has_abi_mode;
    enum m2a_ios_abi_mode abi_mode;
    bool                  has_tunnel_magic;
    uint32_t              tunnel_magic;
};

struct render_smoke_result {
    bool         executed;
    bool         passed;
    m2a_status_t status;
    uint64_t     epoch;
    uint64_t     tex_heap_base;
    uint64_t     samp_heap_base;
    uint32_t     residency_count;
    bool         ubwc_enabled;
    uint32_t     pipeline_dwords;
    bool         blit_b10_ok;
};

struct gmem_smoke_result {
    bool         executed;
    bool         passed;
    m2a_status_t status;
    uint32_t     nbins;
    uint32_t     gmem_used_bytes;
    uint32_t     usable_gmem_bytes;
    uint64_t     memoryless_bo_bytes;
    uint32_t     clear_blits;
    uint32_t     load_blits;
    uint32_t     store_blits;
    bool         sysmem_fallback;
    bool         pixel_readback_ok;
    uint32_t     sample_px;
    bool         gmem_4draw_ok;
    bool         gmem_ladder_ok;
    uint64_t     epoch;
};

struct iosurface_rt_result {
    bool         executed;
    bool         passed;
    m2a_status_t status;
    uint64_t     iova;
    uint64_t     alloc_size;
    uint32_t     words_verified;
};

struct compile_smoke_result {
    bool         executed;
    bool         passed;
    m2a_status_t status;
    uint32_t     code_bytes;
    uint32_t     instrlen;
    bool         cache_hit;
    uint64_t     epoch;
};

#ifdef M2A_ENABLE_COMPILER
static const uint8_t g_probe_metallib[2355] = {
    0x4du, 0x54u, 0x4cu, 0x42u, 0x02u, 0x00u, 0x07u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x33u, 0x09u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x58u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0xa3u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x90u, 0x08u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0x47u, 0x00u, 0x00u, 0x00u,
    0x4eu, 0x41u, 0x4du, 0x45u, 0x06u, 0x00u, 0x6bu, 0x5fu, 0x61u, 0x64u, 0x64u, 0x00u, 0x54u, 0x59u, 0x50u, 0x45u,
    0x01u, 0x00u, 0x02u, 0x4fu, 0x46u, 0x46u, 0x54u, 0x18u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x00u, 0x4du, 0x44u, 0x53u, 0x5au, 0x08u, 0x00u, 0x90u, 0x08u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x45u,
    0x4eu, 0x44u, 0x54u, 0xdeu, 0xc0u, 0x17u, 0x0bu, 0x00u, 0x00u, 0x00u, 0x00u, 0x14u, 0x00u, 0x00u, 0x00u, 0x70u,
    0x08u, 0x00u, 0x00u, 0xffu, 0xffu, 0xffu, 0xffu, 0x42u, 0x43u, 0xc0u, 0xdeu, 0x35u, 0x14u, 0x00u, 0x00u, 0x05u,
    0x00u, 0x00u, 0x00u, 0x62u, 0x0cu, 0x30u, 0x24u, 0x4au, 0x59u, 0xbeu, 0x66u, 0xcdu, 0xfbu, 0xb5u, 0x7fu, 0x0bu,
    0x51u, 0x80u, 0x4cu, 0x01u, 0x00u, 0x00u, 0x00u, 0x21u, 0x0cu, 0x00u, 0x00u, 0xe0u, 0x01u, 0x00u, 0x00u, 0x0bu,
    0x02u, 0x21u, 0x00u, 0x02u, 0x00u, 0x00u, 0x00u, 0x17u, 0x00u, 0x00u, 0x00u, 0x07u, 0x81u, 0x23u, 0x91u, 0x41u,
    0xc8u, 0x04u, 0x49u, 0x06u, 0x10u, 0x32u, 0x39u, 0x92u, 0x01u, 0x84u, 0x0cu, 0x25u, 0x05u, 0x08u, 0x19u, 0x1eu,
    0x04u, 0x8bu, 0x62u, 0x80u, 0x0cu, 0x45u, 0x02u, 0x42u, 0x92u, 0x0bu, 0x42u, 0x64u, 0x10u, 0x32u, 0x14u, 0x38u,
    0x08u, 0x18u, 0x4bu, 0x0au, 0x32u, 0x32u, 0x88u, 0x48u, 0x70u, 0xc4u, 0x21u, 0x23u, 0x44u, 0x12u, 0x87u, 0x8cu,
    0x10u, 0x41u, 0x92u, 0x02u, 0x64u, 0xc8u, 0x08u, 0xb1u, 0x14u, 0x20u, 0x43u, 0x46u, 0x88u, 0x20u, 0xc9u, 0x01u,
    0x32u, 0x32u, 0x84u, 0x58u, 0x0eu, 0x90u, 0x91u, 0x21u, 0x44u, 0x90u, 0xa1u, 0x82u, 0xa2u, 0x02u, 0x19u, 0xc3u,
    0x07u, 0xcbu, 0x15u, 0x09u, 0x32u, 0x8cu, 0x0cu, 0x89u, 0x20u, 0x00u, 0x00u, 0x0cu, 0x00u, 0x00u, 0x00u, 0x22u,
    0x66u, 0x04u, 0x10u, 0xb2u, 0x42u, 0x82u, 0xc9u, 0x10u, 0x52u, 0x42u, 0x82u, 0xc9u, 0x90u, 0x71u, 0xc2u, 0x50u,
    0x48u, 0x0au, 0x09u, 0x26u, 0x43u, 0xc6u, 0x05u, 0x42u, 0x32u, 0x26u, 0x08u, 0x0eu, 0x1au, 0x01u, 0x98u, 0x2cu,
    0x08u, 0xe6u, 0x08u, 0xc0u, 0xa0u, 0x10u, 0x91u, 0x36u, 0x10u, 0x30u, 0x47u, 0x00u, 0x0au, 0x00u, 0x00u, 0x13u,
    0xaau, 0x70u, 0x48u, 0x07u, 0x79u, 0xb0u, 0x03u, 0x3au, 0x68u, 0x83u, 0x70u, 0x80u, 0x07u, 0x78u, 0x60u, 0x87u,
    0x72u, 0x68u, 0x83u, 0x74u, 0x78u, 0x87u, 0x79u, 0x90u, 0x83u, 0x3bu, 0x70u, 0x03u, 0x38u, 0x70u, 0x03u, 0x38u,
    0xd8u, 0x70u, 0x1bu, 0xe5u, 0xd0u, 0x06u, 0xf0u, 0xa0u, 0x07u, 0x76u, 0x40u, 0x07u, 0x7au, 0x60u, 0x07u, 0x74u,
    0xa0u, 0x07u, 0x76u, 0x40u, 0x07u, 0x6du, 0x90u, 0x0eu, 0x71u, 0xa0u, 0x07u, 0x78u, 0xa0u, 0x07u, 0x78u, 0xd0u,
    0x06u, 0xe9u, 0x80u, 0x07u, 0x7au, 0x80u, 0x07u, 0x7au, 0x80u, 0x07u, 0x6du, 0x90u, 0x0eu, 0x71u, 0x60u, 0x07u,
    0x7au, 0x10u, 0x07u, 0x76u, 0xa0u, 0x07u, 0x71u, 0x60u, 0x07u, 0x6du, 0x90u, 0x0eu, 0x73u, 0x20u, 0x07u, 0x7au,
    0x30u, 0x07u, 0x72u, 0xa0u, 0x07u, 0x73u, 0x20u, 0x07u, 0x6du, 0x90u, 0x0eu, 0x76u, 0x40u, 0x07u, 0x7au, 0x60u,
    0x07u, 0x74u, 0xa0u, 0x07u, 0x76u, 0x40u, 0x07u, 0x6du, 0x60u, 0x0eu, 0x73u, 0x20u, 0x07u, 0x7au, 0x30u, 0x07u,
    0x72u, 0xa0u, 0x07u, 0x73u, 0x20u, 0x07u, 0x6du, 0x60u, 0x0eu, 0x76u, 0x40u, 0x07u, 0x7au, 0x60u, 0x07u, 0x74u,
    0xa0u, 0x07u, 0x76u, 0x40u, 0x07u, 0x6du, 0x60u, 0x0fu, 0x71u, 0x60u, 0x07u, 0x7au, 0x10u, 0x07u, 0x76u, 0xa0u,
    0x07u, 0x71u, 0x60u, 0x07u, 0x6du, 0x60u, 0x0fu, 0x72u, 0x40u, 0x07u, 0x7au, 0x30u, 0x07u, 0x72u, 0xa0u, 0x07u,
    0x73u, 0x20u, 0x07u, 0x6du, 0x60u, 0x0fu, 0x73u, 0x20u, 0x07u, 0x7au, 0x30u, 0x07u, 0x72u, 0xa0u, 0x07u, 0x73u,
    0x20u, 0x07u, 0x6du, 0x60u, 0x0fu, 0x74u, 0x80u, 0x07u, 0x7au, 0x60u, 0x07u, 0x74u, 0xa0u, 0x07u, 0x76u, 0x40u,
    0x07u, 0x6du, 0x60u, 0x0fu, 0x76u, 0x40u, 0x07u, 0x7au, 0x60u, 0x07u, 0x74u, 0xa0u, 0x07u, 0x76u, 0x40u, 0x07u,
    0x6du, 0x60u, 0x0fu, 0x79u, 0x60u, 0x07u, 0x7au, 0x10u, 0x07u, 0x72u, 0x80u, 0x07u, 0x7au, 0x10u, 0x07u, 0x72u,
    0x80u, 0x07u, 0x6du, 0x60u, 0x0fu, 0x71u, 0x20u, 0x07u, 0x78u, 0xa0u, 0x07u, 0x71u, 0x20u, 0x07u, 0x78u, 0xa0u,
    0x07u, 0x71u, 0x20u, 0x07u, 0x78u, 0xd0u, 0x06u, 0xf6u, 0x10u, 0x07u, 0x79u, 0x20u, 0x07u, 0x7au, 0x20u, 0x07u,
    0x75u, 0x60u, 0x07u, 0x7au, 0x20u, 0x07u, 0x75u, 0x60u, 0x07u, 0x6du, 0x60u, 0x0fu, 0x72u, 0x50u, 0x07u, 0x76u,
    0xa0u, 0x07u, 0x72u, 0x50u, 0x07u, 0x76u, 0xa0u, 0x07u, 0x72u, 0x50u, 0x07u, 0x76u, 0xd0u, 0x06u, 0xf6u, 0x50u,
    0x07u, 0x71u, 0x20u, 0x07u, 0x7au, 0x50u, 0x07u, 0x71u, 0x20u, 0x07u, 0x7au, 0x50u, 0x07u, 0x71u, 0x20u, 0x07u,
    0x6du, 0x60u, 0x0fu, 0x71u, 0x00u, 0x07u, 0x72u, 0x40u, 0x07u, 0x7au, 0x10u, 0x07u, 0x70u, 0x20u, 0x07u, 0x74u,
    0xa0u, 0x07u, 0x71u, 0x00u, 0x07u, 0x72u, 0x40u, 0x07u, 0x6du, 0xe0u, 0x0eu, 0x78u, 0xa0u, 0x07u, 0x71u, 0x60u,
    0x07u, 0x7au, 0x30u, 0x07u, 0x72u, 0xa0u, 0x11u, 0xc2u, 0x90u, 0x0du, 0x63u, 0x03u, 0x3fu, 0x61u, 0x13u, 0x3eu,
    0x43u, 0x4cu, 0xc0u, 0x32u, 0xa4u, 0x02u, 0x0au, 0x02u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x00u, 0x00u, 0x00u, 0xa0u, 0x00u, 0x24u, 0x36u, 0x08u, 0x14u, 0x25u, 0x0fu, 0x00u, 0x00u, 0xc8u, 0x02u, 0x01u,
    0x00u, 0x00u, 0x00u, 0x06u, 0x00u, 0x00u, 0x00u, 0x32u, 0x1eu, 0x98u, 0x0cu, 0x19u, 0x11u, 0x4cu, 0x90u, 0x8cu,
    0x09u, 0x26u, 0x47u, 0xc6u, 0x04u, 0x43u, 0xdau, 0x08u, 0x40u, 0x09u, 0x14u, 0x01u, 0x00u, 0x00u, 0x00u, 0xb1u,
    0x18u, 0x00u, 0x00u, 0xc1u, 0x00u, 0x00u, 0x00u, 0x33u, 0x08u, 0x80u, 0x1cu, 0xc4u, 0xe1u, 0x1cu, 0x66u, 0x14u,
    0x01u, 0x3du, 0x88u, 0x43u, 0x38u, 0x84u, 0xc3u, 0x8cu, 0x42u, 0x80u, 0x07u, 0x79u, 0x78u, 0x07u, 0x73u, 0x98u,
    0x71u, 0x0cu, 0xe6u, 0x00u, 0x0fu, 0xedu, 0x10u, 0x0eu, 0xf4u, 0x80u, 0x0eu, 0x33u, 0x0cu, 0x42u, 0x1eu, 0xc2u,
    0xc1u, 0x1du, 0xceu, 0xa1u, 0x1cu, 0x66u, 0x30u, 0x05u, 0x3du, 0x88u, 0x43u, 0x38u, 0x84u, 0x83u, 0x1bu, 0xccu,
    0x03u, 0x3du, 0xc8u, 0x43u, 0x3du, 0x8cu, 0x03u, 0x3du, 0xccu, 0x78u, 0x8cu, 0x74u, 0x70u, 0x07u, 0x7bu, 0x08u,
    0x07u, 0x79u, 0x48u, 0x87u, 0x70u, 0x70u, 0x07u, 0x7au, 0x70u, 0x03u, 0x76u, 0x78u, 0x87u, 0x70u, 0x20u, 0x87u,
    0x19u, 0xccu, 0x11u, 0x0eu, 0xecu, 0x90u, 0x0eu, 0xe1u, 0x30u, 0x0fu, 0x6eu, 0x30u, 0x0fu, 0xe3u, 0xf0u, 0x0eu,
    0xf0u, 0x50u, 0x0eu, 0x33u, 0x10u, 0xc4u, 0x1du, 0xdeu, 0x21u, 0x1cu, 0xd8u, 0x21u, 0x1du, 0xc2u, 0x61u, 0x1eu,
    0x66u, 0x30u, 0x89u, 0x3bu, 0xbcu, 0x83u, 0x3bu, 0xd0u, 0x43u, 0x39u, 0xb4u, 0x03u, 0x3cu, 0xbcu, 0x83u, 0x3cu,
    0x84u, 0x03u, 0x3bu, 0xccu, 0xf0u, 0x14u, 0x76u, 0x60u, 0x07u, 0x7bu, 0x68u, 0x07u, 0x37u, 0x68u, 0x87u, 0x72u,
    0x68u, 0x07u, 0x37u, 0x80u, 0x87u, 0x70u, 0x90u, 0x87u, 0x70u, 0x60u, 0x07u, 0x76u, 0x28u, 0x07u, 0x76u, 0xf8u,
    0x05u, 0x76u, 0x78u, 0x87u, 0x77u, 0x80u, 0x87u, 0x5fu, 0x08u, 0x87u, 0x71u, 0x18u, 0x87u, 0x72u, 0x98u, 0x87u,
    0x79u, 0x98u, 0x81u, 0x2cu, 0xeeu, 0xf0u, 0x0eu, 0xeeu, 0xe0u, 0x0eu, 0xf5u, 0xc0u, 0x0eu, 0xecu, 0x30u, 0x03u,
    0x62u, 0xc8u, 0xa1u, 0x1cu, 0xe4u, 0xa1u, 0x1cu, 0xccu, 0xa1u, 0x1cu, 0xe4u, 0xa1u, 0x1cu, 0xdcu, 0x61u, 0x1cu,
    0xcau, 0x21u, 0x1cu, 0xc4u, 0x81u, 0x1du, 0xcau, 0x61u, 0x06u, 0xd6u, 0x90u, 0x43u, 0x39u, 0xc8u, 0x43u, 0x39u,
    0x98u, 0x43u, 0x39u, 0xc8u, 0x43u, 0x39u, 0xb8u, 0xc3u, 0x38u, 0x94u, 0x43u, 0x38u, 0x88u, 0x03u, 0x3bu, 0x94u,
    0xc3u, 0x2fu, 0xbcu, 0x83u, 0x3cu, 0xfcu, 0x82u, 0x3bu, 0xd4u, 0x03u, 0x3bu, 0xb0u, 0xc3u, 0x0cu, 0xc7u, 0x69u,
    0x87u, 0x70u, 0x58u, 0x87u, 0x72u, 0x70u, 0x83u, 0x74u, 0x68u, 0x07u, 0x78u, 0x60u, 0x87u, 0x74u, 0x18u, 0x87u,
    0x74u, 0xa0u, 0x87u, 0x19u, 0xceu, 0x53u, 0x0fu, 0xeeu, 0x00u, 0x0fu, 0xf2u, 0x50u, 0x0eu, 0xe4u, 0x90u, 0x0eu,
    0xe3u, 0x40u, 0x0fu, 0xe1u, 0x20u, 0x0eu, 0xecu, 0x50u, 0x0eu, 0x33u, 0x20u, 0x28u, 0x1du, 0xdcu, 0xc1u, 0x1eu,
    0xc2u, 0x41u, 0x1eu, 0xd2u, 0x21u, 0x1cu, 0xdcu, 0x81u, 0x1eu, 0xdcu, 0xe0u, 0x1cu, 0xe4u, 0xe1u, 0x1du, 0xeau,
    0x01u, 0x1eu, 0x66u, 0x18u, 0x51u, 0x38u, 0xb0u, 0x43u, 0x3au, 0x9cu, 0x83u, 0x3bu, 0xccu, 0x50u, 0x24u, 0x76u,
    0x60u, 0x07u, 0x7bu, 0x68u, 0x07u, 0x37u, 0x60u, 0x87u, 0x77u, 0x78u, 0x07u, 0x78u, 0x98u, 0x51u, 0x4cu, 0xf4u,
    0x90u, 0x0fu, 0xf0u, 0x50u, 0x0eu, 0x33u, 0x1eu, 0x6au, 0x1eu, 0xcau, 0x61u, 0x1cu, 0xe8u, 0x21u, 0x1du, 0xdeu,
    0xc1u, 0x1du, 0x7eu, 0x01u, 0x1eu, 0xe4u, 0xa1u, 0x1cu, 0xccu, 0x21u, 0x1du, 0xf0u, 0x61u, 0x06u, 0x54u, 0x85u,
    0x83u, 0x38u, 0xccu, 0xc3u, 0x3bu, 0xb0u, 0x43u, 0x3du, 0xd0u, 0x43u, 0x39u, 0xfcu, 0xc2u, 0x3cu, 0xe4u, 0x43u,
    0x3bu, 0x88u, 0xc3u, 0x3bu, 0xb0u, 0xc3u, 0x8cu, 0xc5u, 0x0au, 0x87u, 0x79u, 0x98u, 0x87u, 0x77u, 0x18u, 0x87u,
    0x74u, 0x08u, 0x07u, 0x7au, 0x28u, 0x07u, 0x72u, 0x98u, 0x81u, 0x5cu, 0xe3u, 0x10u, 0x0eu, 0xecu, 0xc0u, 0x0eu,
    0xe5u, 0x50u, 0x0eu, 0xf3u, 0x30u, 0x23u, 0xc1u, 0xd2u, 0x41u, 0x1eu, 0xe4u, 0xe1u, 0x17u, 0xd8u, 0xe1u, 0x1du,
    0xdeu, 0x01u, 0x1eu, 0x66u, 0x48u, 0x19u, 0x3bu, 0xb0u, 0x83u, 0x3du, 0xb4u, 0x83u, 0x1bu, 0x84u, 0xc3u, 0x38u,
    0x8cu, 0x43u, 0x39u, 0xccu, 0xc3u, 0x3cu, 0xb8u, 0xc1u, 0x39u, 0xc8u, 0xc3u, 0x3bu, 0xd4u, 0x03u, 0x3cu, 0xccu,
    0x48u, 0xb4u, 0x71u, 0x08u, 0x07u, 0x76u, 0x60u, 0x07u, 0x71u, 0x08u, 0x87u, 0x71u, 0x58u, 0x87u, 0x19u, 0xdbu,
    0xc6u, 0x0eu, 0xecu, 0x60u, 0x0fu, 0xedu, 0xe0u, 0x06u, 0xf0u, 0x20u, 0x0fu, 0xe5u, 0x30u, 0x0fu, 0xe5u, 0x20u,
    0x0fu, 0xf6u, 0x50u, 0x0eu, 0x6eu, 0x10u, 0x0eu, 0xe3u, 0x30u, 0x0eu, 0xe5u, 0x30u, 0x0fu, 0xf3u, 0xe0u, 0x06u,
    0xe9u, 0xe0u, 0x0eu, 0xe4u, 0x50u, 0x0eu, 0xf8u, 0x30u, 0x23u, 0xe2u, 0xecu, 0x61u, 0x1cu, 0xc2u, 0x81u, 0x1du,
    0xd8u, 0xe1u, 0x17u, 0xecu, 0x21u, 0x1du, 0xe6u, 0x21u, 0x1du, 0xc4u, 0x21u, 0x1du, 0xd8u, 0x21u, 0x1du, 0xe8u,
    0x21u, 0x1fu, 0x66u, 0x20u, 0x9du, 0x3bu, 0xbcu, 0x43u, 0x3du, 0xb8u, 0x03u, 0x39u, 0x94u, 0x83u, 0x39u, 0xccu,
    0x58u, 0xbcu, 0x70u, 0x70u, 0x07u, 0x77u, 0x78u, 0x07u, 0x7au, 0x08u, 0x07u, 0x7au, 0x48u, 0x87u, 0x77u, 0x70u,
    0x87u, 0x19u, 0xcbu, 0xe7u, 0x0eu, 0xefu, 0x30u, 0x0fu, 0xe1u, 0xe0u, 0x0eu, 0xe9u, 0x40u, 0x0fu, 0xe9u, 0xa0u,
    0x0fu, 0xe5u, 0x30u, 0xc3u, 0x01u, 0x03u, 0x73u, 0xa8u, 0x07u, 0x77u, 0x18u, 0x87u, 0x5fu, 0x98u, 0x87u, 0x70u,
    0x70u, 0x87u, 0x74u, 0xa0u, 0x87u, 0x74u, 0xd0u, 0x87u, 0x72u, 0x98u, 0x81u, 0x84u, 0x41u, 0x39u, 0xe0u, 0xc3u,
    0x38u, 0xb0u, 0x43u, 0x3du, 0x90u, 0x43u, 0x39u, 0xccu, 0x40u, 0xc4u, 0xa0u, 0x1du, 0xcau, 0xa1u, 0x1du, 0xe0u,
    0x41u, 0x1eu, 0xdeu, 0xc1u, 0x1cu, 0x66u, 0x24u, 0x63u, 0x30u, 0x0eu, 0xe1u, 0xc0u, 0x0eu, 0xecu, 0x30u, 0x0fu,
    0xe9u, 0x40u, 0x0fu, 0xe5u, 0x30u, 0x43u, 0x21u, 0x83u, 0x75u, 0x18u, 0x07u, 0x73u, 0x48u, 0x87u, 0x5fu, 0xa0u,
    0x87u, 0x7cu, 0x80u, 0x87u, 0x72u, 0x98u, 0xb1u, 0x94u, 0x01u, 0x3cu, 0x8cu, 0xc3u, 0x3cu, 0x94u, 0xc3u, 0x38u,
    0xd0u, 0x43u, 0x3au, 0xbcu, 0x83u, 0x3bu, 0xccu, 0xc3u, 0x8cu, 0xc5u, 0x0cu, 0x48u, 0x21u, 0x15u, 0x42u, 0x61u,
    0x1eu, 0xe6u, 0x21u, 0x1du, 0xceu, 0xc1u, 0x1du, 0x52u, 0x81u, 0x14u, 0x66u, 0x4cu, 0x67u, 0x30u, 0x0eu, 0xefu,
    0x20u, 0x0fu, 0xefu, 0xe0u, 0x06u, 0xefu, 0x50u, 0x0fu, 0xf4u, 0x30u, 0x0fu, 0xe9u, 0x40u, 0x0eu, 0xe5u, 0xe0u,
    0x06u, 0xe6u, 0x20u, 0x0fu, 0xe1u, 0xd0u, 0x0eu, 0xe5u, 0x00u, 0x00u, 0x00u, 0x79u, 0x20u, 0x00u, 0x00u, 0x34u,
    0x00u, 0x00u, 0x00u, 0x72u, 0x1eu, 0x48u, 0x20u, 0x43u, 0x88u, 0x0cu, 0x19u, 0x09u, 0x72u, 0x32u, 0x48u, 0x20u,
    0x23u, 0x81u, 0x8cu, 0x91u, 0x91u, 0xd1u, 0x44u, 0xa0u, 0x10u, 0x28u, 0x64u, 0x3cu, 0x31u, 0x32u, 0x42u, 0x8eu,
    0x90u, 0x21u, 0xa3u, 0x78u, 0x20u, 0xeau, 0x00u, 0x8au, 0xe4u, 0x20u, 0x5bu, 0x44u, 0x00u, 0x00u, 0x00u, 0x61u,
    0x69u, 0x72u, 0x2eu, 0x62u, 0x75u, 0x66u, 0x66u, 0x65u, 0x72u, 0x61u, 0x69u, 0x72u, 0x2eu, 0x6cu, 0x6fu, 0x63u,
    0x61u, 0x74u, 0x69u, 0x6fu, 0x6eu, 0x5fu, 0x69u, 0x6eu, 0x64u, 0x65u, 0x78u, 0x61u, 0x69u, 0x72u, 0x2eu, 0x72u,
    0x65u, 0x61u, 0x64u, 0x5fu, 0x77u, 0x72u, 0x69u, 0x74u, 0x65u, 0x61u, 0x69u, 0x72u, 0x2eu, 0x72u, 0x65u, 0x61u,
    0x64u, 0x61u, 0x69u, 0x72u, 0x2eu, 0x74u, 0x68u, 0x72u, 0x65u, 0x61u, 0x64u, 0x5fu, 0x70u, 0x6fu, 0x73u, 0x69u,
    0x74u, 0x69u, 0x6fu, 0x6eu, 0x5fu, 0x69u, 0x6eu, 0x5fu, 0x67u, 0x72u, 0x69u, 0x64u, 0x61u, 0x69u, 0x72u, 0x2eu,
    0x61u, 0x72u, 0x67u, 0x5fu, 0x74u, 0x79u, 0x70u, 0x65u, 0x5fu, 0x6eu, 0x61u, 0x6du, 0x65u, 0x75u, 0x69u, 0x6eu,
    0x74u, 0x00u, 0x00u, 0x23u, 0x08u, 0x00u, 0x30u, 0x82u, 0x30u, 0x04u, 0x23u, 0x08u, 0x83u, 0x30u, 0x82u, 0x30u,
    0x0cu, 0x33u, 0x00u, 0x33u, 0x18u, 0x49u, 0x20u, 0x24u, 0xcau, 0x30u, 0x83u, 0xa1u, 0x04u, 0x82u, 0xa2u, 0x10u,
    0x33u, 0x10u, 0x4bu, 0x61u, 0x1cu, 0x33u, 0x0cu, 0x8du, 0xf3u, 0xccu, 0x30u, 0x20u, 0x0cu, 0x24u, 0x23u, 0x81u,
    0x09u, 0x4au, 0x25u, 0x2cu, 0x4du, 0xceu, 0x65u, 0xadu, 0x4cu, 0xceu, 0xadu, 0x8cu, 0x6du, 0x94u, 0x00u, 0x02u,
    0x00u, 0x00u, 0x00u, 0xa9u, 0x18u, 0x00u, 0x00u, 0x2du, 0x00u, 0x00u, 0x00u, 0x0bu, 0x0au, 0x72u, 0x28u, 0x87u,
    0x77u, 0x80u, 0x07u, 0x7au, 0x58u, 0x70u, 0x98u, 0x43u, 0x3du, 0xb8u, 0xc3u, 0x38u, 0xb0u, 0x43u, 0x39u, 0xd0u,
    0xc3u, 0x82u, 0xe6u, 0x1cu, 0xc6u, 0xa1u, 0x0du, 0xe8u, 0x41u, 0x1eu, 0xc2u, 0xc1u, 0x1du, 0xe6u, 0x21u, 0x1du,
    0xe8u, 0x21u, 0x1du, 0xdeu, 0xc1u, 0x1du, 0x16u, 0x34u, 0xe3u, 0x60u, 0x0eu, 0xe7u, 0x50u, 0x0fu, 0xe1u, 0x20u,
    0x0fu, 0xe4u, 0x40u, 0x0fu, 0xe1u, 0x20u, 0x0fu, 0xe7u, 0x50u, 0x0eu, 0xf4u, 0xb0u, 0x80u, 0x81u, 0x07u, 0x79u,
    0x28u, 0x87u, 0x70u, 0x60u, 0x07u, 0x76u, 0x78u, 0x87u, 0x71u, 0x08u, 0x07u, 0x7au, 0x28u, 0x07u, 0x72u, 0x58u,
    0x70u, 0x9cu, 0xc3u, 0x38u, 0xb4u, 0x01u, 0x3bu, 0xa4u, 0x83u, 0x3du, 0x94u, 0xc3u, 0x02u, 0x6bu, 0x1cu, 0xd8u,
    0x21u, 0x1cu, 0xdcu, 0xe1u, 0x1cu, 0xdcu, 0x20u, 0x1cu, 0xe4u, 0x61u, 0x1cu, 0xdcu, 0x20u, 0x1cu, 0xe8u, 0x81u,
    0x1eu, 0xc2u, 0x61u, 0x1cu, 0xd0u, 0xa1u, 0x1cu, 0xc8u, 0x61u, 0x1cu, 0xc2u, 0x81u, 0x1du, 0xd8u, 0x61u, 0xc1u,
    0x01u, 0x0fu, 0xf4u, 0x20u, 0x0fu, 0xe1u, 0x50u, 0x0fu, 0xf4u, 0x80u, 0x0eu, 0x0bu, 0x88u, 0x75u, 0x18u, 0x07u,
    0x73u, 0x48u, 0x87u, 0x05u, 0xcfu, 0x38u, 0xbcu, 0x83u, 0x3bu, 0xd8u, 0x43u, 0x39u, 0xc8u, 0xc3u, 0x39u, 0x94u,
    0x83u, 0x3bu, 0x8cu, 0x43u, 0x39u, 0x8cu, 0x03u, 0x3du, 0xc8u, 0x03u, 0x3bu, 0x00u, 0x00u, 0x00u, 0x00u, 0xd1u,
    0x10u, 0x00u, 0x00u, 0x06u, 0x00u, 0x00u, 0x00u, 0x07u, 0xccu, 0x3cu, 0xa4u, 0x83u, 0x3bu, 0x9cu, 0x03u, 0x3bu,
    0x94u, 0x03u, 0x3du, 0xa0u, 0x83u, 0x3cu, 0x94u, 0x43u, 0x38u, 0x90u, 0xc3u, 0x01u, 0x00u, 0x00u, 0x00u, 0x61u,
    0x20u, 0x00u, 0x00u, 0x14u, 0x00u, 0x00u, 0x00u, 0x13u, 0x04u, 0x41u, 0x06u, 0x0eu, 0x3fu, 0x61u, 0x08u, 0x28u,
    0xd8u, 0xb8u, 0x00u, 0x01u, 0x3fu, 0xe1u, 0x20u, 0x86u, 0x0du, 0x88u, 0x40u, 0x18u, 0x80u, 0x0du, 0x07u, 0x02u,
    0x00u, 0x00u, 0x00u, 0x0bu, 0x00u, 0x00u, 0x00u, 0x86u, 0x40u, 0x3cu, 0x3fu, 0xd2u, 0xd8u, 0xc1u, 0x80u, 0x0cu,
    0x97u, 0x29u, 0x0cu, 0x11u, 0x21u, 0xd9u, 0x42u, 0xf1u, 0xfcu, 0x0eu, 0x35u, 0x59u, 0x81u, 0x80u, 0x34u, 0x66u,
    0x30u, 0x18u, 0xc8u, 0x60u, 0x04u, 0x83u, 0x43u, 0x4du, 0x07u, 0x50u, 0x10u, 0xcdu, 0x14u, 0x61u, 0x96u, 0x30u,
    0x54u, 0xc0u, 0x02u, 0x00u, 0x00u, 0x00u, 0x00u, 0x71u, 0x20u, 0x00u, 0x00u, 0x03u, 0x00u, 0x00u, 0x00u, 0x32u,
    0x0eu, 0x10u, 0x22u, 0x84u, 0x00u, 0xceu, 0x03u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x65u,
    0x0cu, 0x00u, 0x00u, 0x1fu, 0x00u, 0x00u, 0x00u, 0x12u, 0x03u, 0x94u, 0xf0u, 0x00u, 0x00u, 0x00u, 0x00u, 0x03u,
    0x00u, 0x00u, 0x00u, 0x05u, 0x00u, 0x00u, 0x00u, 0x06u, 0x00u, 0x00u, 0x00u, 0x4cu, 0x00u, 0x00u, 0x00u, 0x01u,
    0x00u, 0x00u, 0x00u, 0x58u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x58u, 0x00u, 0x00u, 0x00u, 0x01u,
    0x00u, 0x00u, 0x00u, 0x70u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x0bu, 0x00u, 0x00u, 0x00u, 0x15u,
    0x00u, 0x00u, 0x00u, 0x20u, 0x00u, 0x00u, 0x00u, 0x0du, 0x00u, 0x00u, 0x00u, 0x05u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x00u, 0x00u, 0x00u, 0x70u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x01u,
    0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x05u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x00u, 0x00u, 0x00u, 0x05u, 0x00u, 0x00u, 0x00u, 0xffu, 0xffu, 0xffu, 0xffu, 0x00u, 0x24u, 0x00u, 0x00u, 0x00u,
    0x00u, 0x00u, 0x00u, 0x5du, 0x0cu, 0x00u, 0x00u, 0x0fu, 0x00u, 0x00u, 0x00u, 0x12u, 0x03u, 0x94u, 0x6du, 0x00u,
    0x00u, 0x00u, 0x00u, 0x6bu, 0x5fu, 0x61u, 0x64u, 0x64u, 0x31u, 0x38u, 0x2eu, 0x31u, 0x2eu, 0x33u, 0x61u, 0x69u,
    0x72u, 0x36u, 0x34u, 0x2du, 0x61u, 0x70u, 0x70u, 0x6cu, 0x65u, 0x2du, 0x69u, 0x6fu, 0x73u, 0x32u, 0x37u, 0x2eu,
    0x30u, 0x2eu, 0x30u, 0x6du, 0x32u, 0x61u, 0x5fu, 0x65u, 0x32u, 0x65u, 0x2eu, 0x6du, 0x65u, 0x74u, 0x61u, 0x6cu,
    0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x00u, 0x00u, 0x00u,
};
#endif

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [--fake] [--caps] [--c01] [--render-smoke] [--gmem-smoke] "
            "[--iosurface-roundtrip] [--compile-smoke] [--plugin-smoke] [--wait-service] "
            "[--all] [--json] [--elements N] [--service NAME] [--open-type N] "
            "[--abi auto|v1|v2] [--tunnel-magic HEX]\n",
            prog);
}

static bool parse_u32_arg(const char *raw, uint32_t *out_val) {
    if (!raw || raw[0] == '\0' || !out_val) {
        return false;
    }
    char *endp = NULL;
    unsigned long v = strtoul(raw, &endp, 0);
    if (endp == raw || *endp != '\0' || v > UINT32_MAX) {
        return false;
    }
    *out_val = (uint32_t)v;
    return true;
}

static bool parse_args(int argc, char **argv, struct probe_options *opt) {
    memset(opt, 0, sizeof(*opt));
    opt->elements = 4096u;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--fake") == 0) {
            opt->use_fake = true;
        } else if (strcmp(argv[i], "--caps") == 0) {
            opt->run_caps = true;
        } else if (strcmp(argv[i], "--c01") == 0) {
            opt->run_c01 = true;
        } else if (strcmp(argv[i], "--render-smoke") == 0) {
            opt->run_render_smoke = true;
        } else if (strcmp(argv[i], "--gmem-smoke") == 0) {
            opt->run_gmem_smoke = true;
        } else if (strcmp(argv[i], "--iosurface-roundtrip") == 0) {
            opt->run_iosurface_rt = true;
        } else if (strcmp(argv[i], "--compile-smoke") == 0) {
            opt->run_compile_smoke = true;
        } else if (strcmp(argv[i], "--plugin-smoke") == 0) {
            opt->run_plugin_smoke = true;
        } else if (strcmp(argv[i], "--wait-service") == 0) {
            opt->wait_service = true;
        } else if (strcmp(argv[i], "--all") == 0) {
            opt->run_caps = true;
            opt->run_c01 = true;
            opt->run_render_smoke = true;
            opt->run_gmem_smoke = true;
            opt->run_iosurface_rt = true;
#ifdef M2A_ENABLE_COMPILER
            opt->run_compile_smoke = true;
#endif
        } else if (strcmp(argv[i], "--json") == 0) {
            opt->json_out = true;
        } else if (strcmp(argv[i], "--elements") == 0 && (i + 1) < argc) {
            char *endp = NULL;
            unsigned long v = strtoul(argv[++i], &endp, 0);
            if (endp == argv[i] || *endp != '\0' || v == 0ul || v > 1048576ul) {
                return false;
            }
            opt->elements = (uint32_t)v;
        } else if (strcmp(argv[i], "--service") == 0 && (i + 1) < argc) {
            opt->service_name = argv[++i];
        } else if (strcmp(argv[i], "--open-type") == 0 && (i + 1) < argc) {
            if (!parse_u32_arg(argv[++i], &opt->open_type)) {
                return false;
            }
            opt->has_open_type = true;
        } else if (strcmp(argv[i], "--abi") == 0 && (i + 1) < argc) {
            const char *m = argv[++i];
            if (strcmp(m, "auto") == 0 || strcmp(m, "0") == 0) {
                opt->abi_mode = M2A_IOS_ABI_AUTO;
            } else if (strcmp(m, "v1") == 0 || strcmp(m, "1") == 0) {
                opt->abi_mode = M2A_IOS_ABI_V1;
            } else if (strcmp(m, "v2") == 0 || strcmp(m, "2") == 0) {
                opt->abi_mode = M2A_IOS_ABI_V2;
            } else {
                return false;
            }
            opt->has_abi_mode = true;
        } else if (strcmp(argv[i], "--tunnel-magic") == 0 && (i + 1) < argc) {
            if (!parse_u32_arg(argv[++i], &opt->tunnel_magic)) {
                return false;
            }
            opt->has_tunnel_magic = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            return false;
        } else {
            fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            return false;
        }
    }

    if (!opt->run_caps && !opt->run_c01 && !opt->run_render_smoke &&
        !opt->run_gmem_smoke && !opt->run_iosurface_rt && !opt->run_compile_smoke &&
        !opt->run_plugin_smoke) {
        opt->run_caps = true;
    }
    return true;
}

static m2a_status_t run_c01_pm4(struct m2a_device *dev, void *tr_ctx, bool use_fake,
                                uint32_t num_elements, struct m2a_scenario_result *out) {
    struct m2a_scenario_result res;
    memset(&res, 0, sizeof(res));
    res.name = "C01_Compute_SSBO_Int_FP32_PM4";
    uint32_t n_elems = (num_elements + 63u) & ~63u;
    res.elements = n_elems;

    const uint32_t *sh_words = NULL;
    uint32_t sh_count = 0u;
    m2a_c01_reference_shader(&sh_words, &sh_count);

    struct m2a_desc_heap *tex_heap = NULL;
    struct m2a_desc_heap *samp_heap = NULL;
    struct m2a_bo *shader_bo = NULL;
    struct m2a_bo *src_bo = NULL;
    struct m2a_bo *dst_bo = NULL;
    struct m2a_bo *ts_bo = NULL;
    struct m2a_queue *q = NULL;
    struct m2a_cmdbuf *cb = NULL;
    uint64_t buf_bytes = (uint64_t)n_elems * 8ULL;

    struct m2a_ios_transport_stats before_stats;
    memset(&before_stats, 0, sizeof(before_stats));
    if (!use_fake && tr_ctx) {
        (void)m2a_ios_adreno_get_stats(tr_ctx, &before_stats);
    }

    struct m2a_desc_heap_config tcfg = {
        .kind = M2A_DESC_HEAP_TEXTURE,
        .max_slots = 32u,
        .chunk_slots = 16u,
    };
    struct m2a_desc_heap_config scfg = {
        .kind = M2A_DESC_HEAP_SAMPLER,
        .max_slots = 16u,
        .chunk_slots = 16u,
    };
    m2a_status_t st = m2a_desc_heap_create(dev, &tcfg, &tex_heap);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_desc_heap_create(dev, &scfg, &samp_heap);
    if (st != M2A_OK) {
        goto cleanup;
    }

    st = m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &shader_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_bo_alloc(dev, buf_bytes, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &src_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_bo_alloc(dev, buf_bytes, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &dst_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_bo_alloc(dev, 64ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &ts_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }

    struct a7xx_sampler_desc sd;
    memset(&sd, 0, sizeof(sd));
    sd.mag_filter = A7XX_TEX_FILTER_NEAREST;
    sd.min_filter = A7XX_TEX_FILTER_NEAREST;
    sd.wrap_s = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    sd.wrap_t = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    sd.wrap_r = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    sd.max_aniso = 1u;
    uint64_t samp_id = 0u;
    st = m2a_desc_heap_alloc_slot(samp_heap, &samp_id);
    if (st != M2A_OK) {
        goto cleanup;
    }
    uint32_t samp_dw[4];
    a7xx_pack_tex_samp16(samp_dw, &sd);
    st = m2a_desc_heap_write_slot(samp_heap, samp_id, samp_dw, sizeof(samp_dw));
    if (st != M2A_OK) {
        goto cleanup;
    }

    void *sh_ptr = m2a_bo_cpu_map(shader_bo);
    if (!sh_ptr) {
        st = M2A_ERR_IO;
        goto cleanup;
    }
    memcpy(sh_ptr, sh_words, (size_t)sh_count * 4u);
    m2a_bo_sync_cache(shader_bo, 0u, (uint64_t)sh_count * 4u, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(src_bo, 0u, buf_bytes, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(dst_bo, 0u, buf_bytes, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(ts_bo, 0u, 64u, M2A_CACHE_CLEAN);

    st = m2a_queue_create(dev, 0u, &q);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_cmdbuf_begin(q, &cb);
    if (st != M2A_OK) {
        goto cleanup;
    }

    const uint32_t consts[4] = { 0x00010003u, 0x13572468u, 0x3fe00000u, 0xc0500000u };
    const struct m2a_compute_buf_binding bindings[2] = {
        { .set = 0u, .slot = 0u, .kind = M2A_BINDLESS_BUF_IBO_RO,
          .bo = src_bo, .size_bytes = buf_bytes, .elem_bytes = 4u },
        { .set = 0u, .slot = 1u, .kind = M2A_BINDLESS_BUF_IBO_RW,
          .bo = dst_bo, .size_bytes = buf_bytes, .elem_bytes = 4u },
    };

    struct m2a_compute_dispatch disp;
    memset(&disp, 0, sizeof(disp));
    disp.shader_bo = shader_bo;
    disp.shader_bytes = sh_count * 4u;
    disp.full_regs = 3u;
    disp.branchstack = 1u;
    disp.constlen_vec4 = 4u;
    disp.merged_regs = true;
    disp.early_preamble = true;
    disp.local_id_regid = 0x00u;
    disp.linear_local_id_regid = 0xfcu;
    disp.workgroup_id_regid = 0xc0u;
    disp.workgroup_size_regid = 0xfcu;
    disp.workgroup_offset_regid = 0xfcu;
    disp.uses_bindless_ibo = true;
    disp.uses_bindless_tex = true;
    disp.uses_bindless_samp = true;
    disp.num_ibo = 2u;
    disp.num_samp = 1u;
    disp.local_size[0] = 64u;
    disp.local_size[1] = 1u;
    disp.local_size[2] = 1u;
    disp.workgroups[0] = n_elems / 64u;
    disp.workgroups[1] = 1u;
    disp.workgroups[2] = 1u;
    disp.const_dwords = consts;
    disp.const_dword_count = 4u;
    disp.bindings = bindings;
    disp.binding_count = 2u;
    disp.texture_heap = tex_heap;
    disp.sampler_heap = samp_heap;
    disp.timestamp_bo = ts_bo;

    m2a_a7xx_hw_ops()->emit_compute(cb, &disp);
    a7xx_cb_ensure_end_flush(cb);

    uint64_t epoch = 0u;
    st = m2a_cmdbuf_commit(cb, &epoch);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_cmdbuf_wait_completed(cb, UINT64_MAX);
    if (st != M2A_OK) {
        goto cleanup;
    }

    if (use_fake) {
#ifdef M2A_HAS_FAKE_TRANSPORT
        struct m2a_fake_fault_info fault;
        bool has_fault = m2a_fake_a750_last_fault(tr_ctx, &fault);
        res.passed = (!has_fault && epoch > 0u);
#else
        res.passed = false;
#endif
    } else {
        struct m2a_ios_transport_stats after_stats;
        memset(&after_stats, 0, sizeof(after_stats));
        (void)m2a_ios_adreno_get_stats(tr_ctx, &after_stats);
        res.passed = (epoch > 0u && after_stats.submit_count > before_stats.submit_count);
    }
    res.status = res.passed ? M2A_OK : M2A_ERR_GPU_FAULT;
    st = res.status;

cleanup:
    res.status = st;
    if (out) {
        *out = res;
    }
    if (cb) {
        m2a_cmdbuf_release(cb);
    }
    if (q) {
        m2a_queue_destroy(q);
    }
    if (ts_bo) {
        m2a_bo_release(ts_bo);
    }
    if (dst_bo) {
        m2a_bo_release(dst_bo);
    }
    if (src_bo) {
        m2a_bo_release(src_bo);
    }
    if (shader_bo) {
        m2a_bo_release(shader_bo);
    }
    if (samp_heap) {
        m2a_desc_heap_destroy(samp_heap);
    }
    if (tex_heap) {
        m2a_desc_heap_destroy(tex_heap);
    }
    return st;
}

static m2a_status_t run_rgba8_ubwc_mipchain_probe(struct m2a_device *dev,
                                                  const struct m2a_chip_info *chip, void *tr_ctx,
                                                  bool use_fake, struct m2a_queue *q,
                                                  struct m2a_bo *src_bo, const uint8_t *src_map,
                                                  bool *out_ok) {
    *out_ok = false;
    struct m2a_ios_transport_stats before_stats;
    memset(&before_stats, 0, sizeof(before_stats));
    if (!use_fake && tr_ctx) {
        (void)m2a_ios_adreno_get_stats(tr_ctx, &before_stats);
    }

    struct a7xx_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.format = M2A_FMT_RGBA8_UNORM;
    td.type = A7XX_TEX_TYPE_2D;
    td.width = 256u;
    td.height = 256u;
    td.mip_levels = 9u;
    td.array_layers = 1u;
    td.samples = 1u;
    td.usage_flags =
        M2A_TEX_USAGE_ALLOW_UBWC | M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET;

    struct a7xx_tex_layout tex_layout;
    m2a_status_t st = a7xx_tex_layout_init(&tex_layout, &td, chip);
    if (st != M2A_OK) {
        return st;
    }
    if (!tex_layout.ubwc_enabled || tex_layout.tile_all ||
        a7xx_tex_mip_tile_mode(&tex_layout, 4u) != A7XX_TILE_3 ||
        a7xx_tex_mip_tile_mode(&tex_layout, 5u) != A7XX_TILE_LINEAR) {
        return M2A_ERR_UNSUPPORTED;
    }

    struct m2a_bo *tex_a = NULL;
    struct m2a_bo *tex_b = NULL;
    struct m2a_bo *rb_bo = NULL;
    struct m2a_cmdbuf *cb1 = NULL;
    struct m2a_cmdbuf *cb2 = NULL;
    bool backend_ok = false;
    bool p4_ok = false;
    bool p5_ok = false;
    uint64_t tex_bytes = tex_layout.total_size > 4096ULL ? tex_layout.total_size : 4096ULL;

    st = m2a_bo_alloc(dev, tex_bytes, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &tex_a);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_bo_alloc(dev, tex_bytes, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &tex_b);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rb_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }

    void *map_a = m2a_bo_cpu_map(tex_a);
    void *map_b = m2a_bo_cpu_map(tex_b);
    uint8_t *rb_map = (uint8_t *)m2a_bo_cpu_map(rb_bo);
    if (!map_a || !map_b || !rb_map) {
        st = M2A_ERR_IO;
        goto cleanup;
    }
    memset(map_a, 0, (size_t)tex_bytes);
    memset(map_b, 0, (size_t)tex_bytes);
    memset(rb_map, 0, 4096u);
    m2a_bo_sync_cache(tex_a, 0ULL, tex_bytes, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(tex_b, 0ULL, tex_bytes, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(rb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    static const uint32_t k_rgba_offsets[9] = {
        0u,            /* mip 0: 256x256x4 = 262144 */
        262144u,       /* mip 1: 128x128x4 = 65536 */
        327680u,       /* mip 2: 64x64x4   = 16384 */
        344064u,       /* mip 3: 32x32x4   = 4096 */
        348160u,       /* mip 4: 16x16x4   = 1024 (UBWC) */
        349184u + 20u, /* mip 5: 8x8x4     = 256  (linear fallback, pitch=32) */
        349472u + 24u, /* mip 6: 4x4x4     = 64 */
        349568u + 28u, /* mip 7: 2x2x4     = 16 */
        349632u + 32u, /* mip 8: 1x1x4     = 4 */
    };

    st = m2a_cmdbuf_begin(q, &cb1);
    if (st != M2A_OK) {
        goto cleanup;
    }
    for (uint32_t mip = 0u; mip < 9u; mip++) {
        uint32_t dim = 256u >> mip;
        struct m2a_blit_op op;
        memset(&op, 0, sizeof(op));
        op.kind = A7XX_BLIT_COPY_BUF_TO_TEX;
        op.chip = chip;
        op.src_bo = src_bo;
        op.src_offset = (uint64_t)k_rgba_offsets[mip];
        op.src_format = M2A_FMT_RGBA8_UNORM;
        op.src_pitch = dim * 4u;
        op.dst_bo = tex_a;
        op.dst_layout = &tex_layout;
        op.dst_format = M2A_FMT_RGBA8_UNORM;
        op.dst_mip = mip;
        op.width = dim;
        op.height = dim;
        op.flush_after = true;
        a7xx_hw_emit_blit(cb1, &op);
    }
    static const uint32_t k_copy_mips[3] = {3u, 4u, 5u};
    for (uint32_t k = 0u; k < 3u; k++) {
        uint32_t mip = k_copy_mips[k];
        uint32_t dim = 256u >> mip;
        struct m2a_blit_op cp_op;
        memset(&cp_op, 0, sizeof(cp_op));
        cp_op.kind = A7XX_BLIT_COPY_TEX;
        cp_op.chip = chip;
        cp_op.src_bo = tex_a;
        cp_op.src_layout = &tex_layout;
        cp_op.src_format = M2A_FMT_RGBA8_UNORM;
        cp_op.src_mip = mip;
        cp_op.dst_bo = tex_b;
        cp_op.dst_layout = &tex_layout;
        cp_op.dst_format = M2A_FMT_RGBA8_UNORM;
        cp_op.dst_mip = mip;
        cp_op.width = dim;
        cp_op.height = dim;
        cp_op.flush_after = true;
        a7xx_hw_emit_blit(cb1, &cp_op);
    }
    a7xx_cb_ensure_end_flush(cb1);

    uint64_t ep1 = 0ULL;
    st = m2a_cmdbuf_commit(cb1, &ep1);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_cmdbuf_wait_completed(cb1, UINT64_MAX);
    if (st != M2A_OK) {
        goto cleanup;
    }

    st = m2a_cmdbuf_begin(q, &cb2);
    if (st != M2A_OK) {
        goto cleanup;
    }
    struct m2a_blit_op rb5;
    memset(&rb5, 0, sizeof(rb5));
    rb5.kind = A7XX_BLIT_COPY_TEX_TO_BUF;
    rb5.chip = chip;
    rb5.src_bo = tex_b;
    rb5.src_layout = &tex_layout;
    rb5.src_format = M2A_FMT_RGBA8_UNORM;
    rb5.src_mip = 5u;
    rb5.dst_bo = rb_bo;
    rb5.dst_offset = 0ULL;
    rb5.dst_format = M2A_FMT_RGBA8_UNORM;
    rb5.dst_pitch = 32u;
    rb5.width = 8u;
    rb5.height = 8u;
    rb5.flush_after = true;
    a7xx_hw_emit_blit(cb2, &rb5);

    struct m2a_blit_op rb4 = rb5;
    rb4.src_mip = 4u;
    rb4.dst_offset = 1024ULL;
    rb4.dst_pitch = 64u;
    rb4.width = 16u;
    rb4.height = 16u;
    a7xx_hw_emit_blit(cb2, &rb4);
    a7xx_cb_ensure_end_flush(cb2);

    uint64_t ep2 = 0ULL;
    st = m2a_cmdbuf_commit(cb2, &ep2);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_cmdbuf_wait_completed(cb2, UINT64_MAX);
    if (st != M2A_OK) {
        goto cleanup;
    }

    backend_ok = true;
    p4_ok = true;
    p5_ok = true;
    if (use_fake) {
#ifdef M2A_HAS_FAKE_TRANSPORT
        struct m2a_fake_fault_info fault;
        backend_ok = !m2a_fake_a750_last_fault(tr_ctx, &fault);
#else
        backend_ok = false;
#endif
    } else if (tr_ctx) {
        struct m2a_ios_transport_stats after_stats;
        memset(&after_stats, 0, sizeof(after_stats));
        (void)m2a_ios_adreno_get_stats(tr_ctx, &after_stats);
        backend_ok = (after_stats.submit_count >= before_stats.submit_count + 2u);
        m2a_bo_sync_cache(rb_bo, 0ULL, 2048ULL, M2A_CACHE_INVALIDATE);
        p5_ok = (memcmp(rb_map, src_map + k_rgba_offsets[5], 256u) == 0);
        p4_ok = (memcmp(rb_map + 1024u, src_map + k_rgba_offsets[4], 1024u) == 0);
    }

    *out_ok = backend_ok && p4_ok && p5_ok && (ep1 > 0ULL) && (ep2 > 0ULL);
    st = *out_ok ? M2A_OK : M2A_ERR_GPU_FAULT;

cleanup:
    {
        char note[96];
        snprintf(note, sizeof(note), "M2A_PROBE_B10B ok=%d b=%d p4=%d p5=%d st=%d",
                 *out_ok ? 1 : 0, backend_ok ? 1 : 0, p4_ok ? 1 : 0, p5_ok ? 1 : 0, (int)st);
        (void)m2a_device_send_log_note(dev, note);
    }
    if (cb2) {
        m2a_cmdbuf_release(cb2);
    }
    if (cb1) {
        m2a_cmdbuf_release(cb1);
    }
    if (rb_bo) {
        m2a_bo_release(rb_bo);
    }
    if (tex_b) {
        m2a_bo_release(tex_b);
    }
    if (tex_a) {
        m2a_bo_release(tex_a);
    }
    return st;
}

static m2a_status_t run_blit_mipchain_probe(struct m2a_device *dev, void *tr_ctx,
                                            bool use_fake, bool *out_ok) {
    *out_ok = false;
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    if (!chip) {
        return M2A_ERR_INVALID_ARG;
    }

    struct m2a_ios_transport_stats before_stats;
    memset(&before_stats, 0, sizeof(before_stats));
    if (!use_fake && tr_ctx) {
        (void)m2a_ios_adreno_get_stats(tr_ctx, &before_stats);
    }

    struct m2a_bo *src_bo = NULL;
    struct m2a_bo *tex_bo = NULL;
    struct m2a_bo *readback_bo = NULL;
    struct m2a_queue *q = NULL;
    struct m2a_cmdbuf *cb1 = NULL;
    struct m2a_cmdbuf *cb2 = NULL;
    bool backend_ok = false;
    bool pixel_ok = false;
    bool b10b_ok = false;
    int bad_idx = -1;
    uint32_t bad_got = 0u;
    uint32_t bad_exp = 0u;

    struct a7xx_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.format = M2A_FMT_R8_UNORM;
    td.type = A7XX_TEX_TYPE_2D;
    td.width = 512u;
    td.height = 512u;
    td.mip_levels = 10u;
    td.array_layers = 1u;
    td.samples = 1u;
    td.usage_flags =
        M2A_TEX_USAGE_ALLOW_UBWC | M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET;

    struct a7xx_tex_layout tex_layout;
    m2a_status_t st = a7xx_tex_layout_init(&tex_layout, &td, chip);
    if (st != M2A_OK) {
        goto cleanup;
    }

    uint64_t tex_bytes = tex_layout.total_size > 4096ULL ? tex_layout.total_size : 4096ULL;
    const uint64_t src_bytes = 524288ULL; /* 512 KiB */
    st = m2a_bo_alloc(dev, src_bytes, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &src_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_bo_alloc(dev, tex_bytes, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &tex_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &readback_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }

    uint8_t *src_map = (uint8_t *)m2a_bo_cpu_map(src_bo);
    void *tex_map = m2a_bo_cpu_map(tex_bo);
    void *rb_map = m2a_bo_cpu_map(readback_bo);
    if (!src_map || !tex_map || !rb_map) {
        st = M2A_ERR_IO;
        goto cleanup;
    }
    for (uint64_t i = 0ULL; i < src_bytes; i++) {
        src_map[i] = (uint8_t)((i * 37ULL + 0x5aULL) & 0xffULL);
    }
    memset(tex_map, 0, (size_t)tex_bytes);
    memset(rb_map, 0, 4096u);
    m2a_bo_sync_cache(src_bo, 0ULL, src_bytes, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(tex_bo, 0ULL, tex_bytes, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(readback_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    st = m2a_queue_create(dev, 0u, &q);
    if (st != M2A_OK) {
        goto cleanup;
    }

    /* CB1: 0 render passes, 10 consecutive copyFromBuffer:toTexture: blits across mips 0..9. */
    st = m2a_cmdbuf_begin(q, &cb1);
    if (st != M2A_OK) {
        goto cleanup;
    }

    static const uint32_t k_src_offsets[10] = {
        0u,            /* mip 0: 512x512 = 262144 */
        262144u,       /* mip 1: 256x256 = 65536 */
        327680u,       /* mip 2: 128x128 = 16384 */
        344064u,       /* mip 3: 64x64   = 4096 */
        348160u,       /* mip 4: 32x32   = 1024 (64B-aligned offset, unaligned pitch 32) */
        349184u + 17u, /* mip 5: 16x16   = 256 (unaligned offset + unaligned pitch 16) */
        349472u + 19u, /* mip 6: 8x8     = 64 */
        349568u + 23u, /* mip 7: 4x4     = 16 */
        349632u + 29u, /* mip 8: 2x2     = 4 */
        349696u + 31u, /* mip 9: 1x1     = 1 */
    };

    for (uint32_t mip = 0u; mip < 10u; mip++) {
        uint32_t dim = 512u >> mip;
        struct m2a_blit_op op;
        memset(&op, 0, sizeof(op));
        op.kind = A7XX_BLIT_COPY_BUF_TO_TEX;
        op.chip = chip;
        op.src_bo = src_bo;
        op.src_offset = (uint64_t)k_src_offsets[mip];
        op.src_format = M2A_FMT_R8_UNORM;
        op.src_pitch = dim;
        op.dst_bo = tex_bo;
        op.dst_layout = &tex_layout;
        op.dst_format = M2A_FMT_R8_UNORM;
        op.dst_mip = mip;
        op.width = dim;
        op.height = dim;
        op.flush_after = true;
        a7xx_hw_emit_blit(cb1, &op);
    }
    a7xx_cb_ensure_end_flush(cb1);

    uint64_t ep1 = 0ULL;
    st = m2a_cmdbuf_commit(cb1, &ep1);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_cmdbuf_wait_completed(cb1, UINT64_MAX);
    if (st != M2A_OK) {
        goto cleanup;
    }

    /* CB2: read back mip 4 (32x32, unaligned dst_pitch = 32) into readback_bo. */
    st = m2a_cmdbuf_begin(q, &cb2);
    if (st != M2A_OK) {
        goto cleanup;
    }
    struct m2a_blit_op rb_op;
    memset(&rb_op, 0, sizeof(rb_op));
    rb_op.kind = A7XX_BLIT_COPY_TEX_TO_BUF;
    rb_op.chip = chip;
    rb_op.src_bo = tex_bo;
    rb_op.src_layout = &tex_layout;
    rb_op.src_format = M2A_FMT_R8_UNORM;
    rb_op.src_mip = 4u;
    rb_op.dst_bo = readback_bo;
    rb_op.dst_offset = 0ULL;
    rb_op.dst_format = M2A_FMT_R8_UNORM;
    rb_op.dst_pitch = 32u;
    rb_op.width = 32u;
    rb_op.height = 32u;
    rb_op.flush_after = true;
    a7xx_hw_emit_blit(cb2, &rb_op);
    a7xx_cb_ensure_end_flush(cb2);

    uint64_t ep2 = 0ULL;
    st = m2a_cmdbuf_commit(cb2, &ep2);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_cmdbuf_wait_completed(cb2, UINT64_MAX);
    if (st != M2A_OK) {
        goto cleanup;
    }

    backend_ok = true;
    pixel_ok = true;
    if (use_fake) {
#ifdef M2A_HAS_FAKE_TRANSPORT
        struct m2a_fake_fault_info fault;
        backend_ok = !m2a_fake_a750_last_fault(tr_ctx, &fault);
#else
        backend_ok = false;
#endif
    } else if (tr_ctx) {
        struct m2a_ios_transport_stats after_stats;
        memset(&after_stats, 0, sizeof(after_stats));
        (void)m2a_ios_adreno_get_stats(tr_ctx, &after_stats);
        backend_ok = (after_stats.submit_count >= before_stats.submit_count + 2u);
        m2a_bo_sync_cache(readback_bo, 0ULL, 1024ULL, M2A_CACHE_INVALIDATE);
        const uint8_t *got = (const uint8_t *)rb_map;
        const uint8_t *exp = src_map + k_src_offsets[4];
        for (uint32_t i = 0u; i < 1024u; i++) {
            if (got[i] != exp[i]) {
                pixel_ok = false;
                bad_idx = (int)i;
                bad_got = (uint32_t)got[i];
                bad_exp = (uint32_t)exp[i];
                break;
            }
        }
    }

    bool b10_ok = backend_ok && pixel_ok && (ep1 > 0ULL) && (ep2 > 0ULL);
    if (b10_ok) {
        st = run_rgba8_ubwc_mipchain_probe(dev, chip, tr_ctx, use_fake, q, src_bo, src_map, &b10b_ok);
    } else {
        (void)run_rgba8_ubwc_mipchain_probe(dev, chip, tr_ctx, use_fake, q, src_bo, src_map, &b10b_ok);
    }

    *out_ok = b10_ok && b10b_ok;
    st = *out_ok ? M2A_OK : M2A_ERR_GPU_FAULT;

cleanup:
    {
        char done_note[96];
        snprintf(done_note, sizeof(done_note),
                 "M2A_PROBE_B10 ok=%d b=%d p=%d idx=%d g=0x%02x e=0x%02x b10b=%d st=%d",
                 *out_ok ? 1 : 0, backend_ok ? 1 : 0, pixel_ok ? 1 : 0,
                 bad_idx, bad_got, bad_exp, b10b_ok ? 1 : 0, (int)st);
        (void)m2a_device_send_log_note(dev, done_note);
    }
    if (cb2) {
        m2a_cmdbuf_release(cb2);
    }
    if (cb1) {
        m2a_cmdbuf_release(cb1);
    }
    if (q) {
        m2a_queue_destroy(q);
    }
    if (readback_bo) {
        m2a_bo_release(readback_bo);
    }
    if (tex_bo) {
        m2a_bo_release(tex_bo);
    }
    if (src_bo) {
        m2a_bo_release(src_bo);
    }
    return st;
}

static m2a_status_t run_render_smoke(struct m2a_device *dev, void *tr_ctx, bool use_fake,
                                     struct render_smoke_result *out) {
    memset(out, 0, sizeof(*out));
    out->executed = true;

    struct m2a_desc_heap *tex_heap = NULL;
    struct m2a_desc_heap *samp_heap = NULL;
    struct m2a_residency_set *rs = NULL;
    struct m2a_bo *rt_bo = NULL;
    struct m2a_bo *blit_dst_bo = NULL;
    struct m2a_bo *vs_bo = NULL;
    struct m2a_bo *fs_bo = NULL;
    struct m2a_bo *vb_bo = NULL;
    struct m2a_bo *ts_bo = NULL;
    struct m2a_queue *q = NULL;
    struct m2a_cmdbuf *cb = NULL;

    struct m2a_ios_transport_stats before_stats;
    memset(&before_stats, 0, sizeof(before_stats));
    if (!use_fake && tr_ctx) {
        (void)m2a_ios_adreno_get_stats(tr_ctx, &before_stats);
    }

    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);

    struct m2a_desc_heap_config tcfg = {
        .kind = M2A_DESC_HEAP_TEXTURE,
        .max_slots = 64u,
        .chunk_slots = 16u,
    };
    struct m2a_desc_heap_config scfg = {
        .kind = M2A_DESC_HEAP_SAMPLER,
        .max_slots = 32u,
        .chunk_slots = 16u,
    };

    m2a_status_t st = m2a_desc_heap_create(dev, &tcfg, &tex_heap);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_desc_heap_create(dev, &scfg, &samp_heap);
    if (st != M2A_OK) {
        goto cleanup;
    }

    struct a7xx_tex_desc tdesc;
    memset(&tdesc, 0, sizeof(tdesc));
    tdesc.format = M2A_FMT_RGBA8_UNORM;
    tdesc.type = A7XX_TEX_TYPE_2D;
    tdesc.width = 64u;
    tdesc.height = 64u;
    tdesc.mip_levels = 1u;
    tdesc.array_layers = 1u;
    tdesc.samples = 1u;
    tdesc.usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET |
                        M2A_TEX_USAGE_ALLOW_UBWC;

    struct a7xx_tex_layout rt_layout;
    st = a7xx_tex_layout_init(&rt_layout, &tdesc, chip);
    if (st != M2A_OK) {
        goto cleanup;
    }
    out->ubwc_enabled = rt_layout.ubwc_enabled;

    struct a7xx_tex_desc blit_tdesc = tdesc;
    blit_tdesc.usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_LINEAR;
    struct a7xx_tex_layout blit_layout;
    st = a7xx_tex_layout_init(&blit_layout, &blit_tdesc, chip);
    if (st != M2A_OK) {
        goto cleanup;
    }

    uint64_t rt_bytes = rt_layout.total_size > 4096ULL ? rt_layout.total_size : 4096ULL;
    uint64_t blit_bytes = blit_layout.total_size > 4096ULL ? blit_layout.total_size : 4096ULL;

    st = m2a_bo_alloc(dev, rt_bytes, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rt_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_bo_alloc(dev, blit_bytes, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &blit_dst_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_bo_alloc(dev, 64ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &ts_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }

    void *vs_map = m2a_bo_cpu_map(vs_bo);
    void *fs_map = m2a_bo_cpu_map(fs_bo);
    void *vb_map = m2a_bo_cpu_map(vb_bo);
    if (!vs_map || !fs_map || !vb_map) {
        st = M2A_ERR_IO;
        goto cleanup;
    }
    memcpy(vs_map, vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(fs_map, fs_col_bin, sizeof(fs_col_bin));
    memset(vb_map, 0, 1024u);
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 1024ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(rt_bo, 0ULL, rt_bytes, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(blit_dst_bo, 0ULL, blit_bytes, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(ts_bo, 0ULL, 64ULL, M2A_CACHE_CLEAN);

    /* Pack real A750 TEX_CONST64 + TEX_SAMP16 into Global Descriptor Heaps Set 3/4 */
    uint64_t tex_id = 0u;
    st = m2a_desc_heap_alloc_slot(tex_heap, &tex_id);
    if (st != M2A_OK) {
        goto cleanup;
    }
    struct a7xx_tex_view_desc view;
    memset(&view, 0, sizeof(view));
    view.layout = &rt_layout;
    view.base_iova = rt_bo->iova;
    view.mip_count = 1u;
    view.layer_count = 1u;
    view.swiz[0] = A7XX_TEX_SWIZ_X;
    view.swiz[1] = A7XX_TEX_SWIZ_Y;
    view.swiz[2] = A7XX_TEX_SWIZ_Z;
    view.swiz[3] = A7XX_TEX_SWIZ_W;
    uint32_t tex_const[16];
    st = a7xx_pack_tex_const64(tex_const, &view);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_desc_heap_write_slot(tex_heap, tex_id, tex_const, sizeof(tex_const));
    if (st != M2A_OK) {
        goto cleanup;
    }

    uint64_t samp_id = 0u;
    st = m2a_desc_heap_alloc_slot(samp_heap, &samp_id);
    if (st != M2A_OK) {
        goto cleanup;
    }
    struct a7xx_sampler_desc sdesc;
    memset(&sdesc, 0, sizeof(sdesc));
    sdesc.mag_filter = A7XX_TEX_FILTER_LINEAR;
    sdesc.min_filter = A7XX_TEX_FILTER_LINEAR;
    sdesc.mip_filter = A7XX_MIPFILTER_NONE;
    sdesc.wrap_s = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    sdesc.wrap_t = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    sdesc.wrap_r = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    sdesc.max_aniso = 1u;
    uint32_t samp_dw[4];
    a7xx_pack_tex_samp16(samp_dw, &sdesc);
    st = m2a_desc_heap_write_slot(samp_heap, samp_id, samp_dw, sizeof(samp_dw));
    if (st != M2A_OK) {
        goto cleanup;
    }

    /* Bake real A750 graphics pipeline & CSOs */
    struct a7xx_graphics_pipeline_desc pdesc;
    memset(&pdesc, 0, sizeof(pdesc));
    fill_vs_pos_col_desc(&pdesc.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pdesc.fs, fs_bo, 0ULL);
    pdesc.prim_type = A7XX_PRIM_TRILIST;
    pdesc.mrt_count = 1u;
    pdesc.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pdesc.chip = chip;

    struct a7xx_graphics_pipeline pipe;
    st = a7xx_graphics_pipeline_bake(&pipe, &pdesc);
    if (st != M2A_OK) {
        goto cleanup;
    }
    out->pipeline_dwords = pipe.prog_dwords;

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;

    struct a7xx_rasterizer_desc rd = { .cull_mode = A7XX_CULL_NONE, .depth_clip_enable = true };
    struct a7xx_blend_desc bd = { .mrt_count = 1u, .sample_mask = 0xffffu };
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_depth_stencil_desc dsd = { .depth_compare_op = A7XX_CMP_ALWAYS };
    struct a7xx_viewport_scissor_desc vpd = { .viewport_count = 1u };
    vpd.viewports[0] = (struct a7xx_viewport){ 0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f };
    vpd.scissors[0] = (struct a7xx_scissor){ 0u, 0u, 64u, 64u };
    struct a7xx_vertex_input_desc vid = { .binding_count = 1u, .attrib_count = 2u };
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){ 0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u };
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){ 1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u };

    if (a7xx_rasterizer_cso_bake(&rast, &rd) != M2A_OK ||
        a7xx_blend_cso_bake(&blend, &bd) != M2A_OK ||
        a7xx_depth_stencil_cso_bake(&ds, &dsd) != M2A_OK ||
        a7xx_viewport_scissor_cso_bake(&vp, &vpd) != M2A_OK ||
        a7xx_vertex_input_cso_bake(&vi, &vid) != M2A_OK) {
        st = M2A_ERR_INVALID_ARG;
        goto cleanup;
    }

    rs = m2a_residency_set_create(dev);
    if (!rs) {
        st = M2A_ERR_NO_MEM;
        goto cleanup;
    }
    st = m2a_residency_set_add_bo(rs, rt_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_residency_set_add_bo(rs, blit_dst_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    (void)m2a_residency_set_commit(rs);

    st = m2a_queue_create(dev, 0u, &q);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_cmdbuf_begin(q, &cb);
    if (st != M2A_OK) {
        goto cleanup;
    }

    st = m2a_cmdbuf_use_residency(cb, rs);
    if (st != M2A_OK) {
        goto cleanup;
    }
    m2a_desc_heap_sync_for_gpu(tex_heap);
    m2a_desc_heap_sync_for_gpu(samp_heap);
    st = m2a_cmdbuf_use_desc_heap(cb, tex_heap);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_cmdbuf_use_desc_heap(cb, samp_heap);
    if (st != M2A_OK) {
        goto cleanup;
    }

    /* Emit real Direct Sysmem render pass */
    struct m2a_render_pass pass;
    memset(&pass, 0, sizeof(pass));
    pass.width = 64u;
    pass.height = 64u;
    pass.color_count = 1u;
    pass.colors[0].bo = rt_bo;
    pass.colors[0].layout = &rt_layout;
    pass.colors[0].format = M2A_FMT_RGBA8_UNORM;
    pass.colors[0].load_op = A7XX_LOAD_CLEAR;
    pass.colors[0].store_op = A7XX_STORE_STORE;
    pass.colors[0].clear_color[0] = 0.25f;
    pass.colors[0].clear_color[3] = 1.0f;
    pass.timestamp_bo = ts_bo;
    pass.chip = chip;

    struct a7xx_render_encoder *renc = NULL;
    st = a7xx_render_pass_begin(cb, &pass, &renc);
    if (st != M2A_OK) {
        goto cleanup;
    }
    a7xx_render_bind_pipeline(renc, &pipe);
    a7xx_render_bind_rasterizer(renc, &rast);
    a7xx_render_bind_blend(renc, &blend);
    a7xx_render_bind_depth_stencil(renc, &ds);
    a7xx_render_bind_viewport_scissor(renc, &vp);
    a7xx_render_bind_vertex_input(renc, &vi);
    a7xx_render_bind_vb(renc, 0u, vb_bo, 0ULL, 1024u, 32u);
    a7xx_gfx_state_bind_bindless(&renc->gfx, 3u, m2a_desc_heap_base_iova(tex_heap),
                                 M2A_BINDLESS_DESCRIPTOR_64B);
    a7xx_gfx_state_bind_bindless(&renc->gfx, 4u, m2a_desc_heap_base_iova(samp_heap),
                                 M2A_BINDLESS_DESCRIPTOR_16B);
    a7xx_render_draw(renc, 3u, 1u, 0u, 0u);
    st = a7xx_render_pass_end(renc);
    if (st != M2A_OK) {
        goto cleanup;
    }

    /* Follow render pass with a real 2D hardware blit (resolving hazard via m2a_flush_state) */
    struct m2a_blit_op blit_op;
    memset(&blit_op, 0, sizeof(blit_op));
    blit_op.kind = A7XX_BLIT_COPY_TEX;
    blit_op.chip = chip;
    blit_op.src_bo = rt_bo;
    blit_op.src_layout = &rt_layout;
    blit_op.src_format = M2A_FMT_RGBA8_UNORM;
    blit_op.dst_bo = blit_dst_bo;
    blit_op.dst_layout = &blit_layout;
    blit_op.dst_format = M2A_FMT_RGBA8_UNORM;
    blit_op.width = 64u;
    blit_op.height = 64u;
    blit_op.flush_after = true;
    a7xx_hw_emit_blit(cb, &blit_op);

    st = m2a_cmdbuf_defer_heap_slot(cb, tex_heap, tex_id);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_cmdbuf_defer_heap_slot(cb, samp_heap, samp_id);
    if (st != M2A_OK) {
        goto cleanup;
    }
    a7xx_cb_ensure_end_flush(cb);

    st = m2a_cmdbuf_commit(cb, &out->epoch);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_cmdbuf_wait_completed(cb, UINT64_MAX);
    if (st != M2A_OK) {
        goto cleanup;
    }

    out->tex_heap_base = m2a_desc_heap_base_iova(tex_heap);
    out->samp_heap_base = m2a_desc_heap_base_iova(samp_heap);
    out->residency_count = m2a_residency_set_count(rs);

    bool backend_ok = true;
    if (use_fake) {
#ifdef M2A_HAS_FAKE_TRANSPORT
        struct m2a_fake_fault_info fault;
        backend_ok = !m2a_fake_a750_last_fault(tr_ctx, &fault);
#else
        backend_ok = false;
#endif
    } else if (tr_ctx) {
        struct m2a_ios_transport_stats after_stats;
        memset(&after_stats, 0, sizeof(after_stats));
        (void)m2a_ios_adreno_get_stats(tr_ctx, &after_stats);
        backend_ok = (after_stats.submit_count > before_stats.submit_count);
    }

    out->blit_b10_ok = false;
    (void)run_blit_mipchain_probe(dev, tr_ctx, use_fake, &out->blit_b10_ok);

    out->passed = backend_ok && (out->epoch > 0u) && (out->residency_count == 2u) &&
                  (out->tex_heap_base != 0ULL) && (out->samp_heap_base != 0ULL) &&
                  (out->pipeline_dwords > 0u) && out->blit_b10_ok;
    st = out->passed ? M2A_OK : M2A_ERR_GPU_FAULT;

cleanup:
    out->status = st;
    if (cb) {
        m2a_cmdbuf_release(cb);
    }
    if (q) {
        m2a_queue_destroy(q);
    }
    if (rs) {
        m2a_residency_set_release(rs);
    }
    if (ts_bo) {
        m2a_bo_release(ts_bo);
    }
    if (vb_bo) {
        m2a_bo_release(vb_bo);
    }
    if (fs_bo) {
        m2a_bo_release(fs_bo);
    }
    if (vs_bo) {
        m2a_bo_release(vs_bo);
    }
    if (blit_dst_bo) {
        m2a_bo_release(blit_dst_bo);
    }
    if (rt_bo) {
        m2a_bo_release(rt_bo);
    }
    if (samp_heap) {
        m2a_desc_heap_destroy(samp_heap);
    }
    if (tex_heap) {
        m2a_desc_heap_destroy(tex_heap);
    }
    return st;
}

static uint32_t gmem_smoke_count_marker(const uint32_t *words, uint32_t count,
                                        uint32_t mask, uint32_t match_val) {
    uint32_t hits = 0u;
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t w = words[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            i += (w & 0x7fu);
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t n = w & 0x3fffu;
            uint32_t op = (w >> 16) & 0x7fu;
            if (op == M2A_CP_SET_MARKER && n > 0u && i + 1u < count &&
                (words[i + 1u] & mask) == match_val) {
                hits++;
            }
            i += n;
        }
    }
    return hits;
}

static uint32_t gmem_smoke_count_vgt_blit(const uint32_t *words, uint32_t count,
                                          uint32_t blit_type) {
    uint32_t cur_type = 0xffffffffu;
    uint32_t hits = 0u;
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t w = words[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t n = w & 0x7fu;
            uint32_t base = (w >> 8) & 0x3ffffu;
            for (uint32_t k = 0u; k < n && i + 1u + k < count; k++) {
                if (base + k == M2A_REG_A7XX_RB_BLIT_INFO) {
                    cur_type = words[i + 1u + k] & 0x3u;
                }
            }
            i += n;
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t n = w & 0x3fffu;
            uint32_t op = (w >> 16) & 0x7fu;
            if (op == M2A_CP_EVENT_WRITE7 && n >= 1u && i + 1u < count) {
                uint32_t ev = words[i + 1u] & M2A_CP_EVENT_WRITE7_0_EVENT__MASK;
                if (ev == M2A_VGT_BLIT && cur_type == blit_type) {
                    hits++;
                }
            }
            i += n;
        }
    }
    return hits;
}

static m2a_status_t run_gmem_4draw_probe(struct m2a_device *dev, void *tr_ctx,
                                         bool use_fake, bool *out_ok) {
    *out_ok = false;
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    if (!chip) {
        return M2A_ERR_INVALID_ARG;
    }

    struct m2a_ios_transport_stats before_stats;
    memset(&before_stats, 0, sizeof(before_stats));
    if (!use_fake && tr_ctx) {
        (void)m2a_ios_adreno_get_stats(tr_ctx, &before_stats);
    }

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *vb_bo = NULL, *ib_bo = NULL, *rt0_bo = NULL;
    struct m2a_queue *q = NULL;
    struct m2a_cmdbuf *cb = NULL;
    m2a_status_t st = m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &ib_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }

    void *vs_map = m2a_bo_cpu_map(vs_bo);
    void *fs_map = m2a_bo_cpu_map(fs_bo);
    float *vb_f = (float *)m2a_bo_cpu_map(vb_bo);
    uint16_t *ib_u16 = (uint16_t *)m2a_bo_cpu_map(ib_bo);
    if (!vs_map || !fs_map || !vb_f || !ib_u16) {
        st = M2A_ERR_IO;
        goto cleanup;
    }
    memcpy(vs_map, vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(fs_map, fs_col_bin, sizeof(fs_col_bin));
    for (uint32_t v = 0u; v < 10u; v++) {
        float x = (v & 1u) ? 0.5f : -0.5f;
        float y = (v & 2u) ? 0.5f : -0.5f;
        vb_f[v * 8u + 0u] = x;
        vb_f[v * 8u + 1u] = y;
        vb_f[v * 8u + 2u] = 0.0f;
        vb_f[v * 8u + 3u] = 1.0f;
        vb_f[v * 8u + 4u] = 1.0f;
        vb_f[v * 8u + 5u] = 1.0f;
        vb_f[v * 8u + 6u] = 1.0f;
        vb_f[v * 8u + 7u] = 1.0f;
    }
    static const uint16_t k_idx[14] = { 0u, 1u, 2u, 3u, 0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u };
    memcpy(ib_u16, k_idx, sizeof(k_idx));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(ib_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_desc td0;
    memset(&td0, 0, sizeof(td0));
    td0.format = M2A_FMT_BGRA8_UNORM;
    td0.type = A7XX_TEX_TYPE_2D;
    td0.width = 55u;
    td0.height = 56u;
    td0.mip_levels = 1u;
    td0.array_layers = 1u;
    td0.samples = 1u;
    td0.usage_flags = M2A_TEX_USAGE_RENDER_TARGET;

    struct a7xx_tex_layout rt0_l;
    st = a7xx_tex_layout_init(&rt0_l, &td0, chip);
    if (st != M2A_OK) {
        goto cleanup;
    }
    uint64_t rt0_bytes = rt0_l.total_size > 4096ULL ? rt0_l.total_size : 4096ULL;
    st = m2a_bo_alloc(dev, rt0_bytes, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rt0_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    if (m2a_bo_cpu_map(rt0_bo)) {
        memset(m2a_bo_cpu_map(rt0_bo), 0, (size_t)rt0_bytes);
    }
    m2a_bo_sync_cache(rt0_bo, 0ULL, rt0_bytes, M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline_desc pd0;
    memset(&pd0, 0, sizeof(pd0));
    fill_vs_pos_col_desc(&pd0.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd0.fs, fs_bo, 0ULL);
    pd0.prim_type = A7XX_PRIM_TRISTRIP;
    pd0.mrt_count = 3u;
    pd0.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd0.mrt_formats[1] = M2A_FMT_R8_UNORM;
    pd0.mrt_formats[2] = M2A_FMT_BGRA8_UNORM;
    pd0.chip = chip;
    struct a7xx_graphics_pipeline pipe_rt0;
    st = a7xx_graphics_pipeline_bake(&pipe_rt0, &pd0);
    if (st != M2A_OK) {
        goto cleanup;
    }

    struct a7xx_graphics_pipeline_desc pd1 = pd0;
    pd1.fs.mrt_regid[0] = M2A_A7XX_REG_INVALID;
    pd1.fs.mrt_regid[1] = 0x02u;
    pd1.fs.mrt_regid[2] = M2A_A7XX_REG_INVALID;
    pd1.fs.posz_regid = 0x02u;
    pd1.fs.writes_pos = true;
    struct a7xx_graphics_pipeline pipe_rt1;
    st = a7xx_graphics_pipeline_bake(&pipe_rt1, &pd1);
    if (st != M2A_OK) {
        goto cleanup;
    }

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend_off, blend_on;
    struct a7xx_depth_stencil_cso ds_cso;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;
    struct a7xx_rasterizer_desc rd = { .cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f };
    struct a7xx_blend_desc bd_off = { .mrt_count = 3u, .sample_mask = 0xffffu };
    bd_off.attachments[0].write_mask = 0xfu;
    bd_off.attachments[1].write_mask = 0xfu;
    bd_off.attachments[2].write_mask = 0xfu;
    struct a7xx_blend_desc bd_on = bd_off;
    bd_on.attachments[0].blend_enable = true;
    bd_on.attachments[0].src_color = A7XX_FACTOR_ONE;
    bd_on.attachments[0].dst_color = A7XX_FACTOR_ONE_MINUS_SRC_ALPHA;
    bd_on.attachments[0].color_op = A7XX_BLEND_ADD;
    bd_on.attachments[0].src_alpha = A7XX_FACTOR_ONE;
    bd_on.attachments[0].dst_alpha = A7XX_FACTOR_ONE_MINUS_SRC_ALPHA;
    bd_on.attachments[0].alpha_op = A7XX_BLEND_ADD;
    struct a7xx_depth_stencil_desc dsd = { .has_depth = true, .depth_compare_op = A7XX_CMP_ALWAYS };
    struct a7xx_viewport_scissor_desc vpd = { .viewport_count = 1u };
    vpd.viewports[0] = (struct a7xx_viewport){ 0.0f, 0.0f, 55.0f, 56.0f, 0.0f, 1.0f };
    vpd.scissors[0] = (struct a7xx_scissor){ 0u, 0u, 55u, 56u };
    struct a7xx_vertex_input_desc vid = { .binding_count = 1u, .attrib_count = 2u };
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){ 0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u };
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){ 1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u };
    if (a7xx_rasterizer_cso_bake(&rast, &rd) != M2A_OK ||
        a7xx_blend_cso_bake(&blend_off, &bd_off) != M2A_OK ||
        a7xx_blend_cso_bake(&blend_on, &bd_on) != M2A_OK ||
        a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) != M2A_OK ||
        a7xx_viewport_scissor_cso_bake(&vp, &vpd) != M2A_OK ||
        a7xx_vertex_input_cso_bake(&vi, &vid) != M2A_OK) {
        st = M2A_ERR_INVALID_ARG;
        goto cleanup;
    }

    st = m2a_queue_create(dev, 0u, &q);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_cmdbuf_begin(q, &cb);
    if (st != M2A_OK) {
        goto cleanup;
    }

    struct m2a_render_pass pass;
    memset(&pass, 0, sizeof(pass));
    pass.width = 55u;
    pass.height = 56u;
    pass.color_count = 3u;
    pass.colors[0].bo = rt0_bo;
    pass.colors[0].layout = &rt0_l;
    pass.colors[0].format = M2A_FMT_BGRA8_UNORM;
    pass.colors[0].load_op = A7XX_LOAD_LOAD;
    pass.colors[0].store_op = A7XX_STORE_STORE;
    pass.colors[1].format = M2A_FMT_R8_UNORM;
    pass.colors[1].samples = 1u;
    pass.colors[1].memoryless = true;
    pass.colors[1].load_op = A7XX_LOAD_DONT_CARE;
    pass.colors[1].store_op = A7XX_STORE_DONT_CARE;
    pass.colors[2].format = M2A_FMT_BGRA8_UNORM;
    pass.colors[2].samples = 1u;
    pass.colors[2].memoryless = true;
    pass.colors[2].load_op = A7XX_LOAD_DONT_CARE;
    pass.colors[2].store_op = A7XX_STORE_DONT_CARE;
    pass.has_ds = true;
    pass.ds.format = M2A_FMT_D32_FLOAT;
    pass.ds.samples = 1u;
    pass.ds.memoryless = true;
    pass.ds.depth_load_op = A7XX_LOAD_DONT_CARE;
    pass.ds.stencil_load_op = A7XX_LOAD_DONT_CARE;
    pass.ds.store_op = A7XX_STORE_DONT_CARE;
    pass.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    pass.chip = chip;
    pass.emit_draw_breadcrumbs = true;

    struct a7xx_render_encoder *enc = NULL;
    st = a7xx_render_pass_begin(cb, &pass, &enc);
    if (st != M2A_OK) {
        goto cleanup;
    }
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);

    a7xx_render_bind_pipeline(enc, &pipe_rt0);
    a7xx_render_bind_blend(enc, &blend_off);
    a7xx_render_draw_indexed(enc, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 4u, 1u, 0u, 0, 0u);

    a7xx_render_bind_pipeline(enc, &pipe_rt1);
    a7xx_render_draw_indexed(enc, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 4u, 1u, 0u, 0, 0u);

    a7xx_render_bind_pipeline(enc, &pipe_rt0);
    a7xx_render_bind_blend(enc, &blend_on);
    a7xx_render_draw_indexed(enc, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 10u, 1u, 4u, 0, 0u);

    a7xx_render_bind_blend(enc, &blend_off);
    a7xx_render_draw_indexed(enc, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 4u, 1u, 0u, 0, 0u);

    st = a7xx_render_pass_end(enc);
    if (st != M2A_OK) {
        goto cleanup;
    }
    a7xx_cb_ensure_end_flush(cb);
    uint64_t epoch = 0ULL;
    st = m2a_cmdbuf_commit(cb, &epoch);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_cmdbuf_wait_completed(cb, UINT64_MAX);
    if (st != M2A_OK) {
        goto cleanup;
    }

    bool ok = (epoch > 0ULL);
    if (use_fake) {
#ifdef M2A_HAS_FAKE_TRANSPORT
        struct m2a_fake_fault_info fault;
        ok = ok && !m2a_fake_a750_last_fault(tr_ctx, &fault) &&
             (m2a_fake_a750_read_reg(tr_ctx, M2A_REG_A7XX_SP_FS_RENDER_COMPONENTS) == 0xfULL);
#else
        ok = false;
#endif
    } else if (tr_ctx) {
        struct m2a_ios_transport_stats after_stats;
        memset(&after_stats, 0, sizeof(after_stats));
        (void)m2a_ios_adreno_get_stats(tr_ctx, &after_stats);
        ok = ok && (after_stats.submit_count > before_stats.submit_count);
    }
    *out_ok = ok;
    st = ok ? M2A_OK : M2A_ERR_GPU_FAULT;

cleanup:
    {
        char note[64];
        snprintf(note, sizeof(note), "M2A_PROBE_4DRAW ok=%d st=%d", *out_ok ? 1 : 0, (int)st);
        (void)m2a_device_send_log_note(dev, note);
    }
    if (cb) {
        m2a_cmdbuf_release(cb);
    }
    if (q) {
        m2a_queue_destroy(q);
    }
    if (rt0_bo) {
        m2a_bo_release(rt0_bo);
    }
    if (ib_bo) {
        m2a_bo_release(ib_bo);
    }
    if (vb_bo) {
        m2a_bo_release(vb_bo);
    }
    if (fs_bo) {
        m2a_bo_release(fs_bo);
    }
    if (vs_bo) {
        m2a_bo_release(vs_bo);
    }
    return st;
}

#ifdef M2A_ENABLE_COMPILER
struct probe_ladder_shader {
    struct m2a_shader_bin *bin;
    struct m2a_bo         *bo;
};

struct probe_ladder_cfg {
    const char *tag;
    bool        alias_rt1;
    bool        d1_write_depth;
    bool        d1_front_face;
    bool        use_ubo;
    bool        use_fb_fetch;
    bool        two_rps;
    bool        depth_yflip_init;
    bool        per_draw_bindless;
    bool        fragcoord_ddx_rt1fb;
    bool        switch_vs_12rp;
    bool        unaligned_ubo_gequal;
};

static m2a_status_t compile_ladder_nir_stage(struct m2a_compiler_ctx *cctx,
                                             const struct m2a_lower_a7xx_options *lopts,
                                             struct m2a_device *dev,
                                             nir_shader *nir,
                                             struct probe_ladder_shader *out) {
    memset(out, 0, sizeof(*out));
    (void)m2a_nir_lower_a7xx(nir, lopts);
    char err[256];
    memset(err, 0, sizeof(err));
    m2a_status_t st = m2a_ir3_compile_nir(cctx, nir, &out->bin, err, sizeof(err));
    if (st != M2A_OK || !out->bin) {
        fprintf(stderr, "m2a_probe ladder compile failed (%d): %s\n", (int)st, err);
        return st != M2A_OK ? st : M2A_ERR_UNSUPPORTED;
    }
    uint64_t sz = out->bin->code_bytes > 0u ? (uint64_t)out->bin->code_bytes : 128ULL;
    st = m2a_bo_alloc(dev, sz, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &out->bo);
    if (st != M2A_OK) {
        return st;
    }
    void *ptr = m2a_bo_cpu_map(out->bo);
    if (!ptr) {
        return M2A_ERR_IO;
    }
    memcpy(ptr, out->bin->code, out->bin->code_bytes);
    m2a_bo_sync_cache(out->bo, 0ULL, (uint64_t)out->bin->code_bytes, M2A_CACHE_CLEAN);
    return M2A_OK;
}

static void release_ladder_shader(struct probe_ladder_shader *sh) {
    if (!sh) {
        return;
    }
    if (sh->bo) {
        m2a_bo_release(sh->bo);
        sh->bo = NULL;
    }
    if (sh->bin) {
        m2a_shader_bin_free(sh->bin);
        sh->bin = NULL;
    }
}

static nir_shader *build_nir_vs_vid_quad(const nir_shader_compiler_options *opts,
                                         bool use_ubo,
                                         bool emit_uv) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, opts,
                                                   use_ubo ? "probe_vs_ubo" : "probe_vs_vid");
    b.shader->info.internal = false;
    b.shader->info.num_ubos = use_ubo ? 1u : 0u;

    nir_variable *out_pos = nir_variable_create(b.shader, nir_var_shader_out,
                                                glsl_vec4_type(), "pos");
    out_pos->data.location = VARYING_SLOT_POS;
    out_pos->data.driver_location = 0;

    nir_variable *out_uv = NULL;
    if (emit_uv) {
        out_uv = nir_variable_create(b.shader, nir_var_shader_out,
                                     glsl_vec2_type(), "uv");
        out_uv->data.location = VARYING_SLOT_VAR0;
        out_uv->data.driver_location = 1;
        out_uv->data.interpolation = INTERP_MODE_NOPERSPECTIVE;
    }

    nir_def *vid = nir_load_vertex_id(&b);
    nir_def *bx = nir_i2f32(&b, nir_iand_imm(&b, vid, 1));
    nir_def *by = nir_i2f32(&b, nir_iand_imm(&b, nir_ushr_imm(&b, vid, 1), 1));
    nir_def *px = nir_fadd(&b, nir_fmul(&b, bx, nir_imm_float(&b, 2.0f)), nir_imm_float(&b, -1.0f));
    nir_def *py = nir_fadd(&b, nir_fmul(&b, by, nir_imm_float(&b, 2.0f)), nir_imm_float(&b, -1.0f));
    if (use_ubo) {
        nir_def *u = nir_load_ubo(&b, 4, 32, nir_imm_int(&b, 0), nir_imm_int(&b, 0),
                                  .align_mul = 16, .align_offset = 0,
                                  .range_base = 0, .range = 16);
        px = nir_fadd(&b, px, nir_channel(&b, u, 0));
        py = nir_fadd(&b, py, nir_channel(&b, u, 1));
    }
    nir_def *pos = nir_vec4(&b, px, py, nir_imm_float(&b, 0.0f), nir_imm_float(&b, 1.0f));
    nir_store_var(&b, out_pos, pos, 0xf);
    if (out_uv) {
        nir_def *uv = nir_vec2(&b, bx, by);
        nir_store_var(&b, out_uv, uv, 0x3);
    }
    nir_assign_io_var_locations(b.shader, nir_var_shader_in,
                                &b.shader->num_inputs, MESA_SHADER_VERTEX);
    nir_assign_io_var_locations(b.shader, nir_var_shader_out,
                                &b.shader->num_outputs, MESA_SHADER_VERTEX);
    nir_shader_gather_info(b.shader, b.impl);
    return b.shader;
}

static nir_shader *build_nir_fs_ladder(const nir_shader_compiler_options *opts,
                                       bool write_rt0,
                                       bool alias_rt1_y,
                                       bool alias_rt1_x,
                                       bool write_depth,
                                       bool use_front_face,
                                       bool use_uv,
                                       bool use_fragcoord_xy,
                                       bool use_ddx,
                                       bool use_ubo,
                                       uint32_t fb_fetch_mask) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, opts, "probe_fs_ladder");
    b.shader->info.internal = false;
    b.shader->info.fs.origin_upper_left = true;
    b.shader->info.num_ubos = use_ubo ? 1u : 0u;

    nir_def *cov_f32 = NULL;
    if (use_front_face) {
        nir_def *ff = nir_load_front_face(&b, 1);
        cov_f32 = nir_bcsel(&b, ff, nir_imm_float(&b, 1.0f), nir_imm_float(&b, 0.5f));
    } else if (use_uv) {
        nir_variable *in_uv = nir_variable_create(b.shader, nir_var_shader_in,
                                                  glsl_vec2_type(), "uv");
        in_uv->data.location = VARYING_SLOT_VAR0;
        in_uv->data.driver_location = 0;
        in_uv->data.interpolation = INTERP_MODE_NOPERSPECTIVE;
        nir_def *uv = nir_load_var(&b, in_uv);
        cov_f32 = nir_fadd(&b, nir_channel(&b, uv, 0),
                           nir_fmul(&b, nir_channel(&b, uv, 1), nir_imm_float(&b, 0.25f)));
    } else {
        cov_f32 = nir_imm_float(&b, 1.0f);
    }
    if (use_fragcoord_xy) {
        nir_def *fc = nir_load_frag_coord(&b);
        nir_def *fc_xy = nir_fmul(&b, nir_fadd(&b, nir_channel(&b, fc, 0), nir_channel(&b, fc, 1)),
                                  nir_imm_float(&b, 0.001f));
        cov_f32 = nir_fadd(&b, cov_f32, fc_xy);
    }
    if (use_ddx) {
        cov_f32 = nir_fadd(&b, cov_f32, nir_ddx(&b, cov_f32));
    }
    if (use_ubo) {
        nir_def *u = nir_load_ubo(&b, 4, 32, nir_imm_int(&b, 0), nir_imm_int(&b, 0),
                                  .align_mul = 16, .align_offset = 0,
                                  .range_base = 0, .range = 16);
        cov_f32 = nir_fadd(&b, cov_f32, nir_channel(&b, u, 0));
    }

    nir_def *cov_h = nir_f2f16(&b, cov_f32);
    nir_def *zero_h = nir_f2f16(&b, nir_imm_float(&b, 0.0f));
    nir_def *one_h = nir_f2f16(&b, nir_imm_float(&b, 1.0f));

    if (write_rt0) {
        nir_variable *out_rt0 = nir_variable_create(b.shader, nir_var_shader_out,
                                                    glsl_f16vec_type(4), "rt0");
        out_rt0->data.location = FRAG_RESULT_DATA0;
        out_rt0->data.driver_location = 0;
        nir_def *c0 = nir_vec4(&b, cov_h, one_h, zero_h, one_h);
        if ((fb_fetch_mask & 0x1u) != 0u) {
            nir_io_semantics sem0 = {
                .location = FRAG_RESULT_DATA0,
                .num_slots = 1,
                .fb_fetch_output = true,
                .fb_fetch_output_coherent = true,
            };
            nir_def *fb0 = nir_load_output(&b, 4, 16, nir_imm_int(&b, 0),
                                           .dest_type = nir_type_float16,
                                           .io_semantics = sem0);
            c0 = nir_fadd(&b, c0, fb0);
            b.shader->info.outputs_read |= BITFIELD64_BIT(FRAG_RESULT_DATA0);
            b.shader->info.fs.uses_fbfetch_output = true;
            b.shader->info.fs.fbfetch_coherent = true;
        }
        if ((fb_fetch_mask & 0x2u) != 0u) {
            nir_io_semantics sem1 = {
                .location = FRAG_RESULT_DATA1,
                .num_slots = 1,
                .fb_fetch_output = true,
                .fb_fetch_output_coherent = true,
            };
            nir_def *fb1 = nir_load_output(&b, 4, 16, nir_imm_int(&b, 0),
                                           .dest_type = nir_type_float16,
                                           .io_semantics = sem1);
            nir_def *fb1_v4 = nir_vec4(&b, nir_channel(&b, fb1, 0), nir_channel(&b, fb1, 1),
                                       zero_h, zero_h);
            c0 = nir_fadd(&b, c0, fb1_v4);
            b.shader->info.outputs_read |= BITFIELD64_BIT(FRAG_RESULT_DATA1);
            b.shader->info.fs.uses_fbfetch_output = true;
            b.shader->info.fs.fbfetch_coherent = true;
        }
        nir_store_var(&b, out_rt0, c0, 0xf);
    }

    nir_variable *out_rt1 = nir_variable_create(b.shader, nir_var_shader_out,
                                                glsl_f16vec_type(2), "rt1");
    out_rt1->data.location = FRAG_RESULT_DATA1;
    out_rt1->data.driver_location = 1;
    nir_def *c1 = NULL;
    if (alias_rt1_y) {
        c1 = nir_vec2(&b, cov_h, zero_h);
    } else if (alias_rt1_x) {
        c1 = nir_vec2(&b, zero_h, cov_h);
    } else {
        c1 = nir_vec2(&b, cov_h, cov_h);
    }
    nir_store_var(&b, out_rt1, c1, 0x3);

    if (write_depth) {
        nir_variable *out_z = nir_variable_create(b.shader, nir_var_shader_out,
                                                  glsl_float_type(), "depth");
        out_z->data.location = FRAG_RESULT_DEPTH;
        out_z->data.driver_location = 2;
        nir_store_var(&b, out_z, nir_imm_float(&b, 0.5f), 0x1);
    }

    nir_assign_io_var_locations(b.shader, nir_var_shader_in,
                                &b.shader->num_inputs, MESA_SHADER_FRAGMENT);
    nir_assign_io_var_locations(b.shader, nir_var_shader_out,
                                &b.shader->num_outputs, MESA_SHADER_FRAGMENT);
    nir_shader_gather_info(b.shader, b.impl);
    return b.shader;
}

static m2a_status_t bake_ladder_pipeline(const struct m2a_chip_info *chip,
                                         const struct probe_ladder_shader *vs,
                                         const struct probe_ladder_shader *fs,
                                         struct a7xx_graphics_pipeline *out_pipe) {
    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.vs.shader_bo = vs->bo;
    pd.vs.shader_offset = 0ULL;
    pd.vs.shader_bytes = vs->bin->code_bytes;
    pd.vs.merged_regs = true;
    a7xx_vs_desc_apply_shader_bin(&pd.vs, vs->bin);
    bool dummy_fb = false;
    pd.fs.shader_bo = fs->bo;
    pd.fs.shader_offset = 0ULL;
    pd.fs.shader_bytes = fs->bin->code_bytes;
    pd.fs.merged_regs = true;
    a7xx_fs_desc_apply_shader_bin(&pd.fs, fs->bin, &dummy_fb);
    pd.prim_type = A7XX_PRIM_TRISTRIP;
    pd.mrt_count = 3u;
    pd.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd.mrt_formats[1] = M2A_FMT_R8_UNORM;
    pd.mrt_formats[2] = M2A_FMT_BGRA8_UNORM;
    pd.chip = chip;
    return a7xx_graphics_pipeline_bake(out_pipe, &pd);
}

static m2a_status_t alloc_ladder_zero_bo(struct m2a_device *dev, uint64_t bytes,
                                          uint32_t flags, bool cpu_cached,
                                          struct m2a_bo **out_bo) {
    m2a_status_t st = m2a_bo_alloc(dev, bytes, flags, cpu_cached, out_bo);
    if (st != M2A_OK || !*out_bo) {
        return st != M2A_OK ? st : M2A_ERR_NO_MEM;
    }
    void *ptr = m2a_bo_cpu_map(*out_bo);
    if (!ptr) {
        return M2A_ERR_IO;
    }
    memset(ptr, 0, (size_t)bytes);
    m2a_bo_sync_cache(*out_bo, 0ULL, bytes, M2A_CACHE_CLEAN);
    return M2A_OK;
}

static m2a_status_t alloc_ladder_ubo_table_bo(struct m2a_device *dev, uint64_t ubo_iova,
                                               uint64_t ubo_span, struct m2a_bo **out_tbl_bo) {
    m2a_status_t st = m2a_bo_alloc(dev, 8192ULL,
                                   M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                   true, out_tbl_bo);
    if (st != M2A_OK || !*out_tbl_bo) {
        return st != M2A_OK ? st : M2A_ERR_NO_MEM;
    }
    uint8_t *tmap = (uint8_t *)m2a_bo_cpu_map(*out_tbl_bo);
    if (!tmap) {
        return M2A_ERR_IO;
    }
    memset(tmap, 0, 8192u);
    uint32_t udesc[16];
    a7xx_pack_ubo_desc64(udesc, ubo_iova, ubo_span);
    memcpy(tmap + (size_t)M2A_STAGE_BUF_UBO_BASE_VS * M2A_BINDLESS_BUF_DESC_SIZE,
           udesc, sizeof(udesc));
    memcpy(tmap + (size_t)M2A_STAGE_BUF_UBO_BASE_FS * M2A_BINDLESS_BUF_DESC_SIZE,
           udesc, sizeof(udesc));
    m2a_bo_sync_cache(*out_tbl_bo, 0ULL, 8192ULL, M2A_CACHE_CLEAN);
    return M2A_OK;
}

static m2a_status_t run_ladder_case(struct m2a_device *dev, void *tr_ctx, bool use_fake,
                                    struct m2a_compiler_ctx *cctx,
                                    const struct m2a_lower_a7xx_options *lopts,
                                    const struct probe_ladder_cfg *cfg,
                                    bool *out_ok) {
    *out_ok = false;
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    const nir_shader_compiler_options *nopts = m2a_compiler_get_nir_options(cctx);
    if (!chip || !nopts) {
        return M2A_ERR_INVALID_ARG;
    }

    struct m2a_ios_transport_stats before_stats;
    memset(&before_stats, 0, sizeof(before_stats));
    if (!use_fake && tr_ctx) {
        (void)m2a_ios_adreno_get_stats(tr_ctx, &before_stats);
    }

    struct probe_ladder_shader vs_sh = {0}, vs_pos_sh = {0};
    struct probe_ladder_shader fs_d0_sh = {0}, fs_d1_sh = {0}, fs_d2_sh = {0}, fs_d3_sh = {0};
    struct m2a_bo *ib_bo = NULL, *rt0_bo = NULL, *rt_rp1_bo = NULL;
    struct m2a_bo *ubo_bo = NULL, *tbl_bo = NULL;
    struct m2a_bo *tbl_bo_draw[4] = { NULL, NULL, NULL, NULL };
    struct m2a_bo *heap_tex_bo = NULL, *heap_samp_bo = NULL, *bc_bo = NULL;
    struct m2a_queue *q = NULL;
    struct m2a_cmdbuf *cb = NULL;
    m2a_status_t st = M2A_OK;

    nir_shader *vs_nir = build_nir_vs_vid_quad(nopts, cfg->use_ubo, true);
    st = compile_ladder_nir_stage(cctx, lopts, dev, vs_nir, &vs_sh);
    ralloc_free(vs_nir);
    if (st != M2A_OK) {
        goto cleanup;
    }

    if (cfg->switch_vs_12rp) {
        nir_shader *vs_pos_nir = build_nir_vs_vid_quad(nopts, cfg->use_ubo, false);
        st = compile_ladder_nir_stage(cctx, lopts, dev, vs_pos_nir, &vs_pos_sh);
        ralloc_free(vs_pos_nir);
        if (st != M2A_OK) {
            goto cleanup;
        }
    }

    nir_shader *fs0_nir = build_nir_fs_ladder(nopts, true, cfg->alias_rt1, false,
                                              false, false, !cfg->switch_vs_12rp,
                                              false, false, cfg->use_ubo, 0u);
    st = compile_ladder_nir_stage(cctx, lopts, dev, fs0_nir, &fs_d0_sh);
    ralloc_free(fs0_nir);
    if (st != M2A_OK) {
        goto cleanup;
    }

    nir_shader *fs1_nir = build_nir_fs_ladder(nopts, false,
                                              cfg->alias_rt1 && !cfg->d1_front_face,
                                              cfg->alias_rt1 && cfg->d1_front_face,
                                              cfg->d1_write_depth, cfg->d1_front_face,
                                              !cfg->d1_front_face, false,
                                              cfg->fragcoord_ddx_rt1fb, cfg->use_ubo, 0u);
    st = compile_ladder_nir_stage(cctx, lopts, dev, fs1_nir, &fs_d1_sh);
    ralloc_free(fs1_nir);
    if (st != M2A_OK) {
        goto cleanup;
    }

    if (cfg->use_fb_fetch) {
        uint32_t d2_fb_mask = cfg->fragcoord_ddx_rt1fb ? 0x2u : 0x1u;
        nir_shader *fs2_nir = build_nir_fs_ladder(nopts, true, cfg->alias_rt1, false,
                                                  false, false, true,
                                                  cfg->fragcoord_ddx_rt1fb,
                                                  cfg->fragcoord_ddx_rt1fb,
                                                  cfg->use_ubo, d2_fb_mask);
        st = compile_ladder_nir_stage(cctx, lopts, dev, fs2_nir, &fs_d2_sh);
        ralloc_free(fs2_nir);
        if (st != M2A_OK) {
            goto cleanup;
        }
    }

    if (cfg->fragcoord_ddx_rt1fb) {
        nir_shader *fs3_nir = build_nir_fs_ladder(nopts, true, cfg->alias_rt1, false,
                                                  false, false, true,
                                                  true, false, cfg->use_ubo, 0x3u);
        st = compile_ladder_nir_stage(cctx, lopts, dev, fs3_nir, &fs_d3_sh);
        ralloc_free(fs3_nir);
        if (st != M2A_OK) {
            goto cleanup;
        }
    }

    struct a7xx_graphics_pipeline pipe_d0, pipe_d1, pipe_d2, pipe_d3;
    st = bake_ladder_pipeline(chip, cfg->switch_vs_12rp ? &vs_pos_sh : &vs_sh,
                              &fs_d0_sh, &pipe_d0);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = bake_ladder_pipeline(chip, &vs_sh, &fs_d1_sh, &pipe_d1);
    if (st != M2A_OK) {
        goto cleanup;
    }
    pipe_d2 = pipe_d0;
    if (cfg->use_fb_fetch) {
        st = bake_ladder_pipeline(chip, &vs_sh, &fs_d2_sh, &pipe_d2);
        if (st != M2A_OK) {
            goto cleanup;
        }
    }
    pipe_d3 = pipe_d2;
    if (cfg->fragcoord_ddx_rt1fb) {
        st = bake_ladder_pipeline(chip, &vs_sh, &fs_d3_sh, &pipe_d3);
        if (st != M2A_OK) {
            goto cleanup;
        }
    }

    st = m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &ib_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    uint16_t *ib_u16 = (uint16_t *)m2a_bo_cpu_map(ib_bo);
    if (!ib_u16) {
        st = M2A_ERR_IO;
        goto cleanup;
    }
    static const uint16_t k_idx[14] = { 0u, 1u, 2u, 3u, 0u, 1u, 2u, 3u, 0u, 1u, 2u, 3u, 0u, 1u };
    memcpy(ib_u16, k_idx, sizeof(k_idx));
    m2a_bo_sync_cache(ib_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    if (cfg->use_ubo || cfg->per_draw_bindless) {
        st = alloc_ladder_zero_bo(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                  false, &ubo_bo);
        if (st != M2A_OK) {
            goto cleanup;
        }
        if (cfg->per_draw_bindless) {
            st = alloc_ladder_zero_bo(dev, 4096ULL,
                                      M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                      true, &heap_tex_bo);
            if (st != M2A_OK) {
                goto cleanup;
            }
            st = alloc_ladder_zero_bo(dev, 4096ULL,
                                      M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                      true, &heap_samp_bo);
            if (st != M2A_OK) {
                goto cleanup;
            }
        } else {
            st = alloc_ladder_ubo_table_bo(dev, ubo_bo->iova, 64ULL, &tbl_bo);
            if (st != M2A_OK) {
                goto cleanup;
            }
        }
    }

    struct a7xx_tex_desc td0;
    memset(&td0, 0, sizeof(td0));
    td0.format = M2A_FMT_BGRA8_UNORM;
    td0.type = A7XX_TEX_TYPE_2D;
    td0.width = 55u;
    td0.height = 56u;
    td0.mip_levels = 1u;
    td0.array_layers = 1u;
    td0.samples = 1u;
    td0.usage_flags = M2A_TEX_USAGE_RENDER_TARGET;
    struct a7xx_tex_layout rt0_l;
    st = a7xx_tex_layout_init(&rt0_l, &td0, chip);
    if (st != M2A_OK) {
        goto cleanup;
    }
    uint64_t rt0_bytes = rt0_l.total_size > 4096ULL ? rt0_l.total_size : 4096ULL;
    st = alloc_ladder_zero_bo(dev, rt0_bytes, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED,
                              false, &rt0_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }

    uint32_t extra_rps = cfg->switch_vs_12rp ? 11u : (cfg->two_rps ? 1u : 0u);
    uint32_t extra_dim = cfg->switch_vs_12rp ? 64u : 128u;
    struct a7xx_tex_layout rt_rp1_l;
    memset(&rt_rp1_l, 0, sizeof(rt_rp1_l));
    if (extra_rps > 0u) {
        struct a7xx_tex_desc td1 = td0;
        td1.width = extra_dim;
        td1.height = extra_dim;
        st = a7xx_tex_layout_init(&rt_rp1_l, &td1, chip);
        if (st != M2A_OK) {
            goto cleanup;
        }
        uint64_t rp1_bytes = rt_rp1_l.total_size > 4096ULL ? rt_rp1_l.total_size : 4096ULL;
        st = alloc_ladder_zero_bo(dev, rp1_bytes, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED,
                                  false, &rt_rp1_bo);
        if (st != M2A_OK) {
            goto cleanup;
        }
    }

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend_off, blend_on, blend_rt1;
    struct a7xx_depth_stencil_cso ds_cso, ds_zw1, ds_zw0;
    struct a7xx_viewport_scissor_cso vp56, vp_extra;
    struct a7xx_vertex_input_cso vi_empty;
    struct a7xx_rasterizer_desc rd = { .cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f };
    struct a7xx_blend_desc bd_off = { .mrt_count = 3u, .sample_mask = 0xffffu };
    bd_off.attachments[0].write_mask = 0xfu;
    bd_off.attachments[1].write_mask_none = true;
    bd_off.attachments[2].write_mask_none = true;
    struct a7xx_blend_desc bd_rt1 = { .mrt_count = 3u, .sample_mask = 0xffffu };
    bd_rt1.attachments[0].write_mask_none = true;
    bd_rt1.attachments[1].write_mask = 0x1u;
    bd_rt1.attachments[2].write_mask_none = true;
    struct a7xx_blend_desc bd_on = bd_off;
    bd_on.attachments[0].blend_enable = true;
    bd_on.attachments[0].src_color = A7XX_FACTOR_ONE;
    bd_on.attachments[0].dst_color = A7XX_FACTOR_ONE_MINUS_SRC_ALPHA;
    bd_on.attachments[0].color_op = A7XX_BLEND_ADD;
    bd_on.attachments[0].src_alpha = A7XX_FACTOR_ONE;
    bd_on.attachments[0].dst_alpha = A7XX_FACTOR_ONE_MINUS_SRC_ALPHA;
    bd_on.attachments[0].alpha_op = A7XX_BLEND_ADD;
    enum a7xx_compare_op cmp = cfg->unaligned_ubo_gequal ? A7XX_CMP_GEQUAL : A7XX_CMP_ALWAYS;
    struct a7xx_depth_stencil_desc dsd = { .has_depth = true, .depth_compare_op = cmp };
    struct a7xx_depth_stencil_desc dsd_zw1 = {
        .has_depth = true,
        .depth_test_enable = true,
        .depth_write_enable = true,
        .depth_compare_op = cmp,
    };
    struct a7xx_depth_stencil_desc dsd_zw0 = {
        .has_depth = true,
        .depth_test_enable = true,
        .depth_write_enable = false,
        .depth_compare_op = cmp,
    };
    struct a7xx_viewport_scissor_desc vpd56 = { .viewport_count = 1u };
    vpd56.viewports[0] = cfg->depth_yflip_init
                             ? (struct a7xx_viewport){ 0.0f, 56.0f, 55.0f, -56.0f, 0.0f, 1.0f }
                             : (struct a7xx_viewport){ 0.0f, 0.0f, 55.0f, 56.0f, 0.0f, 1.0f };
    vpd56.scissors[0] = (struct a7xx_scissor){ 0u, 0u, 55u, 56u };
    struct a7xx_viewport_scissor_desc vpd_extra = { .viewport_count = 1u };
    vpd_extra.viewports[0] = cfg->depth_yflip_init
                                 ? (struct a7xx_viewport){ 0.0f, (float)extra_dim,
                                                           (float)extra_dim, -(float)extra_dim, 0.0f, 1.0f }
                                 : (struct a7xx_viewport){ 0.0f, 0.0f, (float)extra_dim,
                                                           (float)extra_dim, 0.0f, 1.0f };
    vpd_extra.scissors[0] = (struct a7xx_scissor){ 0u, 0u, extra_dim, extra_dim };
    struct a7xx_vertex_input_desc vid_empty;
    memset(&vid_empty, 0, sizeof(vid_empty));
    if (a7xx_rasterizer_cso_bake(&rast, &rd) != M2A_OK ||
        a7xx_blend_cso_bake(&blend_off, &bd_off) != M2A_OK ||
        a7xx_blend_cso_bake(&blend_rt1, &bd_rt1) != M2A_OK ||
        a7xx_blend_cso_bake(&blend_on, &bd_on) != M2A_OK ||
        a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) != M2A_OK ||
        a7xx_depth_stencil_cso_bake(&ds_zw1, &dsd_zw1) != M2A_OK ||
        a7xx_depth_stencil_cso_bake(&ds_zw0, &dsd_zw0) != M2A_OK ||
        a7xx_viewport_scissor_cso_bake(&vp56, &vpd56) != M2A_OK ||
        a7xx_viewport_scissor_cso_bake(&vp_extra, &vpd_extra) != M2A_OK ||
        a7xx_vertex_input_cso_bake(&vi_empty, &vid_empty) != M2A_OK) {
        st = M2A_ERR_INVALID_ARG;
        goto cleanup;
    }

    st = m2a_queue_create(dev, 0u, &q);
    if (st != M2A_OK) {
        goto cleanup;
    }

    if (cfg->depth_yflip_init) {
        struct m2a_cmdbuf *init_cb = NULL;
        struct m2a_bo *init_bo = NULL;
        st = alloc_ladder_zero_bo(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                  true, &bc_bo);
        if (st != M2A_OK) {
            goto cleanup;
        }
        st = m2a_cmdbuf_begin(q, &init_cb);
        if (st == M2A_OK && init_cb) {
            st = m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &init_bo);
            if (st == M2A_OK && init_bo) {
                struct m2a_cs init_cs;
                if (m2a_cs_init(&init_cs, init_bo) == M2A_OK) {
                    a7xx_hw_emit_init_hw(&init_cs, chip);
                    (void)m2a_cmdbuf_attach_bo(init_cb, bc_bo);
                    a7xx_hw_emit_border_color_base(&init_cs, bc_bo->iova);
                    uint32_t dw = m2a_cs_dwords(&init_cs);
                    if (dw > 0u) {
                        m2a_bo_sync_cache(init_bo, 0ULL, (uint64_t)dw * 4ULL, M2A_CACHE_CLEAN);
                        st = m2a_cmdbuf_add_ib(init_cb, init_bo, dw);
                        if (st == M2A_OK) {
                            st = m2a_cmdbuf_commit(init_cb, NULL);
                            if (st == M2A_OK) {
                                st = m2a_cmdbuf_wait_completed(init_cb, UINT64_MAX);
                            }
                        }
                    }
                }
                m2a_bo_release(init_bo);
            }
            m2a_cmdbuf_release(init_cb);
        }
        if (st != M2A_OK) {
            goto cleanup;
        }
    }

    st = m2a_cmdbuf_begin(q, &cb);
    if (st != M2A_OK) {
        goto cleanup;
    }
    if (cfg->per_draw_bindless && ubo_bo) {
        static const uint64_t k_unaligned_offs[4] = { 0ULL, 36ULL, 124ULL, 124ULL };
        for (uint32_t d = 0u; d < 4u; d++) {
            uint64_t src_off = cfg->unaligned_ubo_gequal ? k_unaligned_offs[d] : 0ULL;
            uint64_t u_iova = ubo_bo->iova + src_off;
            uint64_t u_span = 64ULL;
            st = m2a_cmdbuf_stage_aligned_ubo(cb, ubo_bo, src_off, 64ULL, &u_iova, &u_span);
            if (st != M2A_OK) {
                goto cleanup;
            }
            st = alloc_ladder_ubo_table_bo(dev, u_iova, u_span, &tbl_bo_draw[d]);
            if (st != M2A_OK) {
                goto cleanup;
            }
        }
    }
    if (bc_bo) {
        (void)m2a_cmdbuf_attach_bo(cb, bc_bo);
    }
    if (ubo_bo) {
        (void)m2a_cmdbuf_attach_bo(cb, ubo_bo);
    }
    if (tbl_bo) {
        (void)m2a_cmdbuf_attach_bo(cb, tbl_bo);
    }
    for (uint32_t d = 0u; d < 4u; d++) {
        if (tbl_bo_draw[d]) {
            (void)m2a_cmdbuf_attach_bo(cb, tbl_bo_draw[d]);
        }
    }
    if (heap_tex_bo) {
        (void)m2a_cmdbuf_attach_bo(cb, heap_tex_bo);
    }
    if (heap_samp_bo) {
        (void)m2a_cmdbuf_attach_bo(cb, heap_samp_bo);
    }

    struct m2a_render_pass rp0;
    memset(&rp0, 0, sizeof(rp0));
    rp0.width = 55u;
    rp0.height = 56u;
    rp0.color_count = 3u;
    rp0.colors[0].bo = rt0_bo;
    rp0.colors[0].layout = &rt0_l;
    rp0.colors[0].format = M2A_FMT_BGRA8_UNORM;
    rp0.colors[0].load_op = A7XX_LOAD_LOAD;
    rp0.colors[0].store_op = A7XX_STORE_STORE;
    rp0.colors[1].format = M2A_FMT_R8_UNORM;
    rp0.colors[1].samples = 1u;
    rp0.colors[1].memoryless = true;
    rp0.colors[1].load_op = A7XX_LOAD_DONT_CARE;
    rp0.colors[1].store_op = A7XX_STORE_DONT_CARE;
    rp0.colors[2].format = M2A_FMT_BGRA8_UNORM;
    rp0.colors[2].samples = 1u;
    rp0.colors[2].memoryless = true;
    rp0.colors[2].load_op = A7XX_LOAD_DONT_CARE;
    rp0.colors[2].store_op = A7XX_STORE_DONT_CARE;
    rp0.has_ds = true;
    rp0.ds.format = M2A_FMT_D32_FLOAT;
    rp0.ds.samples = 1u;
    rp0.ds.memoryless = true;
    rp0.ds.depth_load_op = A7XX_LOAD_DONT_CARE;
    rp0.ds.stencil_load_op = A7XX_LOAD_DONT_CARE;
    rp0.ds.store_op = A7XX_STORE_DONT_CARE;
    rp0.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    rp0.uses_fb_fetch = cfg->per_draw_bindless ? false : cfg->use_fb_fetch;
    rp0.chip = chip;
    rp0.emit_draw_breadcrumbs = true;

    struct a7xx_render_encoder *enc0 = NULL;
    st = a7xx_render_pass_begin(cb, &rp0, &enc0);
    if (st != M2A_OK) {
        goto cleanup;
    }
    a7xx_render_bind_rasterizer(enc0, &rast);
    a7xx_render_bind_depth_stencil(enc0, cfg->depth_yflip_init ? &ds_zw1 : &ds_cso);
    a7xx_render_bind_viewport_scissor(enc0, &vp56);
    a7xx_render_bind_vertex_input(enc0, &vi_empty);
    if (cfg->per_draw_bindless) {
        a7xx_render_bind_bindless(enc0, 3u, heap_tex_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
        a7xx_render_bind_bindless(enc0, 4u, heap_samp_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_16B);
        a7xx_render_bind_bindless(enc0, 0u, tbl_bo_draw[0], 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
        a7xx_render_bind_bindless(enc0, M2A_BINDLESS_SET_STAGE_BUF_FS, tbl_bo_draw[0], 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
    } else if (cfg->use_ubo) {
        a7xx_render_bind_bindless(enc0, 0u, tbl_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
        a7xx_render_bind_bindless(enc0, M2A_BINDLESS_SET_STAGE_BUF_FS, tbl_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
    }

    a7xx_render_bind_pipeline(enc0, &pipe_d0);
    a7xx_render_bind_blend(enc0, &blend_off);
    a7xx_render_draw_indexed(enc0, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 4u, 1u, 0u, 0, 0u);

    if (cfg->per_draw_bindless) {
        a7xx_render_bind_bindless(enc0, 0u, tbl_bo_draw[1], 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
        a7xx_render_bind_bindless(enc0, M2A_BINDLESS_SET_STAGE_BUF_FS, tbl_bo_draw[1], 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
    }
    a7xx_render_bind_pipeline(enc0, &pipe_d1);
    a7xx_render_bind_blend(enc0, &blend_rt1);
    a7xx_render_draw_indexed(enc0, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 4u, 1u, 0u, 0, 0u);

    if (cfg->depth_yflip_init) {
        a7xx_render_bind_depth_stencil(enc0, &ds_zw0);
    }
    if (cfg->per_draw_bindless) {
        a7xx_render_bind_bindless(enc0, 0u, tbl_bo_draw[2], 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
        a7xx_render_bind_bindless(enc0, M2A_BINDLESS_SET_STAGE_BUF_FS, tbl_bo_draw[2], 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
    }
    a7xx_render_bind_pipeline(enc0, &pipe_d2);
    a7xx_render_bind_blend(enc0, &blend_on);
    a7xx_render_draw_indexed(enc0, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 10u, 1u, 4u, 0, 0u);

    if (cfg->per_draw_bindless) {
        a7xx_render_bind_bindless(enc0, 0u, tbl_bo_draw[3], 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
        a7xx_render_bind_bindless(enc0, M2A_BINDLESS_SET_STAGE_BUF_FS, tbl_bo_draw[3], 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
    }
    if (cfg->fragcoord_ddx_rt1fb) {
        a7xx_render_bind_pipeline(enc0, &pipe_d3);
    }
    a7xx_render_bind_blend(enc0, &blend_off);
    a7xx_render_draw_indexed(enc0, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 4u, 1u, 0u, 0, 0u);

    st = a7xx_render_pass_end(enc0);
    if (st != M2A_OK) {
        goto cleanup;
    }

    for (uint32_t r = 0u; r < extra_rps; r++) {
        struct m2a_render_pass rpn;
        memset(&rpn, 0, sizeof(rpn));
        rpn.width = extra_dim;
        rpn.height = extra_dim;
        rpn.color_count = 3u;
        rpn.colors[0].bo = rt_rp1_bo;
        rpn.colors[0].layout = &rt_rp1_l;
        rpn.colors[0].format = M2A_FMT_BGRA8_UNORM;
        rpn.colors[0].load_op = (r == 0u) ? A7XX_LOAD_CLEAR : A7XX_LOAD_LOAD;
        rpn.colors[0].store_op = A7XX_STORE_STORE;
        rpn.colors[1].format = M2A_FMT_R8_UNORM;
        rpn.colors[1].samples = 1u;
        rpn.colors[1].memoryless = true;
        rpn.colors[1].load_op = A7XX_LOAD_DONT_CARE;
        rpn.colors[1].store_op = A7XX_STORE_DONT_CARE;
        rpn.colors[2].format = M2A_FMT_BGRA8_UNORM;
        rpn.colors[2].samples = 1u;
        rpn.colors[2].memoryless = true;
        rpn.colors[2].load_op = A7XX_LOAD_DONT_CARE;
        rpn.colors[2].store_op = A7XX_STORE_DONT_CARE;
        rpn.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        rpn.chip = chip;
        rpn.emit_draw_breadcrumbs = true;

        struct a7xx_render_encoder *encn = NULL;
        st = a7xx_render_pass_begin(cb, &rpn, &encn);
        if (st != M2A_OK) {
            goto cleanup;
        }
        a7xx_render_bind_rasterizer(encn, &rast);
        a7xx_render_bind_depth_stencil(encn, cfg->depth_yflip_init ? &ds_zw1 : &ds_cso);
        a7xx_render_bind_viewport_scissor(encn, &vp_extra);
        a7xx_render_bind_vertex_input(encn, &vi_empty);
        if (cfg->per_draw_bindless) {
            a7xx_render_bind_bindless(encn, 3u, heap_tex_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
            a7xx_render_bind_bindless(encn, 4u, heap_samp_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_16B);
            a7xx_render_bind_bindless(encn, 0u, tbl_bo_draw[0], 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
            a7xx_render_bind_bindless(encn, M2A_BINDLESS_SET_STAGE_BUF_FS, tbl_bo_draw[0], 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
        } else if (cfg->use_ubo) {
            a7xx_render_bind_bindless(encn, 0u, tbl_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
            a7xx_render_bind_bindless(encn, M2A_BINDLESS_SET_STAGE_BUF_FS, tbl_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
        }
        a7xx_render_bind_pipeline(encn, &pipe_d0);
        a7xx_render_bind_blend(encn, &blend_off);
        a7xx_render_draw_indexed(encn, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 4u, 1u, 0u, 0, 0u);
        st = a7xx_render_pass_end(encn);
        if (st != M2A_OK) {
            goto cleanup;
        }
    }

    a7xx_cb_ensure_end_flush(cb);
    {
        char start_note[80];
        uint32_t d1_ep = (fs_d1_sh.bin && fs_d1_sh.bin->early_preamble) ? 1u : 0u;
        uint32_t d2_fb = (fs_d2_sh.bin && fs_d2_sh.bin->uses_fbfetch) ? 1u : 0u;
        uint32_t d2_fm = fs_d2_sh.bin ? (uint32_t)fs_d2_sh.bin->fragcoord_compmask : 0u;
        uint32_t d2_lod = (fs_d2_sh.bin && (fs_d2_sh.bin->need_full_quad || fs_d2_sh.bin->need_pixlod))
                              ? 1u : 0u;
        snprintf(start_note, sizeof(start_note), "M2A_PROBE_%s START ep=%u fb=%u fm=%x lod=%u",
                 cfg->tag, d1_ep, d2_fb, d2_fm, d2_lod);
        (void)m2a_device_send_log_note(dev, start_note);
    }

    uint64_t epoch = 0ULL;
    st = m2a_cmdbuf_commit(cb, &epoch);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_cmdbuf_wait_completed(cb, UINT64_MAX);
    if (st != M2A_OK) {
        goto cleanup;
    }

    bool ok = (epoch > 0ULL);
    if (!use_fake && tr_ctx) {
        struct m2a_ios_transport_stats after_stats;
        memset(&after_stats, 0, sizeof(after_stats));
        (void)m2a_ios_adreno_get_stats(tr_ctx, &after_stats);
        ok = ok && (after_stats.submit_count > before_stats.submit_count);
    }
    *out_ok = ok;
    st = ok ? M2A_OK : M2A_ERR_GPU_FAULT;

cleanup:
    if (use_fake && !*out_ok) {
#ifdef M2A_HAS_FAKE_TRANSPORT
        struct m2a_fake_fault_info fault;
        if (m2a_fake_a750_last_fault(tr_ctx, &fault)) {
            fprintf(stderr, "m2a_probe %s fake fault: %s (reg=0x%x ib=%u dw=%u)\n",
                    cfg->tag, fault.detail, fault.opcode_or_reg, fault.ib_index, fault.dword_index);
        } else {
            fprintf(stderr, "m2a_probe %s failed without fake fault (st=%d)\n",
                    cfg->tag, (int)st);
        }
#endif
    }
    {
        char done_note[64];
        snprintf(done_note, sizeof(done_note), "M2A_PROBE_%s ok=%d st=%d",
                 cfg->tag, *out_ok ? 1 : 0, (int)st);
        (void)m2a_device_send_log_note(dev, done_note);
    }
    if (cb) {
        m2a_cmdbuf_release(cb);
    }
    if (q) {
        m2a_queue_destroy(q);
    }
    if (bc_bo) {
        m2a_bo_release(bc_bo);
    }
    if (heap_samp_bo) {
        m2a_bo_release(heap_samp_bo);
    }
    if (heap_tex_bo) {
        m2a_bo_release(heap_tex_bo);
    }
    for (uint32_t d = 0u; d < 4u; d++) {
        if (tbl_bo_draw[d]) {
            m2a_bo_release(tbl_bo_draw[d]);
        }
    }
    if (tbl_bo) {
        m2a_bo_release(tbl_bo);
    }
    if (ubo_bo) {
        m2a_bo_release(ubo_bo);
    }
    if (rt_rp1_bo) {
        m2a_bo_release(rt_rp1_bo);
    }
    if (rt0_bo) {
        m2a_bo_release(rt0_bo);
    }
    if (ib_bo) {
        m2a_bo_release(ib_bo);
    }
    release_ladder_shader(&fs_d3_sh);
    release_ladder_shader(&fs_d2_sh);
    release_ladder_shader(&fs_d1_sh);
    release_ladder_shader(&fs_d0_sh);
    release_ladder_shader(&vs_pos_sh);
    release_ladder_shader(&vs_sh);
    return st;
}
#endif

static m2a_status_t run_gmem_ladder_probe(struct m2a_device *dev, void *tr_ctx,
                                          bool use_fake, bool *out_ok) {
#ifdef M2A_ENABLE_COMPILER
    *out_ok = false;
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    if (!chip) {
        return M2A_ERR_INVALID_ARG;
    }
    struct m2a_lower_a7xx_options lopts;
    memset(&lopts, 0, sizeof(lopts));
    lopts.heap_tex_cap_mask  = 0x000fffffu;
    lopts.heap_samp_cap_mask = 0x0000ffffu;
    lopts.heap_buf_cap_mask  = 0x000fffffu;
    lopts.fb_read_set        = M2A_BINDLESS_SET_INTERNAL_FB;
    lopts.fb_read_slot       = 0u;
    lopts.fb_read_samples    = 1u;
    lopts.preserve_fp16      = true;

    struct m2a_compiler_ctx *cctx = NULL;
    m2a_status_t st = m2a_compiler_create(chip->gpu_id, chip->chip_id, &lopts, &cctx);
    if (st != M2A_OK || !cctx) {
        return st != M2A_OK ? st : M2A_ERR_UNSUPPORTED;
    }

    static const struct probe_ladder_cfg k_steps[10] = {
        { "B1",  false, false, false, false, false, false, false, false, false, false, false },
        { "B2",  true,  true,  false, false, false, false, false, false, false, false, false },
        { "B2b", true,  false, true,  false, false, false, false, false, false, false, false },
        { "B3",  true,  true,  false, true,  true,  false, false, false, false, false, false },
        { "B4",  true,  true,  false, true,  true,  true,  false, false, false, false, false },
        { "B5",  true,  true,  false, true,  true,  true,  true,  false, false, false, false },
        { "B6",  true,  true,  false, true,  true,  true,  true,  true,  false, false, false },
        { "B7",  true,  true,  false, true,  true,  true,  true,  true,  true,  false, false },
        { "B8",  true,  true,  false, true,  true,  true,  true,  true,  true,  true,  false },
        { "B9",  true,  true,  false, true,  true,  true,  true,  true,  true,  true,  true  },
    };
    bool all_steps = true;
    for (uint32_t s = 0u; s < 10u; s++) {
        bool step_ok = false;
        m2a_status_t cst = run_ladder_case(dev, tr_ctx, use_fake, cctx, &lopts,
                                           &k_steps[s], &step_ok);
        if (cst != M2A_OK || !step_ok) {
            all_steps = false;
            st = (cst != M2A_OK) ? cst : M2A_ERR_GPU_FAULT;
            break;
        }
    }
    m2a_compiler_destroy(cctx);
    *out_ok = all_steps;
    return all_steps ? M2A_OK : st;
#else
    (void)dev;
    (void)tr_ctx;
    (void)use_fake;
    *out_ok = true;
    return M2A_OK;
#endif
}

static m2a_status_t run_gmem_smoke(struct m2a_device *dev, void *tr_ctx, bool use_fake,
                                   struct gmem_smoke_result *out) {
    memset(out, 0, sizeof(*out));
    out->executed = true;

    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    if (!chip) {
        out->status = M2A_ERR_INVALID_ARG;
        return M2A_ERR_INVALID_ARG;
    }

    /* 1. Exercise a7xx_gmem_partition on multi-bin 1440x900 RGBA8. */
    struct a7xx_gmem_attach_req part_req = { .cpp = 4u, .samples = 1u };
    struct a7xx_gmem_config part_cfg;
    m2a_status_t st = a7xx_gmem_partition(chip, 1440u, 900u, 1u, 1u, &part_req, false, &part_cfg);
    if (st != M2A_OK || !part_cfg.possible || part_cfg.nbins < 2u ||
        part_cfg.gmem_used_bytes > part_cfg.usable_gmem_bytes) {
        out->status = (st != M2A_OK) ? st : M2A_ERR_INVALID_ARG;
        return out->status;
    }

    /* 2. Verify automatic Sysmem fallback when attachments exceed GMEM budget. */
    struct m2a_chip_info tight_chip = *chip;
    tight_chip.gmem_bytes = 65536u;
    struct m2a_render_pass fb_pass;
    memset(&fb_pass, 0, sizeof(fb_pass));
    fb_pass.width = 256u;
    fb_pass.height = 256u;
    fb_pass.color_count = 8u;
    for (uint32_t i = 0u; i < 8u; i++) {
        fb_pass.colors[i].format = M2A_FMT_RGBA32_FLOAT;
        fb_pass.colors[i].samples = 1u;
        fb_pass.colors[i].load_op = A7XX_LOAD_CLEAR;
        fb_pass.colors[i].store_op = A7XX_STORE_DONT_CARE;
    }
    bool fallback_use_gmem = true;
    struct a7xx_gmem_config fallback_cfg;
    st = a7xx_render_plan_gmem(&fb_pass, &tight_chip, &fallback_use_gmem, &fallback_cfg);
    out->sysmem_fallback = (st == M2A_OK && !fallback_use_gmem);

    struct m2a_bo *vs_bo = NULL;
    struct m2a_bo *fs_bo = NULL;
    struct m2a_bo *vb_bo = NULL;
    struct m2a_bo *res_bo = NULL;
    struct m2a_queue *q = NULL;
    struct m2a_cmdbuf *cb_inspect = NULL;
    struct m2a_cmdbuf *cb_exec = NULL;
    uint32_t *ib_words = NULL;

    struct m2a_ios_transport_stats before_stats;
    memset(&before_stats, 0, sizeof(before_stats));
    if (!use_fake && tr_ctx) {
        (void)m2a_ios_adreno_get_stats(tr_ctx, &before_stats);
    }

    st = m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    void *vs_map = m2a_bo_cpu_map(vs_bo);
    void *fs_map = m2a_bo_cpu_map(fs_bo);
    void *vb_map = m2a_bo_cpu_map(vb_bo);
    if (!vs_map || !fs_map || !vb_map) {
        st = M2A_ERR_IO;
        goto cleanup;
    }
    memcpy(vs_map, vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(fs_map, fs_col_bin, sizeof(fs_col_bin));
    memset(vb_map, 0, 1024u);
    {
        /* Full-screen green triangle at z=0.5f across all 4 bins (stride 32B: vec4 pos + vec4 col). */
        static const float k_tri_verts[3u * 8u] = {
            -1.0f, -1.0f, 0.5f, 1.0f,  0.0f, 1.0f, 0.0f, 1.0f,
             3.0f, -1.0f, 0.5f, 1.0f,  0.0f, 1.0f, 0.0f, 1.0f,
            -1.0f,  3.0f, 0.5f, 1.0f,  0.0f, 1.0f, 0.0f, 1.0f,
        };
        memcpy(vb_map, k_tri_verts, sizeof(k_tri_verts));
    }
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 1024ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.format = M2A_FMT_RGBA8_UNORM;
    td.type = A7XX_TEX_TYPE_2D;
    td.width = 384u;
    td.height = 256u;
    td.mip_levels = 1u;
    td.array_layers = 1u;
    td.samples = 1u;
    td.usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR;

    struct a7xx_tex_layout res_layout;
    st = a7xx_tex_layout_init(&res_layout, &td, chip);
    if (st != M2A_OK) {
        goto cleanup;
    }
    uint64_t res_bytes = res_layout.total_size > 4096ULL ? res_layout.total_size : 4096ULL;
    st = m2a_bo_alloc(dev, res_bytes, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &res_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    void *res_map = m2a_bo_cpu_map(res_bo);
    if (!res_map) {
        st = M2A_ERR_IO;
        goto cleanup;
    }
    memset(res_map, 0x5a, (size_t)res_bytes);
    m2a_bo_sync_cache(res_bo, 0ULL, res_bytes, M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline_desc pdesc;
    memset(&pdesc, 0, sizeof(pdesc));
    fill_vs_pos_col_desc(&pdesc.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pdesc.fs, fs_bo, 0ULL);
    pdesc.prim_type = A7XX_PRIM_TRILIST;
    pdesc.samples = 4u;
    pdesc.mrt_count = 1u;
    pdesc.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pdesc.chip = chip;

    struct a7xx_graphics_pipeline pipe;
    st = a7xx_graphics_pipeline_bake(&pipe, &pdesc);
    if (st != M2A_OK) {
        goto cleanup;
    }

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;
    struct a7xx_rasterizer_desc rd = { .cull_mode = A7XX_CULL_NONE, .depth_clip_enable = true };
    struct a7xx_blend_desc bd = { .mrt_count = 1u, .sample_mask = 0xffffu };
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_depth_stencil_desc dsd = {
        .has_depth = true,
        .depth_test_enable = true,
        .depth_write_enable = true,
        .depth_compare_op = A7XX_CMP_LESS,
    };
    struct a7xx_viewport_scissor_desc vpd = { .viewport_count = 1u };
    vpd.viewports[0] = (struct a7xx_viewport){ 0.0f, 0.0f, 384.0f, 256.0f, 0.0f, 1.0f };
    vpd.scissors[0] = (struct a7xx_scissor){ 0u, 0u, 384u, 256u };
    struct a7xx_vertex_input_desc vid = { .binding_count = 1u, .attrib_count = 2u };
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){ 0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u };
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){ 1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u };
    if (a7xx_rasterizer_cso_bake(&rast, &rd) != M2A_OK ||
        a7xx_blend_cso_bake(&blend, &bd) != M2A_OK ||
        a7xx_depth_stencil_cso_bake(&ds, &dsd) != M2A_OK ||
        a7xx_viewport_scissor_cso_bake(&vp, &vpd) != M2A_OK ||
        a7xx_vertex_input_cso_bake(&vi, &vid) != M2A_OK) {
        st = M2A_ERR_INVALID_ARG;
        goto cleanup;
    }

    st = m2a_queue_create(dev, 0u, &q);
    if (st != M2A_OK) {
        goto cleanup;
    }

    /* 3. Inspect IB1 stream for pure Memoryless + DontCare zero-store validation (0 B BO, 0 stores). */
    ib_words = (uint32_t *)malloc(32768u * sizeof(uint32_t));
    if (!ib_words) {
        st = M2A_ERR_NO_MEM;
        goto cleanup;
    }
    struct m2a_cs inspect_cs;
    (void)m2a_cs_init_external(&inspect_cs, ib_words, 32768u);

    struct m2a_render_pass pass;
    memset(&pass, 0, sizeof(pass));
    pass.width = 384u;
    pass.height = 256u;
    pass.color_count = 1u;
    pass.colors[0].bo = NULL;
    pass.colors[0].memoryless = true;
    pass.colors[0].samples = 4u;
    pass.colors[0].format = M2A_FMT_RGBA8_UNORM;
    pass.colors[0].load_op = A7XX_LOAD_CLEAR;
    pass.colors[0].store_op = A7XX_STORE_DONT_CARE;
    pass.colors[0].clear_color[0] = 0.05f;
    pass.colors[0].clear_color[1] = 0.05f;
    pass.colors[0].clear_color[2] = 0.10f;
    pass.colors[0].clear_color[3] = 1.0f;
    pass.has_ds = true;
    pass.ds.bo = NULL;
    pass.ds.memoryless = true;
    pass.ds.samples = 4u;
    pass.ds.format = M2A_FMT_D24_UNORM_S8_UINT;
    pass.ds.depth_load_op = A7XX_LOAD_CLEAR;
    pass.ds.stencil_load_op = A7XX_LOAD_DONT_CARE;
    pass.ds.store_op = A7XX_STORE_DONT_CARE;
    pass.ds.clear_depth = 1.0f;
    pass.force_hw_binning = true;
    pass.chip = chip;
    pass.cs = &inspect_cs;

    out->memoryless_bo_bytes =
        (pass.colors[0].bo ? pass.colors[0].bo->alloc_size : 0ULL) +
        (pass.ds.bo ? pass.ds.bo->alloc_size : 0ULL);

    st = m2a_cmdbuf_begin(q, &cb_inspect);
    if (st != M2A_OK) {
        goto cleanup;
    }
    struct a7xx_render_encoder *renc = NULL;
    st = a7xx_render_pass_begin(cb_inspect, &pass, &renc);
    if (st != M2A_OK || !renc->use_gmem) {
        st = (st != M2A_OK) ? st : M2A_ERR_INVALID_ARG;
        goto cleanup;
    }
    out->nbins = renc->gmem.nbins;
    out->gmem_used_bytes = renc->gmem.gmem_used_bytes;
    out->usable_gmem_bytes = renc->gmem.usable_gmem_bytes;

    a7xx_render_bind_pipeline(renc, &pipe);
    a7xx_render_bind_rasterizer(renc, &rast);
    a7xx_render_bind_blend(renc, &blend);
    a7xx_render_bind_depth_stencil(renc, &ds);
    a7xx_render_bind_viewport_scissor(renc, &vp);
    a7xx_render_bind_vertex_input(renc, &vi);
    a7xx_render_bind_vb(renc, 0u, vb_bo, 0ULL, 1024u, 32u);
    a7xx_render_draw(renc, 3u, 1u, 0u, 0u);
    st = a7xx_render_pass_end(renc);
    if (st != M2A_OK) {
        goto cleanup;
    }

    uint32_t dw = m2a_cs_dwords(&inspect_cs);
    uint32_t bin_markers = gmem_smoke_count_marker(ib_words, dw, 0x1fu, M2A_A7XX_RM_BIN_RENDER_END);
    out->clear_blits = gmem_smoke_count_vgt_blit(ib_words, dw, 2u);
    out->load_blits = gmem_smoke_count_vgt_blit(ib_words, dw, 3u);
    out->store_blits = gmem_smoke_count_vgt_blit(ib_words, dw, 0u);

    /* 4. Submit real GMEM Memoryless + MSAA Resolve CB using default visibility path and verify pixels. */
    pass.cs = NULL;
    pass.force_hw_binning = false;
    pass.colors[0].resolve_bo = res_bo;
    pass.colors[0].resolve_layout = &res_layout;

    st = m2a_cmdbuf_begin(q, &cb_exec);
    if (st != M2A_OK) {
        goto cleanup;
    }
    struct a7xx_render_encoder *exec_enc = NULL;
    st = a7xx_render_pass_begin(cb_exec, &pass, &exec_enc);
    if (st != M2A_OK) {
        goto cleanup;
    }
    a7xx_render_bind_pipeline(exec_enc, &pipe);
    a7xx_render_bind_rasterizer(exec_enc, &rast);
    a7xx_render_bind_blend(exec_enc, &blend);
    a7xx_render_bind_depth_stencil(exec_enc, &ds);
    a7xx_render_bind_viewport_scissor(exec_enc, &vp);
    a7xx_render_bind_vertex_input(exec_enc, &vi);
    a7xx_render_bind_vb(exec_enc, 0u, vb_bo, 0ULL, 1024u, 32u);
    a7xx_render_draw(exec_enc, 3u, 1u, 0u, 0u);
    st = a7xx_render_pass_end(exec_enc);
    if (st != M2A_OK) {
        goto cleanup;
    }
    a7xx_cb_ensure_end_flush(cb_exec);
    st = m2a_cmdbuf_commit(cb_exec, &out->epoch);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_cmdbuf_wait_completed(cb_exec, UINT64_MAX);
    if (st != M2A_OK) {
        goto cleanup;
    }

    bool backend_ok = true;
    if (use_fake) {
#ifdef M2A_HAS_FAKE_TRANSPORT
        struct m2a_fake_fault_info fault;
        backend_ok = !m2a_fake_a750_last_fault(tr_ctx, &fault);
#else
        backend_ok = false;
#endif
    } else if (tr_ctx) {
        struct m2a_ios_transport_stats after_stats;
        memset(&after_stats, 0, sizeof(after_stats));
        (void)m2a_ios_adreno_get_stats(tr_ctx, &after_stats);
        backend_ok = (after_stats.submit_count > before_stats.submit_count);
    }

    out->pixel_readback_ok = true;
    if (!use_fake) {
        m2a_bo_sync_cache(res_bo, 0ULL, res_bytes, M2A_CACHE_INVALIDATE);
        static const uint32_t k_pts[4][2] = { {96u, 64u}, {288u, 64u}, {96u, 192u}, {288u, 192u} };
        const uint8_t *base = (const uint8_t *)res_map;
        uint32_t pitch = res_layout.slices[0].pitch;
        for (uint32_t p = 0u; p < 4u; p++) {
            const uint8_t *pxp = base + (size_t)k_pts[p][1] * pitch + (size_t)k_pts[p][0] * 4u;
            uint32_t px = (uint32_t)pxp[0] | ((uint32_t)pxp[1] << 8) |
                          ((uint32_t)pxp[2] << 16) | ((uint32_t)pxp[3] << 24);
            if (p == 0u) {
                out->sample_px = px;
            }
            if (px == 0x5a5a5a5au || pxp[0] > 15u || pxp[1] < 240u || pxp[2] > 15u || pxp[3] < 240u) {
                out->pixel_readback_ok = false;
                out->sample_px = px;
                break;
            }
        }
    }

    out->gmem_4draw_ok = false;
    (void)run_gmem_4draw_probe(dev, tr_ctx, use_fake, &out->gmem_4draw_ok);
    out->gmem_ladder_ok = false;
    (void)run_gmem_ladder_probe(dev, tr_ctx, use_fake, &out->gmem_ladder_ok);

    out->passed = backend_ok && out->sysmem_fallback && out->pixel_readback_ok &&
                  (out->memoryless_bo_bytes == 0ULL) &&
                  (out->nbins >= 2u) && (bin_markers == out->nbins) &&
                  (out->clear_blits == 2u * out->nbins) && (out->load_blits == 0u) &&
                  (out->store_blits == 0u) && (out->epoch > 0u) &&
                  out->gmem_4draw_ok && out->gmem_ladder_ok;
    st = out->passed ? M2A_OK : M2A_ERR_GPU_FAULT;

cleanup:
    out->status = st;
    if (cb_exec) {
        m2a_cmdbuf_release(cb_exec);
    }
    if (cb_inspect) {
        m2a_cmdbuf_release(cb_inspect);
    }
    if (q) {
        m2a_queue_destroy(q);
    }
    free(ib_words);
    if (res_bo) {
        m2a_bo_release(res_bo);
    }
    if (vb_bo) {
        m2a_bo_release(vb_bo);
    }
    if (fs_bo) {
        m2a_bo_release(fs_bo);
    }
    if (vs_bo) {
        m2a_bo_release(vs_bo);
    }
    return st;
}

#ifdef __APPLE__
static IOSurfaceRef create_probe_iosurface(uint64_t buf_bytes, const void *init_data) {
    int32_t width = 64;
    int32_t height = (int32_t)(buf_bytes / (64u * 4u));
    if (height < 1) {
        height = 1;
    }
    int32_t bpe = 4;
    int32_t bpr = width * bpe;
    int32_t alloc_i32 = (int32_t)buf_bytes;
    CFNumberRef n_w = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &width);
    CFNumberRef n_h = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &height);
    CFNumberRef n_bpe = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &bpe);
    CFNumberRef n_bpr = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &bpr);
    CFNumberRef n_sz = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &alloc_i32);
    const void *keys[5] = {
        kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement,
        kIOSurfaceBytesPerRow, kIOSurfaceAllocSize
    };
    const void *vals[5] = { n_w, n_h, n_bpe, n_bpr, n_sz };
    CFDictionaryRef dict = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 5,
                                              &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);
    if (n_w) CFRelease(n_w);
    if (n_h) CFRelease(n_h);
    if (n_bpe) CFRelease(n_bpe);
    if (n_bpr) CFRelease(n_bpr);
    if (n_sz) CFRelease(n_sz);

    IOSurfaceRef surf = NULL;
    if (dict) {
        surf = IOSurfaceCreate(dict);
        CFRelease(dict);
    }
    if (surf && init_data) {
        (void)IOSurfaceLock(surf, 0u, NULL);
        void *sbase = IOSurfaceGetBaseAddress(surf);
        if (sbase) {
            memcpy(sbase, init_data, (size_t)buf_bytes);
        }
        (void)IOSurfaceUnlock(surf, 0u, NULL);
    }
    return surf;
}
#endif

static m2a_status_t run_iosurface_roundtrip(struct m2a_device *dev, void *ios_ctx,
                                            bool use_fake, struct iosurface_rt_result *out) {
    memset(out, 0, sizeof(*out));
    out->executed = true;

    const struct m2a_gpu_caps *caps = m2a_device_caps(dev);
    uint64_t buf_bytes = (uint64_t)caps->host_page_size;
    uint32_t word_count = (uint32_t)(buf_bytes / sizeof(uint32_t));
    void *raw_buf = NULL;
    if (posix_memalign(&raw_buf, (size_t)caps->host_page_size, (size_t)buf_bytes) != 0 || !raw_buf) {
        out->status = M2A_ERR_NO_MEM;
        return M2A_ERR_NO_MEM;
    }
    uint32_t *host_buf = (uint32_t *)raw_buf;
    memset(host_buf, 0, (size_t)buf_bytes);

    for (uint32_t i = 0u; i < word_count; i++) {
        host_buf[i] = 0xa5a50000u ^ (i * 131u);
    }

    const uint32_t mock_surface_id = 0x5151u;
    void *mock_ref = NULL;
#ifdef __APPLE__
    IOSurfaceRef apple_surf = NULL;
#endif
    struct m2a_bo *bo = NULL;
    struct m2a_bo *cs_bo = NULL;
    struct m2a_queue *q = NULL;
    struct m2a_cmdbuf *cb = NULL;
    m2a_status_t st = M2A_OK;

    if (!use_fake && ios_ctx) {
#ifdef __APPLE__
        for (uint32_t attempt = 0u; attempt < 5u && !apple_surf; attempt++) {
            apple_surf = create_probe_iosurface(buf_bytes, host_buf);
            if (!apple_surf && attempt + 1u < 5u) {
                usleep(50000);
            }
        }
        if (!apple_surf) {
            st = M2A_ERR_NO_MEM;
            goto cleanup;
        }
        st = m2a_ios_import_iosurface(dev, 0u, (void *)apple_surf, 0u, buf_bytes,
                                      M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, &bo);
#else
        st = m2a_ios_mock_register_surface(ios_ctx, mock_surface_id, host_buf, buf_bytes, &mock_ref);
        if (st != M2A_OK) {
            goto cleanup;
        }
        st = m2a_ios_import_iosurface(dev, mock_surface_id, mock_ref, 0u, buf_bytes,
                                      M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, &bo);
#endif
    } else {
        st = m2a_bo_import_host(dev, host_buf, buf_bytes,
                                M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, &bo);
    }
    if (st != M2A_OK) {
        goto cleanup;
    }

    out->iova = bo->iova;
    out->alloc_size = bo->alloc_size;

    void *mapped = m2a_bo_cpu_map(bo);
    if (!mapped) {
        st = M2A_ERR_IO;
        goto cleanup;
    }
    m2a_bo_sync_cache(bo, 0u, buf_bytes, M2A_CACHE_CLEAN);

    st = m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, false, &cs_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }

    st = m2a_queue_create(dev, 0u, &q);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_cmdbuf_begin(q, &cb);
    if (st != M2A_OK) {
        goto cleanup;
    }

    struct m2a_cs cs;
    st = m2a_cs_init(&cs, cs_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    a7xx_emit_thread_control(&cs, M2A_CP_SET_THREAD_BR, false);
    m2a_cs_pkt7(&cs, M2A_CP_MEM_WRITE, 3u);
    m2a_cs_emit64(&cs, bo->iova);
    m2a_cs_emit(&cs, 0xcafebabeu);
    a7xx_emit_wait_mem_writes(&cs);
    a7xx_emit_wait_for_idle(&cs);
    a7xx_emit_thread_control(&cs, M2A_CP_SET_THREAD_BOTH, true);

    m2a_bo_sync_cache(cs_bo, 0u, (uint64_t)m2a_cs_dwords(&cs) * 4u, M2A_CACHE_CLEAN);
    st = m2a_cmdbuf_attach_bo(cb, bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_cmdbuf_add_ib(cb, cs_bo, m2a_cs_dwords(&cs));
    if (st != M2A_OK) {
        goto cleanup;
    }
    a7xx_cb_ensure_end_flush(cb);
    st = m2a_cmdbuf_commit(cb, NULL);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_cmdbuf_wait_completed(cb, UINT64_MAX);
    if (st != M2A_OK) {
        goto cleanup;
    }

    m2a_bo_sync_cache(bo, 0u, buf_bytes, M2A_CACHE_INVALIDATE);

    const uint32_t *rb = (const uint32_t *)mapped;
    uint32_t ok_words = 0u;
#ifdef __APPLE__
    const bool expect_mem_write = true;
#else
    const bool expect_mem_write = use_fake;
#endif
    for (uint32_t i = 0u; i < word_count; i++) {
        uint32_t expected = (i == 0u && expect_mem_write) ? 0xcafebabeu : (0xa5a50000u ^ (i * 131u));
        if (rb[i] == expected) {
            ok_words++;
        }
    }
    out->words_verified = ok_words;
    out->passed = (ok_words == word_count) &&
                  m2a_addr_range_in_bounds(caps->va_start, caps->va_size,
                                           bo->iova, bo->alloc_size);
    st = out->passed ? M2A_OK : M2A_ERR_IO;
    m2a_bo_cpu_unmap(bo);

cleanup:
    out->status = st;
    if (cb) {
        m2a_cmdbuf_release(cb);
    }
    if (q) {
        m2a_queue_destroy(q);
    }
    if (cs_bo) {
        m2a_bo_release(cs_bo);
    }
    if (bo) {
        m2a_bo_release(bo);
    }
#ifdef __APPLE__
    if (apple_surf) {
        CFRelease(apple_surf);
    }
    (void)mock_surface_id;
    (void)mock_ref;
#else
    if (!use_fake && ios_ctx) {
        m2a_ios_mock_unregister_surface(ios_ctx, mock_surface_id);
    }
#endif
    free(host_buf);
    return st;
}

#ifdef M2A_ENABLE_COMPILER
static m2a_status_t run_compile_smoke(struct m2a_device *dev, void *tr_ctx, bool use_fake,
                                      struct compile_smoke_result *out) {
    memset(out, 0, sizeof(*out));
    out->executed = true;

    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    struct m2a_compiler_ctx *cctx = NULL;
    struct m2a_shader_bin *bin = NULL;
    struct m2a_shader_bin *cached = NULL;
    struct m2a_bo *shader_bo = NULL;
    struct m2a_bo *src_bo = NULL;
    struct m2a_bo *dst_bo = NULL;
    struct m2a_queue *q = NULL;
    struct m2a_cmdbuf *cb = NULL;

    char cache_tmpl[] = "/tmp/m2a_probe_cache_XXXXXX";
    char *cache_dir = mkdtemp(cache_tmpl);
    char entry_path[256];
    entry_path[0] = '\0';

    m2a_status_t st = m2a_compiler_create(chip->gpu_id, chip->chip_id, NULL, &cctx);
    if (st != M2A_OK) {
        fprintf(stderr, "compile_smoke: m2a_compiler_create(gpu=%u chip=0x%x) failed: %d\n",
                chip->gpu_id, chip->chip_id, (int)st);
        goto cleanup;
    }
    struct m2a_hw_limits limits;
    st = m2a_compiler_get_hw_limits(cctx, &limits);
    if (st != M2A_OK) {
        goto cleanup;
    }

    char err_buf[256];
    memset(err_buf, 0, sizeof(err_buf));
    st = m2a_compile_metallib_fn(cctx, g_probe_metallib, sizeof(g_probe_metallib), "k_add",
                                 NULL, 0u, &bin, err_buf, sizeof(err_buf));
    if (st != M2A_OK || !bin) {
        fprintf(stderr, "compile_smoke: m2a_compile_metallib_fn failed (%d): %s\n",
                (int)st, err_buf);
        goto cleanup;
    }

    uint8_t digest[32];
    st = m2a_shader_cache_compute_digest(g_probe_metallib, sizeof(g_probe_metallib),
                                         "k_add", 5u,
                                         chip->gpu_id, chip->chip_id,
                                         M2A_SHADER_CACHE_ABI_VER, digest);
    if (st != M2A_OK) {
        goto cleanup;
    }

    if (cache_dir && chmod(cache_dir, 0700) == 0) {
        if (m2a_shader_cache_store(cache_dir, digest, M2A_SHADER_CACHE_ABI_VER, bin) == M2A_OK) {
            if (m2a_shader_cache_lookup(cache_dir, digest, chip->gpu_id, chip->chip_id,
                                        M2A_SHADER_CACHE_ABI_VER, &limits, &cached) == M2A_OK &&
                cached) {
                out->cache_hit = (cached->code_bytes == bin->code_bytes) &&
                                 (memcmp(cached->code, bin->code, bin->code_bytes) == 0);
            }
            static const char hex[] = "0123456789abcdef";
            char hex_str[65];
            for (size_t i = 0u; i < 32u; i++) {
                hex_str[i * 2u] = hex[(digest[i] >> 4u) & 0xfu];
                hex_str[i * 2u + 1u] = hex[digest[i] & 0xfu];
            }
            hex_str[64] = '\0';
            (void)snprintf(entry_path, sizeof(entry_path), "%s/%s.m2ac", cache_dir, hex_str);
        }
    }

    const struct m2a_shader_bin *use_bin = cached ? cached : bin;
    out->code_bytes = use_bin->code_bytes;
    out->instrlen = use_bin->instrlen;

    st = m2a_bo_alloc(dev, (uint64_t)use_bin->code_bytes,
                      M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &shader_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_bo_alloc(dev, 1024ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &src_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_bo_alloc(dev, 1024ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &dst_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    void *sh_ptr = m2a_bo_cpu_map(shader_bo);
    void *src_ptr = m2a_bo_cpu_map(src_bo);
    void *dst_ptr = m2a_bo_cpu_map(dst_bo);
    if (!sh_ptr || !src_ptr || !dst_ptr) {
        st = M2A_ERR_IO;
        goto cleanup;
    }
    memcpy(sh_ptr, use_bin->code, use_bin->code_bytes);
    memset(src_ptr, 0, 1024u);
    memset(dst_ptr, 0, 1024u);
    m2a_bo_sync_cache(shader_bo, 0ULL, (uint64_t)use_bin->code_bytes, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(src_bo, 0ULL, 1024ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(dst_bo, 0ULL, 1024ULL, M2A_CACHE_CLEAN);

    st = m2a_queue_create(dev, 0u, &q);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_cmdbuf_begin(q, &cb);
    if (st != M2A_OK) {
        goto cleanup;
    }

    const struct m2a_compute_buf_binding bindings[2] = {
        { .set = 0u, .slot = M2A_STAGE_BUF_IBO_BASE_VS + 0u, .kind = M2A_BINDLESS_BUF_IBO_RW,
          .bo = dst_bo, .size_bytes = 1024ULL, .elem_bytes = 4u },
        { .set = 0u, .slot = M2A_STAGE_BUF_IBO_BASE_VS + 1u, .kind = M2A_BINDLESS_BUF_IBO_RO,
          .bo = src_bo, .size_bytes = 1024ULL, .elem_bytes = 4u },
    };

    struct m2a_compute_dispatch disp;
    memset(&disp, 0, sizeof(disp));
    disp.shader_bo = shader_bo;
    disp.shader_bytes = use_bin->code_bytes;
    disp.full_regs = use_bin->full_regs ? use_bin->full_regs : 1u;
    disp.half_regs = use_bin->half_regs;
    disp.branchstack = use_bin->branchstack;
    disp.constlen_vec4 = use_bin->constlen;
    disp.shared_bytes = use_bin->shared_bytes;
    disp.merged_regs = true;
    disp.early_preamble = use_bin->early_preamble;
    disp.local_id_regid = 0x00u;
    disp.linear_local_id_regid = 0xfcu;
    disp.workgroup_id_regid = 0xfcu;
    disp.workgroup_size_regid = 0xfcu;
    disp.workgroup_offset_regid = 0xfcu;
    disp.uses_bindless_ibo = true;
    disp.num_ibo = 2u;
    disp.local_size[0] = 64u;
    disp.local_size[1] = 1u;
    disp.local_size[2] = 1u;
    disp.workgroups[0] = 4u;
    disp.workgroups[1] = 1u;
    disp.workgroups[2] = 1u;
    disp.bindings = bindings;
    disp.binding_count = 2u;

    m2a_a7xx_hw_ops()->emit_compute(cb, &disp);
    a7xx_cb_ensure_end_flush(cb);
    st = m2a_cmdbuf_commit(cb, &out->epoch);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_cmdbuf_wait_completed(cb, UINT64_MAX);
    if (st != M2A_OK) {
        goto cleanup;
    }

    bool backend_ok = true;
    if (use_fake) {
#ifdef M2A_HAS_FAKE_TRANSPORT
        struct m2a_fake_fault_info fault;
        backend_ok = !m2a_fake_a750_last_fault(tr_ctx, &fault);
#else
        backend_ok = false;
#endif
    } else {
        (void)tr_ctx;
    }

    out->passed = backend_ok && out->cache_hit && (out->code_bytes >= M2A_SHADER_ALIGN) &&
                  ((out->code_bytes % M2A_SHADER_ALIGN) == 0u) && (out->epoch > 0u);
    st = out->passed ? M2A_OK : M2A_ERR_GPU_FAULT;

cleanup:
    out->status = st;
    if (cb) {
        m2a_cmdbuf_release(cb);
    }
    if (q) {
        m2a_queue_destroy(q);
    }
    if (dst_bo) {
        m2a_bo_release(dst_bo);
    }
    if (src_bo) {
        m2a_bo_release(src_bo);
    }
    if (shader_bo) {
        m2a_bo_release(shader_bo);
    }
    if (cached) {
        m2a_shader_bin_free(cached);
    }
    if (bin) {
        m2a_shader_bin_free(bin);
    }
    if (cctx) {
        m2a_compiler_destroy(cctx);
    }
    if (entry_path[0] != '\0') {
        (void)unlink(entry_path);
    }
    if (cache_dir) {
        (void)rmdir(cache_dir);
    }
    return st;
}
#endif

#ifdef __APPLE__
static void wait_for_ios_service(const char *explicit_service) {
    const char *env_svc = getenv(M2A_IOS_ENV_SERVICE);
    const char *svc_wait = (explicit_service && explicit_service[0] != '\0')
                               ? explicit_service
                               : ((env_svc && env_svc[0] != '\0') ? env_svc : M2A_IOS_DEFAULT_SERVICE);
    const bool allow_fallback = (!explicit_service || explicit_service[0] == '\0') &&
                                (!env_svc || env_svc[0] == '\0');
#ifdef kIOMainPortDefault
    mach_port_t main_port = kIOMainPortDefault;
#else
    mach_port_t main_port = MACH_PORT_NULL;
#endif
    struct timespec pause_ts = { .tv_sec = 0, .tv_nsec = 500000000L };

    for (unsigned attempt = 0u; attempt < 180u; attempt++) {
        CFMutableDictionaryRef m = IOServiceMatching(svc_wait);
        io_service_t svc = m ? IOServiceGetMatchingService(main_port, m) : IO_OBJECT_NULL;
        if (svc == IO_OBJECT_NULL && allow_fallback) {
            CFMutableDictionaryRef mf = IOServiceMatching("IOAcceleratorES");
            svc = mf ? IOServiceGetMatchingService(main_port, mf) : IO_OBJECT_NULL;
        }
        if (svc != IO_OBJECT_NULL) {
            IOObjectRelease(svc);
            (void)sleep(2u);
            break;
        }
        (void)nanosleep(&pause_ts, NULL);
    }
}

static bool run_plugin_smoke(char *msg, size_t msg_cap) {
    const char *path = "/System/Library/Extensions/Metal2Adreno.bundle/Metal2Adreno";
    void *h = dlopen(path, RTLD_NOW);
    if (!h) {
        const char *err = dlerror();
        snprintf(msg, msg_cap, "dlopen fail: %s", err ? err : "unknown");
        return false;
    }
    typedef bool (*smoke_fn_t)(char *, size_t);
    union {
        void       *obj;
        smoke_fn_t  fn;
    } sym;
    sym.obj = dlsym(h, "m2a_plugin_smoke_test");
    if (!sym.fn) {
        snprintf(msg, msg_cap, "dlsym m2a_plugin_smoke_test failed");
        dlclose(h);
        return false;
    }
    char detail[128];
    memset(detail, 0, sizeof(detail));
    bool ok = sym.fn(detail, sizeof(detail));
    snprintf(msg, msg_cap, "%s (%s)", ok ? "PASS" : "FAIL", detail);
    dlclose(h);
    return ok;
}
#endif

int main(int argc, char **argv) {
    struct probe_options opt;
    if (!parse_args(argc, argv, &opt)) {
        print_usage(argv[0]);
        return 1;
    }

    const struct m2a_transport_ops *tr_ops = NULL;
    void *tr_ctx = NULL;
    const char *backend_name = opt.use_fake ? "fake_a750" : "ios_adreno";
    m2a_status_t st = M2A_OK;

    if (opt.use_fake) {
#ifdef M2A_HAS_FAKE_TRANSPORT
        struct m2a_fake_a750_config fcfg;
        memset(&fcfg, 0, sizeof(fcfg));
        fcfg.va_bits = 36u;
        fcfg.client_iova = true;
        fcfg.io_coherent = false;
        fcfg.post_submit_note = true;
        fcfg.strict_cache_sync = true;
        st = m2a_fake_a750_create(&fcfg, &tr_ops, &tr_ctx);
#else
        fprintf(stderr, "--fake is not enabled in this build\n");
        return 2;
#endif
    } else {
#ifdef __APPLE__
        if (opt.wait_service) {
            wait_for_ios_service(opt.service_name);
        }
#endif
        struct m2a_ios_transport_cfg icfg;
        m2a_ios_default_config(&icfg);
        icfg.service_name = opt.service_name;
        if (opt.has_open_type) {
            icfg.open_type = opt.open_type;
        }
        if (opt.has_abi_mode) {
            icfg.abi_mode = opt.abi_mode;
        }
        if (opt.has_tunnel_magic) {
            icfg.tunnel_magic = opt.tunnel_magic;
        }
        st = m2a_ios_adreno_create(&icfg, &tr_ops, &tr_ctx);
    }

    if (st != M2A_OK) {
        fprintf(stderr, "Transport create (%s) failed: %d\n", backend_name, (int)st);
        return 1;
    }

    struct m2a_device_config dcfg;
    memset(&dcfg, 0, sizeof(dcfg));
    struct m2a_device *dev = NULL;
    st = m2a_device_create(tr_ops, tr_ctx, &dcfg, &dev);
    if (st != M2A_OK) {
        fprintf(stderr, "m2a_device_create failed: %d\n", (int)st);
        if (opt.use_fake) {
#ifdef M2A_HAS_FAKE_TRANSPORT
            m2a_fake_a750_destroy(tr_ctx);
#endif
        } else {
            m2a_ios_adreno_destroy(tr_ctx);
        }
        return 1;
    }

    const struct m2a_gpu_caps *caps = m2a_device_caps(dev);
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);

    struct m2a_scenario_result c01_res;
    memset(&c01_res, 0, sizeof(c01_res));
    if (opt.run_c01) {
#ifdef __APPLE__
        if (!opt.use_fake) {
            (void)m2a_run_c01_compute(dev, opt.elements, &c01_res);
        } else {
            (void)run_c01_pm4(dev, tr_ctx, true, opt.elements, &c01_res);
        }
#else
        (void)run_c01_pm4(dev, tr_ctx, opt.use_fake, opt.elements, &c01_res);
#endif
    }

    struct render_smoke_result rs_res;
    memset(&rs_res, 0, sizeof(rs_res));
    if (opt.run_render_smoke) {
        (void)run_render_smoke(dev, tr_ctx, opt.use_fake, &rs_res);
    }

    struct gmem_smoke_result gmem_res;
    memset(&gmem_res, 0, sizeof(gmem_res));
    if (opt.run_gmem_smoke) {
        (void)run_gmem_smoke(dev, tr_ctx, opt.use_fake, &gmem_res);
    }

    struct iosurface_rt_result io_res;
    memset(&io_res, 0, sizeof(io_res));
    if (opt.run_iosurface_rt) {
        (void)run_iosurface_roundtrip(dev, opt.use_fake ? NULL : tr_ctx, opt.use_fake, &io_res);
    }

    struct compile_smoke_result comp_res;
    memset(&comp_res, 0, sizeof(comp_res));
    if (opt.run_compile_smoke) {
#ifdef M2A_ENABLE_COMPILER
        (void)run_compile_smoke(dev, tr_ctx, opt.use_fake, &comp_res);
#else
        comp_res.executed = true;
        comp_res.status = M2A_ERR_UNSUPPORTED;
        comp_res.passed = false;
#endif
    }

    bool plugin_ok = true;
    char plugin_msg[192];
    plugin_msg[0] = '\0';
    if (opt.run_plugin_smoke) {
#ifdef __APPLE__
        plugin_ok = run_plugin_smoke(plugin_msg, sizeof(plugin_msg));
#else
        snprintf(plugin_msg, sizeof(plugin_msg), "SKIP (non-apple)");
#endif
    }

    bool all_ok = true;
    if (opt.run_c01 && !c01_res.passed) {
        all_ok = false;
    }
    if (opt.run_render_smoke && !rs_res.passed) {
        all_ok = false;
    }
    if (opt.run_gmem_smoke && !gmem_res.passed) {
        all_ok = false;
    }
    if (opt.run_iosurface_rt && !io_res.passed) {
        all_ok = false;
    }
    if (opt.run_compile_smoke && !comp_res.passed) {
        all_ok = false;
    }
    if (opt.run_plugin_smoke && !plugin_ok) {
        all_ok = false;
    }

    if (opt.json_out) {
        printf("{\n");
        printf("  \"transport\": \"%s\",\n", backend_name);
        if (opt.run_caps) {
            printf("  \"caps\": {\n");
            printf("    \"chip_id\": \"0x%08x\",\n", chip->chip_id);
            printf("    \"gpu_id\": %u,\n", chip->gpu_id);
            printf("    \"gen\": %d,\n", (int)chip->gen);
            printf("    \"gmem_bytes\": %u,\n", caps->gmem_bytes);
            printf("    \"gmem_base\": \"0x%" PRIx64 "\",\n", caps->gmem_base);
            printf("    \"uche_trap_base\": \"0x%" PRIx64 "\",\n", caps->uche_trap_base);
            printf("    \"va_start\": \"0x%" PRIx64 "\",\n", caps->va_start);
            printf("    \"va_size\": \"0x%" PRIx64 "\",\n", caps->va_size);
            printf("    \"host_page_size\": %u,\n", caps->host_page_size);
            printf("    \"ubwc_version\": %u,\n", caps->ubwc_version);
            printf("    \"cap_flags\": \"0x%08x\",\n", caps->cap_flags);
            printf("    \"client_iova\": %s,\n",
                   (caps->cap_flags & M2A_CAP_CLIENT_IOVA) ? "true" : "false");
            printf("    \"host_import\": %s\n",
                   (caps->cap_flags & M2A_CAP_HOST_IMPORT) ? "true" : "false");
            printf("  },\n");
        }
        if (opt.run_c01) {
            printf("  \"c01\": {\n");
            printf("    \"name\": \"%s\",\n", c01_res.name ? c01_res.name : "C01");
            printf("    \"passed\": %s,\n", c01_res.passed ? "true" : "false");
            printf("    \"status\": %d,\n", (int)c01_res.status);
            printf("    \"elements\": %u,\n", c01_res.elements);
            printf("    \"int_max_abs_diff\": %" PRIu64 ",\n", c01_res.int_max_abs_diff);
            printf("    \"float_max_ulp\": %u,\n", c01_res.float_max_ulp);
            printf("    \"poison_remaining\": %u,\n", c01_res.poison_remaining);
            printf("    \"gpu_ticks\": %" PRIu64 ",\n", c01_res.gpu_ticks);
            printf("    \"gpu_time_us\": %.3f\n", c01_res.gpu_time_us);
            printf("  },\n");
        }
        if (opt.run_render_smoke) {
            printf("  \"render_smoke\": {\n");
            printf("    \"passed\": %s,\n", rs_res.passed ? "true" : "false");
            printf("    \"status\": %d,\n", (int)rs_res.status);
            printf("    \"epoch\": %" PRIu64 ",\n", rs_res.epoch);
            printf("    \"tex_heap_base\": \"0x%" PRIx64 "\",\n", rs_res.tex_heap_base);
            printf("    \"samp_heap_base\": \"0x%" PRIx64 "\",\n", rs_res.samp_heap_base);
            printf("    \"residency_count\": %u,\n", rs_res.residency_count);
            printf("    \"ubwc_enabled\": %s,\n", rs_res.ubwc_enabled ? "true" : "false");
            printf("    \"pipeline_dwords\": %u,\n", rs_res.pipeline_dwords);
            printf("    \"blit_b10_ok\": %s\n", rs_res.blit_b10_ok ? "true" : "false");
            printf("  },\n");
        }
        if (opt.run_gmem_smoke) {
            printf("  \"gmem_smoke\": {\n");
            printf("    \"passed\": %s,\n", gmem_res.passed ? "true" : "false");
            printf("    \"status\": %d,\n", (int)gmem_res.status);
            printf("    \"nbins\": %u,\n", gmem_res.nbins);
            printf("    \"gmem_used_bytes\": %u,\n", gmem_res.gmem_used_bytes);
            printf("    \"usable_gmem_bytes\": %u,\n", gmem_res.usable_gmem_bytes);
            printf("    \"memoryless_bo_bytes\": %" PRIu64 ",\n", gmem_res.memoryless_bo_bytes);
            printf("    \"clear_blits\": %u,\n", gmem_res.clear_blits);
            printf("    \"load_blits\": %u,\n", gmem_res.load_blits);
            printf("    \"store_blits\": %u,\n", gmem_res.store_blits);
            printf("    \"sysmem_fallback\": %s,\n", gmem_res.sysmem_fallback ? "true" : "false");
            printf("    \"pixel_readback_ok\": %s,\n", gmem_res.pixel_readback_ok ? "true" : "false");
            printf("    \"sample_px\": \"0x%08x\",\n", gmem_res.sample_px);
            printf("    \"gmem_4draw_ok\": %s,\n", gmem_res.gmem_4draw_ok ? "true" : "false");
            printf("    \"gmem_ladder_ok\": %s,\n", gmem_res.gmem_ladder_ok ? "true" : "false");
            printf("    \"epoch\": %" PRIu64 "\n", gmem_res.epoch);
            printf("  },\n");
        }
        if (opt.run_iosurface_rt) {
            printf("  \"iosurface_roundtrip\": {\n");
            printf("    \"passed\": %s,\n", io_res.passed ? "true" : "false");
            printf("    \"status\": %d,\n", (int)io_res.status);
            printf("    \"iova\": \"0x%" PRIx64 "\",\n", io_res.iova);
            printf("    \"alloc_size\": %" PRIu64 ",\n", io_res.alloc_size);
            printf("    \"words_verified\": %u\n", io_res.words_verified);
            printf("  },\n");
        }
        if (opt.run_compile_smoke) {
            printf("  \"compile_smoke\": {\n");
            printf("    \"passed\": %s,\n", comp_res.passed ? "true" : "false");
            printf("    \"status\": %d,\n", (int)comp_res.status);
            printf("    \"code_bytes\": %u,\n", comp_res.code_bytes);
            printf("    \"instrlen\": %u,\n", comp_res.instrlen);
            printf("    \"cache_hit\": %s,\n", comp_res.cache_hit ? "true" : "false");
            printf("    \"epoch\": %" PRIu64 "\n", comp_res.epoch);
            printf("  },\n");
        }
        printf("  \"ok\": %s\n", all_ok ? "true" : "false");
        printf("}\n");
    } else {
        printf("m2a-probe [%s]:\n", backend_name);
        if (opt.run_caps) {
            printf("  caps: chip_id=0x%08x gpu_id=%u gen=%d gmem=%u va=[0x%" PRIx64 ",+0x%" PRIx64
                   ") page=%u flags=0x%x\n",
                   chip->chip_id, chip->gpu_id, (int)chip->gen, caps->gmem_bytes,
                   caps->va_start, caps->va_size, caps->host_page_size, caps->cap_flags);
        }
        if (opt.run_c01) {
            printf("  c01: %s elements=%u int_diff=%" PRIu64 " float_ulp=%u poison=%u ticks=%" PRIu64 "\n",
                   c01_res.passed ? "PASS" : "FAIL", c01_res.elements,
                   c01_res.int_max_abs_diff, c01_res.float_max_ulp,
                   c01_res.poison_remaining, c01_res.gpu_ticks);
        }
        if (opt.run_render_smoke) {
            printf("  render_smoke: %s epoch=%" PRIu64 " tex_heap=0x%" PRIx64
                   " samp_heap=0x%" PRIx64 " pipe_dw=%u ubwc=%s b10=%s\n",
                   rs_res.passed ? "PASS" : "FAIL", rs_res.epoch,
                   rs_res.tex_heap_base, rs_res.samp_heap_base,
                   rs_res.pipeline_dwords, rs_res.ubwc_enabled ? "on" : "off",
                   rs_res.blit_b10_ok ? "PASS" : "FAIL");
        }
        if (opt.run_gmem_smoke) {
            printf("  gmem_smoke: %s nbins=%u gmem=%u/%u memless_bo=%" PRIu64
                   "B clears=%u loads=%u stores=%u fallback=%s pix=%s(0x%08x) 4draw=%s ladder=%s epoch=%" PRIu64 "\n",
                   gmem_res.passed ? "PASS" : "FAIL", gmem_res.nbins,
                   gmem_res.gmem_used_bytes, gmem_res.usable_gmem_bytes,
                   gmem_res.memoryless_bo_bytes, gmem_res.clear_blits,
                   gmem_res.load_blits, gmem_res.store_blits,
                   gmem_res.sysmem_fallback ? "yes" : "no",
                   gmem_res.pixel_readback_ok ? "PASS" : "FAIL", gmem_res.sample_px,
                   gmem_res.gmem_4draw_ok ? "PASS" : "FAIL",
                   gmem_res.gmem_ladder_ok ? "PASS" : "FAIL", gmem_res.epoch);
        }
        if (opt.run_iosurface_rt) {
            printf("  iosurface_roundtrip: %s iova=0x%" PRIx64 " bytes=%" PRIu64 " words=%u\n",
                   io_res.passed ? "PASS" : "FAIL", io_res.iova,
                   io_res.alloc_size, io_res.words_verified);
        }
        if (opt.run_compile_smoke) {
            printf("  compile_smoke: %s code_bytes=%u instrlen=%u cache_hit=%s epoch=%" PRIu64 "\n",
                   comp_res.passed ? "PASS" : "FAIL", comp_res.code_bytes,
                   comp_res.instrlen, comp_res.cache_hit ? "yes" : "no", comp_res.epoch);
        }
        if (opt.run_plugin_smoke) {
            printf("  plugin_smoke: %s\n", plugin_msg);
        }
    }

    m2a_device_destroy(dev);
    if (opt.use_fake) {
#ifdef M2A_HAS_FAKE_TRANSPORT
        m2a_fake_a750_destroy(tr_ctx);
#endif
    } else {
        m2a_ios_adreno_destroy(tr_ctx);
    }
    return all_ok ? 0 : 2;
}
