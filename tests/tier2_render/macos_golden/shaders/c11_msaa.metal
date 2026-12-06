#include <metal_stdlib>
using namespace metal;

struct MSAAVtx {
    float4 pos [[attribute(0)]];
    float4 col [[attribute(1)]];
};

struct MSAAVary {
    float4 pos [[position]];
    float4 col;
};

vertex MSAAVary vs_msaa(MSAAVtx in [[stage_in]]) {
    MSAAVary out;
    out.pos = in.pos;
    out.col = in.col;
    return out;
}

fragment float4 fs_msaa(MSAAVary in [[stage_in]]) {
    return in.col;
}

struct ResolveOut {
    float4 pos [[position]];
};

vertex ResolveOut vs_msaa_resolve(uint vid [[vertex_id]]) {
    ResolveOut out;
    float2 p = float2((vid == 1u) ? 3.0f : -1.0f,
                      (vid == 2u) ? 3.0f : -1.0f);
    out.pos = float4(p, 0.0f, 1.0f);
    return out;
}

fragment float4 fs_msaa_resolve(ResolveOut in [[stage_in]],
                                texture2d_ms<float> ms_tex [[texture(0)]]) {
    uint2 coord = uint2(in.pos.xy);
    float4 sum = float4(0.0f);
    for (uint s = 0u; s < 4u; s++) {
        sum += ms_tex.read(coord, s);
    }
    return sum * 0.25f;
}
