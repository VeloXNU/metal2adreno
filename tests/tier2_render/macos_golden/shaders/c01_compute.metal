#include <metal_stdlib>
using namespace metal;

struct C01Input {
    uint u_in;
    float f_in;
};

struct C01Output {
    uint u_out;
    float f_out;
};

struct C01Params {
    uint u_mul;
    uint u_add;
    float f_scale;
    float f_bias;
};

kernel void c01_compute(device const C01Input *src [[buffer(0)]],
                        device C01Output *dst [[buffer(1)]],
                        constant C01Params &params [[buffer(2)]],
                        uint gid [[thread_position_in_grid]]) {
    C01Input inp = src[gid];
    C01Output outp;
    outp.u_out = (inp.u_in * params.u_mul) ^ (params.u_add + gid);
    outp.f_out = fma(inp.f_in, params.f_scale, params.f_bias);
    dst[gid] = outp;
}
