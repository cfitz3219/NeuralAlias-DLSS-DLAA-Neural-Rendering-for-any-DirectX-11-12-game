#pragma once
namespace na::j2 {
inline constexpr char kFoldHlsl[] = R"(
Texture2D<float4> t_color : register(t0);
Texture2D<float> t_depth : register(t1);
Texture2D<float2> t_motion : register(t2);
RWTexture2D<float4> u_color : register(u0);
RWTexture2D<float> u_depth : register(u1);
RWTexture2D<float2> u_motion : register(u2);
// motion_ready: the motion plane was already written at the folded size (the arbiter decided only the
// kept pixels: live_dlaa.cpp, sampled motion); it is left as it is. 0: folded here like the others.
cbuffer C : register(b0) { uint bx; uint by; uint px; uint py; uint motion_ready; uint coarse; };
// A coarse material is sampled at the centre of a pair. The retained pixel is
// half a display pixel farther on, or 1/4 of a folded texel. Only reconstruct
// where three distinct repeated pairs provide a local gradient on one surface.
float3 correction(uint2 p, uint2 axis, float4 c, float d) {
    float4 next = t_color[p + 2 * axis];
    if (all(c.rgb == next.rgb) || any(c != t_color[p-axis]) || any(next != t_color[p+axis]) || c.a != next.a) return 0;
    float4 prev = t_color[p-2*axis];
    if (any(prev != t_color[p-3*axis]) || all(prev.rgb == c.rgb) || all(prev.rgb == next.rgb) || prev.a != c.a) return 0;
    float4 z = float4(t_depth[p-2*axis], t_depth[p-axis], t_depth[p+axis], t_depth[p+2*axis]);
    if (!all(abs(z - d) <= max(1e-6, min(d, 1-d) * 0.01))) return 0;
    // Quadratic at +1/4 from samples at -1, 0, +1. Bound each contribution
    // to half the local range so two-axis corrections cannot overshoot.
    float3 a = prev.rgb - c.rgb, b = next.rgb - c.rgb;
    return clamp((b * 5 - a * 3) / 32, min(0, min(a, b)) * 0.5, max(0, max(a, b)) * 0.5);
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    u_color.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    uint2 source = id.xy * uint2(bx, by) + uint2(px, py);
    float4 c = t_color[source];
    float d = t_depth[source];
    [branch] if (coarse == 2) {
        // 2x2 with proven block-centre colour. Repeated material passes
        // through exactly. Centre fine coverage inside this same block,
        // without sampling the next surface outside it. Keep alpha, depth
        // and motion at the original retained pixel.
        c.rgb = (c.rgb + t_color[source-uint2(1,0)].rgb +
                 t_color[source-uint2(0,1)].rgb + t_color[source-uint2(1,1)].rgb) * .25;
    } else if (coarse != 0) {
        float3 change = 0;
        if (bx == 2 && px == 1 && id.x > 0 && id.x + 1 < w) change += correction(source, uint2(1,0), c, d);
        if (by == 2 && py == 1 && id.y > 0 && id.y + 1 < h) change += correction(source, uint2(0,1), c, d);
        c.rgb += change;
    }
    u_color[id.xy] = c;
    u_depth[id.xy] = d;
    if (motion_ready == 0u) u_motion[id.xy] = t_motion[source];
})";
}
