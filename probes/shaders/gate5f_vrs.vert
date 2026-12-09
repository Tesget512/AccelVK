#version 460
#extension GL_EXT_fragment_shading_rate : require
// SPDX-License-Identifier: GPL-3.0-only
layout(push_constant) uniform PC {
    uint prim_rate;
} pc;

void main() {
    /* Single fullscreen overscan triangle (avoids two-triangle diagonal seam in 2x2 VRS). */
    const vec2 pos[3] = vec2[3](
        vec2(-1.0, -1.0),
        vec2( 3.0, -1.0),
        vec2(-1.0,  3.0)
    );
    gl_Position = vec4(pos[gl_VertexIndex], 0.5, 1.0);
    gl_PrimitiveShadingRateEXT = int(pc.prim_rate);
}
