#version 450
#extension GL_GOOGLE_include_directive : require
#include "glass_post.glsl"
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_colour;
void main()
{
    vec2 d = p_texel * p_step;
    vec3 c = textureLod(g_texture, v_uv, 0.0).rgb * 0.2270270270;
    c += (textureLod(g_texture, v_uv + d * 1.3846153846, 0.0).rgb + textureLod(g_texture, v_uv - d * 1.3846153846, 0.0).rgb) * 0.3162162162;
    c += (textureLod(g_texture, v_uv + d * 3.2307692308, 0.0).rgb + textureLod(g_texture, v_uv - d * 3.2307692308, 0.0).rgb) * 0.0702702703;
    o_colour = vec4(c, 1.0);
}
