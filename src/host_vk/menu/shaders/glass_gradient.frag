#version 450
#extension GL_GOOGLE_include_directive : require
#include "glass_common.glsl"
layout(set = 1, binding = 0, std140) uniform GradientData {
    int g_func;        // 0 linear, 1 radial, 2 conic, 3..5 the repeating forms
    int g_num_stops;
    vec2 g_p;
    vec2 g_v;
    vec2 g_pad2;
    vec4 g_stop_colors[16];
    vec4 g_stop_positions[4];
};
layout(location = 0) in vec4 v_colour;
layout(location = 1) in vec2 v_uv;
layout(location = 0) out vec4 o_colour;
float StopPosition(int i) { return g_stop_positions[i >> 2][i & 3]; }
void main()
{
    float t = 0.0;
    if (g_func == 0 || g_func == 3) {
        vec2 V = v_uv - g_p;
        t = dot(g_v, V) / dot(g_v, g_v);
    } else if (g_func == 1 || g_func == 4) {
        vec2 V = v_uv - g_p;
        t = length(g_v * V);
    } else {
        vec2 d = v_uv - g_p;
        vec2 V = vec2(g_v.x * d.x + g_v.y * d.y, -g_v.y * d.x + g_v.x * d.y);
        t = 0.5 + atan(-V.x, V.y) / (2.0 * 3.14159265);
    }
    if (g_func >= 3) {
        float t0 = StopPosition(0);
        float t1 = StopPosition(g_num_stops - 1);
        float span = max(t1 - t0, 1e-6);
        t = t0 + (t - t0) - span * floor((t - t0) / span);
    }
    vec4 colour = g_stop_colors[0];
    for (int i = 1; i < g_num_stops; i++)
        colour = mix(colour, g_stop_colors[i], smoothstep(StopPosition(i - 1), StopPosition(i), t));
    o_colour = ToScreen(Tint(v_colour * colour));
}
