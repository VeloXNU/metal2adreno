#include <metal_stdlib>
using namespace metal;

static inline float4 p2_tri_pos(uint vid) {
    float2 p = float2((vid == 1u) ? 3.0f : -1.0f, (vid == 2u) ? 3.0f : -1.0f);
    return float4(p, 0.0f, 1.0f);
}
static inline float2 p2_tri_uv(uint vid) {
    float2 p = float2((vid == 1u) ? 3.0f : -1.0f, (vid == 2u) ? 3.0f : -1.0f);
    return float2((p.x + 1.0f) * 0.5f, 1.0f - (p.y + 1.0f) * 0.5f);
}

struct P2Out_00 {
    float4 pos [[position]];
    float4 texmat0;
    float2 axis;
    float2 texcoord0;
};

vertex P2Out_00 vs_p2_00(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_00 o;
    o.pos = p2_tri_pos(vid);
    o.texmat0 = float4(0.25f + 0.5f * uv.x, 0.25f + 0.5f * uv.y, 0.60f, 0.90f);
    o.axis = float2(uv.x, uv.y);
    o.texcoord0 = float2(uv.x, uv.y);
    return o;
}

struct P2Out_01 {
    float4 pos [[position]];
    float4 color;
    float2 texcoord0_0;
};

vertex P2Out_01 vs_p2_01(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_01 o;
    o.pos = p2_tri_pos(vid);
    o.color = float4(0.25f + 0.5f * uv.x, 0.25f + 0.5f * uv.y, 0.60f, 0.90f);
    o.texcoord0_0 = float2(uv.x, uv.y);
    return o;
}

struct P2Out_02 {
    float4 pos [[position]];
    float2 texcoord0;
};

vertex P2Out_02 vs_p2_02(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_02 o;
    o.pos = p2_tri_pos(vid);
    o.texcoord0 = float2(uv.x, uv.y);
    return o;
}

struct P2Out_03 {
    float4 pos [[position]];
    float2 texcoord0;
    float2 texcoord1;
};

vertex P2Out_03 vs_p2_03(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_03 o;
    o.pos = p2_tri_pos(vid);
    o.texcoord0 = float2(uv.x, uv.y);
    o.texcoord1 = float2(uv.x, uv.y);
    return o;
}

struct P2Out_04 {
    float4 pos [[position]];
    float2 sdf_uv;
    float2 src_uv;
};

vertex P2Out_04 vs_p2_04(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_04 o;
    o.pos = p2_tri_pos(vid);
    o.sdf_uv = float2(uv.x, uv.y);
    o.src_uv = float2(uv.x, uv.y);
    return o;
}

struct P2Out_05 {
    float4 pos [[position]];
    float2 uv;
    float offset;
    float bpr;
    float x_max;
    float y_max;
};

vertex P2Out_05 vs_p2_05(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_05 o;
    o.pos = p2_tri_pos(vid);
    o.uv = float2(uv.x, uv.y);
    o.offset = float(0.0f);
    o.bpr = float(64.0f);
    o.x_max = float(63.0f);
    o.y_max = float(63.0f);
    return o;
}

struct P2Out_06 {
    float4 pos [[position]];
};

vertex P2Out_06 vs_p2_06(uint vid [[vertex_id]]) {
    P2Out_06 o;
    o.pos = p2_tri_pos(vid);
    return o;
}

struct P2Out_07 {
    float4 pos [[position]];
    float4 color;
    float dist_CD;
    float dist_FE;
    float dist_EC;
    float dist_FD;
};

vertex P2Out_07 vs_p2_07(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_07 o;
    o.pos = p2_tri_pos(vid);
    o.color = float4(0.25f + 0.5f * uv.x, 0.25f + 0.5f * uv.y, 0.60f, 0.90f);
    o.dist_CD = float(0.5f);
    o.dist_FE = float(0.5f);
    o.dist_EC = float(0.5f);
    o.dist_FD = float(0.5f);
    return o;
}

struct P2Out_08 {
    float4 pos [[position]];
    float4 color;
    float2 texcoord;
    float line_width_ratio;
    float2 plane_clip;
    float sign_select;
};

vertex P2Out_08 vs_p2_08(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_08 o;
    o.pos = p2_tri_pos(vid);
    o.color = float4(0.25f + 0.5f * uv.x, 0.25f + 0.5f * uv.y, 0.60f, 0.90f);
    o.texcoord = float2(uv.x, uv.y);
    o.line_width_ratio = float(0.5f);
    o.plane_clip = float2(uv.x, uv.y);
    o.sign_select = float(0.5f);
    return o;
}

struct P2Out_09 {
    float4 pos [[position]];
    float2 st;
    float4 distances;
};

vertex P2Out_09 vs_p2_09(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_09 o;
    o.pos = p2_tri_pos(vid);
    o.st = float2(uv.x, uv.y);
    o.distances = float4(0.25f + 0.5f * uv.x, 0.25f + 0.5f * uv.y, 0.60f, 0.90f);
    return o;
}

