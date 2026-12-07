#version 460
// SPDX-License-Identifier: GPL-3.0-only

layout(location = 0) out vec3 v_color;

const vec2 kPositions[3] = vec2[3](
    vec2( 0.0, -0.75),
    vec2( 0.75,  0.65),
    vec2(-0.75,  0.65)
);

const vec3 kColors[3] = vec3[3](
    vec3(1.0, 0.0, 0.0),
    vec3(0.0, 1.0, 0.0),
    vec3(0.0, 0.0, 1.0)
);

void main() {
    gl_Position = vec4(kPositions[gl_VertexIndex], 0.5, 1.0);
    v_color = kColors[gl_VertexIndex];
}
