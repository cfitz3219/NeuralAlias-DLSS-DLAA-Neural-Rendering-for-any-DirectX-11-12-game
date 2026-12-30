#pragma once
namespace na::nr::shaders {
inline constexpr char kSource[] = R"(
Texture2D<float4> t_a : register(t0);
Texture2D<float4> t_b : register(t1);
Texture2D<float4> t_c : register(t2);
RWTexture2D<float4> u_out : register(u0);
cbuffer C : register(b0) { float paper_white; uint width; uint height; uint mode; uint src_w; uint src_h; };

static const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
float3 pq_to_nits(float3 e) {
    float3 ep = pow(saturate(e), 1.0 / m2);
    float3 num = max(ep - c1, 0.0), den = c2 - c3 * ep;
    return pow(num / den, 1.0 / m1) * 10000.0;
}
float3 nits_to_pq(float3 n) {
    float3 y = pow(saturate(n / 10000.0), m1);
    return pow((c1 + c2 * y) / (1.0 + c3 * y), m2);
}
// mode 2 (scRGB): linear, 1.0 = 80 nits (sRGB reference white), may exceed 1 or be negative.
float3 hdr_to_nits(float3 v) { return mode == 2 ? v * 80.0 : pq_to_nits(v); }
float3 nits_to_hdr(float3 n) { return mode == 2 ? n / 80.0 : nits_to_pq(n); }
float3 srgb_encode(float3 v) {
    v = saturate(v);
    return v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1.0 / 2.4) - 0.055;
}
float3 srgb_decode(float3 s) {
    s = saturate(s);
    return s <= 0.04045 ? s / 12.92 : pow((s + 0.055) / 1.055, 2.4);
}
// The model sees an SDR image. Keep the default exposure on diffuse
// surfaces when the HDR white control is raised to retain bright detail.
// In units of 200 nits, compress only the range above 0.5. This curve
// starts with unit slope and reaches 1 at the selected white point.
// The output pass still lays only the model's change over the HDR source.
float3 nr_working_color(float3 hdr) {
    float3 nits = hdr_to_nits(hdr);
    if (paper_white <= 200.0) return srgb_encode(nits / paper_white);
    float3 x = max(nits, 0.0) / 200.0;
    float3 d = max(x - 0.5, 0.0);
    float k = 2.0 - 200.0 / (paper_white - 100.0);
    return srgb_encode(min(x, 0.5) + d / (1.0 + k * d));
}
// Phase-4 scaled modes: bring render-size depth/motion to display size.
// Depth and motion choose the same nearest source pixel, preserving their
// surface correspondence. MVecScale carries the pixel-unit conversion.
SamplerState s_linear : register(s0);
[numthreads(8, 8, 1)]
void upsample_depth(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) return;
    uint sw = src_w, sh = src_h; // the rendered region, not the (padded) allocation
    uint2 src = uint2(min((id.x * sw) / width, sw - 1), min((id.y * sh) / height, sh - 1));
    u_out[id.xy] = t_a[src];
}
[numthreads(8, 8, 1)]
void upsample_motion(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) return;
    uint sw = src_w, sh = src_h;
    uint2 src = uint2(min((id.x * sw) / width, sw - 1), min((id.y * sh) / height, sh - 1));
    u_out[id.xy] = t_a[src];
}
// The team audit #2 / C12: 24-bit (R24_UNORM_X8 view) or 16-bit (R16_UNORM view)
// depth -> R32F, for the rendered region starting at (src_w, src_h).
[numthreads(8, 8, 1)]
void depth_to_r32(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) return;
    u_out[id.xy] = t_a[id.xy + uint2(src_w, src_h)].rrrr;
}
[numthreads(8, 8, 1)]
void hdr_to_sdr(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) return;
    u_out[id.xy] = float4(nr_working_color(t_a[id.xy].rgb), 1.0);
}
// What the model changed, laid over the HDR picture. Where the working picture holds the light as it is (up to half of
// its white) the change is added as the light it stands for, however dark the place. Where the working picture is
// compressed or full, one step of it stands for more light, in proportion to what is really there.
[numthreads(8, 8, 1)]
void sdr_to_hdr(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) return;
    float4 orig = t_a[id.xy];                            // original HDR pixel
    float3 nr = srgb_decode(t_b[id.xy].rgb);             // NR result, linear 0..1
    float3 sdr = srgb_decode(t_c[id.xy].rgb);            // NR input, linear 0..1
    if (all(nr == sdr)) { u_out[id.xy] = orig; return; } // untouched stays so to the last bit
    float3 nits = hdr_to_nits(orig.rgb);
    float white = min(paper_white, 200.0);               // light of one linear step of the working picture
    float3 step_nits = (max(nits, 0.0) + 0.002 * white) / (sdr + 0.002);
    u_out[id.xy] = float4(nits_to_hdr(nits + (nr - sdr) * step_nits), orig.a);
}
[numthreads(8, 8, 1)]
void hdr_region_to_sdr(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) return;
    float4 orig = t_a[id.xy + uint2(src_w, src_h)];
    u_out[id.xy] = float4(nr_working_color(orig.rgb), orig.a);
}
[numthreads(8, 8, 1)]
void hdr_region_output(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) return;
    float4 orig = t_a[id.xy + uint2(src_w, src_h)];
    float3 nr = srgb_decode(t_b[id.xy].rgb), sdr = srgb_decode(t_c[id.xy].rgb);
    precise float3 ratio = clamp((nr + 0.002) / (sdr + 0.002), 0.25, 4.0);
    ratio = all(nr == sdr) ? 1.0 : ratio;
    float3 rgb = mode == 2 ? orig.rgb * ratio : nits_to_pq(pq_to_nits(orig.rgb) * ratio);
    u_out[id.xy] = float4(rgb, orig.a);
}
// One DLSS picture went by without the model. The motion of this one (t_a) is joined to that picture's (t_b), so it
// reaches back to the picture the model remembers. Both are at the drawn size, value x scale = pixels; the scales
// (equal for both) arrive as the bits of `mode` and `src_w`.
[numthreads(8, 8, 1)]
void join_motion(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) return;
    const float2 scale = float2(asfloat(mode), asfloat(src_w));
    const float2 now = t_a[id.xy].xy;
    const float2 was = float2(id.xy) + 0.5 + now * scale; // where this point stood in the lost picture
    const int2 at = clamp(int2(floor(was)), int2(0, 0), int2(width - 1, height - 1));
    u_out[id.xy] = float4(now + t_b[at].xy, 0.0, 0.0);
}
)";
}
