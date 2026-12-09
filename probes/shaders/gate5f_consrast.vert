#version 460
// SPDX-License-Identifier: GPL-3.0-only
layout(push_constant) uniform PC {
    uint mode; // 0 = sub-pixel triangle in pixel (32,32), 1 = partial-edge quad [16.25, 20.75]
} pc;

void main() {
    vec2 px;
    if (pc.mode == 0u) {
        const vec2 tri[3] = vec2[3](
            vec2(32.05, 32.05),
            vec2(32.35, 32.05),
            vec2(32.05, 32.35)
        );
        px = tri[gl_VertexIndex];
    } else {
        /* Single large triangle with partial left/top edges at x=10.25, y=10.25:
         * interior pixel (14,14) is fully covered, edge pixel (10,14) is partial. */
        const vec2 big_tri[3] = vec2[3](
            vec2(10.25, 10.25),
            vec2(30.75, 10.25),
            vec2(10.25, 30.75)
        );
        px = big_tri[gl_VertexIndex];
    }
    vec2 ndc = (px / 64.0) * 2.0 - 1.0;
    gl_Position = vec4(ndc, 0.5, 1.0);
}
