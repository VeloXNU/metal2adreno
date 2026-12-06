#include <metal_stdlib>
using namespace metal;

struct C12Vtx {
    float4 pos [[attribute(0)]];
    float4 uv  [[attribute(1)]];
};

struct C12Vary {
    float4 pos [[position]];
    float2 uv;
};

struct BindlessArgs {
    texture2d<float> tex0 [[id(0)]];
    texture2d<float> tex1 [[id(1)]];
    sampler          smp  [[id(2)]];
    constant float4 *tint [[id(3)]];
};

vertex C12Vary vs_c12(C12Vtx in [[stage_in]]) {
    C12Vary out;
    out.pos = in.pos;
    out.uv = in.uv.xy;
    return out;
}

fragment float4 fs_c12_bindless(C12Vary in [[stage_in]],
                                constant BindlessArgs &args [[buffer(0)]]) {
    float4 a = args.tex0.sample(args.smp, in.uv);
    float4 b = args.tex1.sample(args.smp, in.uv * 2.0f);
    float4 tint = *(args.tint);
    return mix(a, b, 0.4f) * tint;
}

fragment float4 fs_c12_fbfetch(C12Vary in [[stage_in]],
                               float4 fb_color [[color(0)]]) {
    float2 centered = in.uv - float2(0.5f);
    float r = length(centered);
    float mask = smoothstep(0.45f, 0.20f, r);
    float3 inverted = float3(1.0f) - fb_color.rgb;
    float3 blended = mix(fb_color.rgb, inverted * 0.85f + float3(0.05f, 0.15f, 0.10f), mask * 0.75f);
    return float4(blended, 1.0f);
}