struct P2Out_10 {
    float4 pos [[position]];
    half4 color;
    float2 texcoord0_0;
};

vertex P2Out_10 vs_p2_10(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_10 o;
    o.pos = p2_tri_pos(vid);
    o.color = half4(0.25f + 0.5f * uv.x, 0.25f + 0.5f * uv.y, 0.60f, 0.90f);
    o.texcoord0_0 = float2(uv.x, uv.y);
    return o;
}

struct P2Out_11 {
    float4 pos [[position]];
    half4 color;
    float dist_CD;
    float dist_FE;
    float dist_EC;
    float dist_FD;
};

vertex P2Out_11 vs_p2_11(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_11 o;
    o.pos = p2_tri_pos(vid);
    o.color = half4(0.25f + 0.5f * uv.x, 0.25f + 0.5f * uv.y, 0.60f, 0.90f);
    o.dist_CD = float(0.5f);
    o.dist_FE = float(0.5f);
    o.dist_EC = float(0.5f);
    o.dist_FD = float(0.5f);
    return o;
}

struct P2Out_12 {
    float4 pos [[position]];
    half4 color;
    float2 texcoord;
    float line_width_ratio;
    float2 plane_clip;
    float sign_select;
};

vertex P2Out_12 vs_p2_12(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_12 o;
    o.pos = p2_tri_pos(vid);
    o.color = half4(0.25f + 0.5f * uv.x, 0.25f + 0.5f * uv.y, 0.60f, 0.90f);
    o.texcoord = float2(uv.x, uv.y);
    o.line_width_ratio = float(0.5f);
    o.plane_clip = float2(uv.x, uv.y);
    o.sign_select = float(0.5f);
    return o;
}

struct P2Out_13 {
    float4 pos [[position]];
    float2 gradient_coord [[center_no_perspective]];
};

vertex P2Out_13 vs_p2_13(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_13 o;
    o.pos = p2_tri_pos(vid);
    o.gradient_coord = float2(uv.x, uv.y);
    return o;
}

struct P2Out_14 {
    float4 pos [[position]];
    float2 mesh_uv [[center_no_perspective]];
    float mesh_index [[center_no_perspective]];
};

vertex P2Out_14 vs_p2_14(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_14 o;
    o.pos = p2_tri_pos(vid);
    o.mesh_uv = float2(uv.x, uv.y);
    o.mesh_index = float(0.5f);
    return o;
}

struct P2Out_15 {
    float4 pos [[position]];
    float2 image_coord [[center_no_perspective]];
};

vertex P2Out_15 vs_p2_15(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_15 o;
    o.pos = p2_tri_pos(vid);
    o.image_coord = float2(uv.x, uv.y);
    return o;
}

struct P2Out_16 {
    float4 pos [[position]];
    float2 path_y [[center_no_perspective]];
    float path_slope [[center_no_perspective]];
    float path_intercept [[center_no_perspective]];
    half path_value [[center_no_perspective]];
};

vertex P2Out_16 vs_p2_16(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_16 o;
    o.pos = p2_tri_pos(vid);
    o.path_y = float2(uv.x, uv.y);
    o.path_slope = float(0.5f);
    o.path_intercept = float(0.5f);
    o.path_value = half(0.5f);
    return o;
}

struct P2Out_17 {
    float4 pos [[position]];
    float2 path_p [[center_no_perspective]];
    float2 path_p1p2 [[center_no_perspective]];
    float path_denom [[center_no_perspective]];
};

vertex P2Out_17 vs_p2_17(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_17 o;
    o.pos = p2_tri_pos(vid);
    o.path_p = float2(uv.x, uv.y);
    o.path_p1p2 = float2(uv.x, uv.y);
    o.path_denom = float(0.5f);
    return o;
}

struct P2Out_18 {
    float4 pos [[position]];
    float2 primitive_position [[center_no_perspective]];
};

vertex P2Out_18 vs_p2_18(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_18 o;
    o.pos = p2_tri_pos(vid);
    o.primitive_position = float2(uv.x, uv.y);
    return o;
}

struct P2Out_19 {
    float4 pos [[position]];
    float2 primitive_position [[center_no_perspective]];
    float2 gradient_coord [[center_no_perspective]];
};

vertex P2Out_19 vs_p2_19(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_19 o;
    o.pos = p2_tri_pos(vid);
    o.primitive_position = float2(uv.x, uv.y);
    o.gradient_coord = float2(uv.x, uv.y);
    return o;
}

struct P2Out_20 {
    float4 pos [[position]];
    float2 primitive_position [[center_no_perspective]];
    float2 image_coord [[center_no_perspective]];
};

