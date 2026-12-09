#version 460
#extension GL_EXT_mesh_shader : require
// SPDX-License-Identifier: GPL-3.0-only
layout(location = 0) in vec4 v_color;
layout(location = 1) perprimitiveEXT in vec4 p_tint;
layout(location = 0) out vec4 out_color;

void main() {
    out_color = vec4(v_color.rgb * 0.5 + p_tint.rgb * 0.5, 1.0);
}
