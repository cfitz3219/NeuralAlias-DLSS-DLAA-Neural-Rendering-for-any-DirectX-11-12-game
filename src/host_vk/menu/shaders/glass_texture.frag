#version 450
#extension GL_GOOGLE_include_directive : require
#include "glass_common.glsl"
layout(set = 0, binding = 0) uniform sampler2D g_texture;
layout(location = 0) in vec4 v_colour;
layout(location = 1) in vec2 v_uv;
layout(location = 0) out vec4 o_colour;
void main() { o_colour = ToScreen(Tint(v_colour * texture(g_texture, v_uv))); }