vertex P2Out_20 vs_p2_20(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_20 o;
    o.pos = p2_tri_pos(vid);
    o.primitive_position = float2(uv.x, uv.y);
    o.image_coord = float2(uv.x, uv.y);
    return o;
}

struct P2Out_21 {
    float4 pos [[position]];
    float2 stroke_position [[center_no_perspective]];
    float2 stroke_radius [[center_no_perspective]];
    float stroke_length [[center_no_perspective]];
    half2 stroke_caps [[center_no_perspective]];
};

vertex P2Out_21 vs_p2_21(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_21 o;
    o.pos = p2_tri_pos(vid);
    o.stroke_position = float2(uv.x, uv.y);
    o.stroke_radius = float2(uv.x, uv.y);
    o.stroke_length = float(0.5f);
    o.stroke_caps = half2(uv.x, uv.y);
    return o;
}

struct P2Out_22 {
    float4 pos [[position]];
    float4 stroke_line0 [[center_no_perspective]];
    float4 stroke_line1 [[center_no_perspective]];
    float4 stroke_line2 [[center_no_perspective]];
    float2 stroke_position [[center_no_perspective]];
    half stroke_alpha [[center_no_perspective]];
    half stroke_join [[center_no_perspective]];
};

vertex P2Out_22 vs_p2_22(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_22 o;
    o.pos = p2_tri_pos(vid);
    o.stroke_line0 = float4(0.25f + 0.5f * uv.x, 0.25f + 0.5f * uv.y, 0.60f, 0.90f);
    o.stroke_line1 = float4(0.25f + 0.5f * uv.x, 0.25f + 0.5f * uv.y, 0.60f, 0.90f);
    o.stroke_line2 = float4(0.25f + 0.5f * uv.x, 0.25f + 0.5f * uv.y, 0.60f, 0.90f);
    o.stroke_position = float2(uv.x, uv.y);
    o.stroke_alpha = half(0.5f);
    o.stroke_join = half(0.5f);
    return o;
}

struct P2Out_23 {
    float4 pos [[position]];
    float2 stroke_position [[center_no_perspective]];
};

vertex P2Out_23 vs_p2_23(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_23 o;
    o.pos = p2_tri_pos(vid);
    o.stroke_position = float2(uv.x, uv.y);
    return o;
}

struct P2Out_24 {
    float4 pos [[position]];
    float mask_offset [[center_no_perspective]];
    float mask_size [[center_no_perspective]];
    float mask_position [[center_no_perspective]];
};

vertex P2Out_24 vs_p2_24(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_24 o;
    o.pos = p2_tri_pos(vid);
    o.mask_offset = float(0.0f);
    o.mask_size = float(32.0f);
    o.mask_position = float(uv.x * 16.0f);
    return o;
}

struct P2Out_25 {
    float4 pos [[position]];
    float mask_offset [[center_no_perspective]];
    float mask_size [[center_no_perspective]];
    float mask_position [[center_no_perspective]];
    float2 gradient_coord [[center_no_perspective]];
};

vertex P2Out_25 vs_p2_25(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_25 o;
    o.pos = p2_tri_pos(vid);
    o.mask_offset = float(0.0f);
    o.mask_size = float(32.0f);
    o.mask_position = float(uv.x * 16.0f);
    o.gradient_coord = float2(uv.x, uv.y);
    return o;
}

struct P2Out_26 {
    float4 pos [[position]];
    float mask_offset [[center_no_perspective]];
    float mask_size [[center_no_perspective]];
    float mask_position [[center_no_perspective]];
    float2 image_coord [[center_no_perspective]];
};

vertex P2Out_26 vs_p2_26(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_26 o;
    o.pos = p2_tri_pos(vid);
    o.mask_offset = float(0.0f);
    o.mask_size = float(32.0f);
    o.mask_position = float(uv.x * 16.0f);
    o.image_coord = float2(uv.x, uv.y);
    return o;
}

struct P2Out_27 {
    float4 pos [[position]];
    float4 fill [[center_no_perspective]];
    float2 shape [[center_no_perspective]];
    float4 arg0 [[center_no_perspective]];
    float4 arg1 [[center_no_perspective]];
    half2 arg2 [[center_no_perspective]];
};

vertex P2Out_27 vs_p2_27(uint vid [[vertex_id]]) {
    float2 uv = p2_tri_uv(vid);
    P2Out_27 o;
    o.pos = p2_tri_pos(vid);
    o.fill = float4(0.25f + 0.5f * uv.x, 0.25f + 0.5f * uv.y, 0.60f, 0.90f);
    o.shape = float2(uv.x, uv.y);
    o.arg0 = float4(0.25f + 0.5f * uv.x, 0.25f + 0.5f * uv.y, 0.60f, 0.90f);
    o.arg1 = float4(0.25f + 0.5f * uv.x, 0.25f + 0.5f * uv.y, 0.60f, 0.90f);
    o.arg2 = half2(uv.x, uv.y);
    return o;
}

