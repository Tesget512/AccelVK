#version 460
#extension GL_ARB_fragment_shader_interlock : require
// SPDX-License-Identifier: GPL-3.0-only
layout(pixel_interlock_ordered) in;

layout(std430, set = 0, binding = 0) coherent buffer AccumBuf {
    uint data[4096];
} accum;

layout(push_constant) uniform PC {
    uint draw_id;
} pc;

layout(location = 0) out vec4 out_color;

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    uint idx = uint(p.y * 64 + p.x);
    beginInvocationInterlockARB();
    uint v = accum.data[idx];
    accum.data[idx] = v * 3u + pc.draw_id;
    endInvocationInterlockARB();
    out_color = vec4(0.0, 0.5, 1.0, 1.0);
}
