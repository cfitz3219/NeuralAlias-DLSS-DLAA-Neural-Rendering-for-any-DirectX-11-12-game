#version 450
#extension GL_GOOGLE_include_directive : require
#include "glass_common.glsl"
#include "glass_post.glsl"
layout(location = 0) in vec4 v_colour;
layout(location = 1) in vec2 v_uv;
layout(location = 0) out vec4 o_colour;
void main()
{
    vec3 c = FromScreen(textureLod(g_texture, gl_FragCoord.xy * p_texel, 0.0).rgb);
    o_colour = ToScreen(vec4(c, 1.0) * v_colour);
}
