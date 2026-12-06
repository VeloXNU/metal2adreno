#include <metal_stdlib>
using namespace metal;

struct FullscreenOut {
    float4 pos [[position]];
    float2 uv;
};

struct BlurParams {
    float2 texel_step;
};

vertex FullscreenOut vs_fullscreen_tri(uint vid [[vertex_id]]) {
    FullscreenOut out;
    float2 p = float2((vid == 1u) ? 3.0f : -1.0f,
                      (vid == 2u) ? 3.0f : -1.0f);
    out.pos = float4(p, 0.0f, 1.0f);
    out.uv = float2((p.x + 1.0f) * 0.5f, 1.0f - (p.y + 1.0f) * 0.5f);
    return out;
}

fragment float4 fs_separable_blur9(FullscreenOut in [[stage_in]],
                                   texture2d<float> src [[texture(0)]],
                                   sampler smp [[sampler(0)]],
                                   constant BlurParams &params [[buffer(0)]]) {
    constexpr float weights[5] = {
        0.22702703f, 0.19459459f, 0.12162162f, 0.05405405f, 0.01621622f
    };
    float4 acc = src.sample(smp, in.uv) * weights[0];
    for (int i = 1; i < 5; i++) {
        float2 off = params.texel_step * float(i);
        acc += src.sample(smp, in.uv + off) * weights[i];
        acc += src.sample(smp, in.uv - off) * weights[i];
    }
    return acc;
}
