#version 460
#extension GL_EXT_ray_tracing : require
// SPDX-License-Identifier: GPL-3.0-only

layout(location = 0) rayPayloadInEXT vec4 payload;
hitAttributeEXT vec2 attribs;

void main() {
    vec3 bary = vec3(1.0 - attribs.x - attribs.y, attribs.x, attribs.y);
    payload = vec4(bary, 1.0);
}
