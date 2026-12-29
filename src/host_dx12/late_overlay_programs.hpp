#pragma once
// VARIANT: overlays/drawn-after-dlss: the layer's own small programs, the same text for DX11 (native11/late_overlays.cpp)
// and DX12 (j2/late_overlays12.cpp).
#include <cstdint>

namespace na::late_overlay_programs {

// ps_cut: a pixel whose depth was written nearer since the last piece hides what the layer holds there.
// ps_depth: the scene's depth into the layer's own, for draws that test it. ps_bit: one bit of the game's stencil, carried
// into ours. ps_lay: the average, laid over the scene.
inline constexpr char kSource[] = R"(
Texture2D<float> before : register(t0);
Texture2D<float> now : register(t1);
Texture2D<uint2> marks : register(t2);
Texture2DArray<float4> layer : register(t3);
cbuffer K : register(b0) { uint count; uint bits; uint less_is_nearer; uint pad; };
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(float2((id << 1) & 2, id & 2) * float2(2, -2) + float2(-1, 1), 0, 1); }
float4 ps_cut(float4 pos : SV_Position) : SV_Target
{
    int3 p = int3(pos.xy, 0);
    float a = before.Load(p), b = now.Load(p);
    if (!(less_is_nearer ? b < a : b > a)) discard;
    return 0;
}
float ps_depth(float4 pos : SV_Position) : SV_Depth { return before.Load(int3(pos.xy, 0)); }
void ps_bit(float4 pos : SV_Position) { if (!(marks.Load(int3(pos.xy, 0)).g & bits)) discard; }
float4 ps_lay(float4 pos : SV_Position) : SV_Target
{
    float4 s = 0;
    for (uint i = 0; i < count; ++i) s += layer.Load(int4(pos.xy, i, 0));
    if (!any(s)) discard;
    return s / count;
}
)";
struct Constants { uint32_t count, bits, less_is_nearer, pad; }; // K

} // namespace na::late_overlay_programs
