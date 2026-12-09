#version 460
#extension GL_EXT_fragment_shading_rate : require
// SPDX-License-Identifier: GPL-3.0-only
layout(std430, set = 0, binding = 0) buffer CounterBuf {
    uint invocations;
    uint rate_sum;
} counter;

layout(location = 0) out vec4 out_color;

void main() {
    atomicAdd(counter.invocations, 1u);
    atomicAdd(counter.rate_sum, uint(gl_ShadingRateEXT));
    float r = (gl_ShadingRateEXT == 0) ? 0.25 : 1.0;
    out_color = vec4(r, 0.5, 0.25, 1.0);
}
