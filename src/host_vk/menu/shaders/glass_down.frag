#version 450
#extension GL_GOOGLE_include_directive : require
#include "glass_post.glsl"
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_colour;
void main()
{
    vec2 o = p_texel * p_step;
    vec4 c = textureLod(g_texture, v_uv + vec2(-o.x, -o.y), 0.0) + textureLod(g_texture, v_uv + vec2(o.x, -o.y), 0.0) +
             textureLod(g_texture, v_uv + vec2(-o.x, o.y), 0.0) + textureLod(g_texture, v_uv + vec2(o.x, o.y), 0.0);
    o_colour = vec4(c.rgb * 0.25, 1.0);
}
