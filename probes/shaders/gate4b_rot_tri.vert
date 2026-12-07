#version 460
// SPDX-License-Identifier: GPL-3.0-only

layout(push_constant) uniform PushConsts {
    float angle;
    float aspect;
} pc;

layout(location = 0) out vec3 v_color;

const vec2 kPositions[3] = vec2[3](
    vec2( 0.0, -0.72),
    vec2( 0.68,  0.52),
    vec2(-0.68,  0.52)
);

const vec3 kColors[3] = vec3[3](
    vec3(1.0, 0.15, 0.15),
    vec3(0.15, 1.0, 0.25),
    vec3(0.20, 0.45, 1.0)
);

void main() {
    vec2 p = kPositions[gl_VertexIndex];
    float c = cos(pc.angle);
    float s = sin(pc.angle);
    vec2 r = vec2(p.x * c - p.y * s, p.x * s + p.y * c);
    r.x /= pc.aspect;
    gl_Position = vec4(r, 0.5, 1.0);
    v_color = kColors[gl_VertexIndex];
}
