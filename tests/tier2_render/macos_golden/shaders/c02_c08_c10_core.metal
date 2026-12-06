#include <metal_stdlib>
using namespace metal;

struct VtxPosA {
    float4 pos [[attribute(0)]];
    float4 a   [[attribute(1)]];
};

struct VtxPosAB {
    float4 pos [[attribute(0)]];
    float4 a   [[attribute(1)]];
    float4 b   [[attribute(2)]];
};

struct VtxUI {
    float4 pos [[attribute(0)]];
    float4 a   [[attribute(1)]];
    float4 b   [[attribute(2)]];
    float4 c   [[attribute(3)]];
};

struct VaryPosA {
    float4 pos [[position]];
    float4 a;
};

struct VaryUI {
    float4 pos [[position]];
    float4 a;
    float4 b;
    float4 c;
};

struct MRT2Out {
    float4 rt0 [[color(0)]];
    float4 rt1 [[color(1)]];
};

// C02, C04, C05, C06: position + interpolated RGBA color
vertex VaryPosA vs_pos_col(VtxPosA in [[stage_in]]) {
    VaryPosA out;
    out.pos = in.pos;
    out.a = in.a;
    return out;
}

fragment float4 fs_col(VaryPosA in [[stage_in]]) {
    return in.a;
}

// C03, C08: position + uv / explicit lod
vertex VaryPosA vs_pos_uv(VtxPosA in [[stage_in]]) {
    VaryPosA out;
    out.pos = in.pos;
    out.a = in.a;
    return out;
}

fragment float4 fs_tex(VaryPosA in [[stage_in]],
                       texture2d<float> tex [[texture(0)]],
                       sampler smp [[sampler(0)]]) {
    return tex.sample(smp, in.a.xy);
}

fragment float4 fs_tex_lod(VaryPosA in [[stage_in]],
                           texture2d<float> tex [[texture(0)]],
                           sampler smp [[sampler(0)]]) {
    return tex.sample(smp, in.a.xy, level(in.a.z));
}

// C06: 2-MRT fragment shader
fragment MRT2Out fs_mrt2(VaryPosA in [[stage_in]]) {
    MRT2Out out;
    out.rt0 = in.a;
    out.rt1 = float4(1.0f - in.a.x, in.a.z, in.a.y, in.a.w);
    return out;
}

// C07: instanced vertex shader (per-vertex pos + per-instance offset & color)
vertex VaryPosA vs_instanced(VtxPosAB in [[stage_in]]) {
    VaryPosA out;
    out.pos = float4(in.pos.xy + in.a.xy, in.pos.z, in.pos.w);
    out.a = in.b;
    return out;
}

// C10: UI rounded-rect SDF shader
vertex VaryUI vs_ui_quad(VtxUI in [[stage_in]]) {
    VaryUI out;
    out.pos = in.pos;
    out.a = in.a;
    out.b = in.b;
    out.c = in.c;
    return out;
}

fragment float4 fs_sdf_rounded_rect(VaryUI in [[stage_in]]) {
    float2 half_size = in.b.xy;
    float rad = in.b.z;
    float aa_w = in.b.w;
    float2 p = (in.a.xy - 0.5f) * 2.0f * half_size;
    float2 q = abs(p) - (half_size - rad);
    float sdf = length(max(q, 0.0f)) + min(max(q.x, q.y), 0.0f) - rad;
    float cov = clamp(0.5f - sdf / aa_w, 0.0f, 1.0f);
    float alpha = in.c.w * cov;
    return float4(in.c.rgb * alpha, alpha);
}
