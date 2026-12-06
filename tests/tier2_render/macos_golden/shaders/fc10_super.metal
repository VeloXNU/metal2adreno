#include <metal_stdlib>
using namespace metal;

constant bool  fc_b0 [[function_constant(0)]];
constant bool  fc_b1 [[function_constant(1)]];
constant bool  fc_b2 [[function_constant(2)]];
constant bool  fc_b3 [[function_constant(3)]];
constant uint  fc_u0 [[function_constant(4)]];
constant uint  fc_u1 [[function_constant(5)]];
constant uint  fc_u2 [[function_constant(6)]];
constant float fc_f0 [[function_constant(7)]];
constant float fc_f1 [[function_constant(8)]];
constant float fc_f2 [[function_constant(9)]];

struct FC10Input {
    uint  u_val;
    float f_val;
};

struct FC10Output {
    uint  u_out;
    float f_out;
};

kernel void fc10_compute(device const FC10Input *src [[buffer(0)]],
                         device FC10Output *dst [[buffer(1)]],
                         uint gid [[thread_position_in_grid]]) {
    FC10Input inp = src[gid];
    uint u = inp.u_val ^ fc_u2;
    float f = inp.f_val;

    uint iters = clamp(fc_u1, 1u, 4u);
    for (uint i = 0u; i < iters; i++) {
        if (fc_b0) {
            u = (u * 1664525u + 1013904223u) ^ (gid + i);
        } else {
            u = ((u * 0x45d9f3bu) ^ (u >> 16u)) + (fc_u0 ^ i);
        }
    }

    if (fc_b1) {
        u ^= (fc_u0 * 0x9e3779b1u) ^ (gid * 0x85ebca6bu);
    } else {
        u += (fc_u0 + gid) * 17u;
    }

    uint mode = fc_u0 & 3u;
    float scale = max(abs(fc_f0), 0.125f);
    float bias = fc_f1;
    float weight = clamp(fc_f2, 0.0f, 1.0f);

    if (fc_b2) {
        f = fma(f, scale, bias);
    } else {
        f = fma(f, -scale * 0.5f, bias * 0.75f);
    }

    if (is_function_constant_defined(fc_b3) && fc_b3) {
        float t = sin(f * 0.25f) * weight + cos(f * 0.125f) * (1.0f - weight);
        f = mix(f, t * 4.0f, 0.5f);
    }

    if (mode == 0u) {
        f = f + float(u & 0xffu) * 0.015625f;
    } else if (mode == 1u) {
        f = f - float((u >> 8u) & 0xffu) * 0.015625f;
    } else if (mode == 2u) {
        f = fma(f, 1.25f, float(u & 0xfu) * 0.125f);
    } else {
        f = clamp(f, -32.0f, 32.0f);
    }

    dst[gid] = FC10Output{u, f};
}

struct FC10Vary {
    float4 pos [[position]];
    float2 uv;
};

vertex FC10Vary vs_fc10_quad(uint vid [[vertex_id]]) {
    FC10Vary out;
    float2 p = float2((vid == 1u) ? 3.0f : -1.0f,
                      (vid == 2u) ? 3.0f : -1.0f);
    out.pos = float4(p, 0.0f, 1.0f);
    out.uv = float2((p.x + 1.0f) * 0.5f, 1.0f - (p.y + 1.0f) * 0.5f);
    return out;
}

fragment float4 fs_fc10_frag(FC10Vary in [[stage_in]]) {
    float2 uv = in.uv;
    if (fc_b0) {
        uv = float2(1.0f - uv.x, uv.y);
    }
    float scale = max(abs(fc_f0), 0.25f);
    float bias = fc_f1 * 0.1f;
    float3 col = float3(uv.x, uv.y, clamp(fc_f2, 0.0f, 1.0f));
    if (fc_b2) {
        col = clamp(col * scale + bias, 0.0f, 1.0f);
    }
    if (is_function_constant_defined(fc_b3) && fc_b3) {
        col = mix(col, 1.0f - col, 0.25f);
    }
    if (fc_b1) {
        col.b = float((fc_u0 + fc_u2) & 0xffu) / 255.0f;
    }
    return float4(col, 1.0f);
}
