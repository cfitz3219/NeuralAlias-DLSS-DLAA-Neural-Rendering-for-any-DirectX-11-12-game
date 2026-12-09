#version 450
layout(push_constant) uniform Draw { mat4 g_transform; vec2 g_translate; vec2 g_pad; vec4 g_tint; };
layout(location = 0) in vec2 in_position;
layout(location = 1) in vec4 in_colour;
layout(location = 2) in vec2 in_uv;
layout(location = 0) out vec4 v_colour;
layout(location = 1) out vec2 v_uv;
void main()
{
    gl_Position = g_transform * vec4(in_position + g_translate, 0.0, 1.0);
    gl_Position.z = 0.5 * gl_Position.w; // elements tipped in 3D must not be cut by the depth range
    v_colour = in_colour;
    v_uv = in_uv;
}
