// The interface paste's program (hud_paste.cpp), compiled with every variant when NeuralAlias is built
// (cmake/built_shaders.cmake). see_through.hlsl is kSeeThroughHlsl of core/see_through.hpp, written beside it by the build.
// 16x16 threads; the HUD flag of an 18x18 tile (one-pixel apron) is computed once into shared
// memory, then each pixel looks at its 3x3 neighbourhood. Same rule as the CPU reference.
R"(
Texture2D<float4> real_frame : register(t0);
Texture2D<float4> hud_free : register(t1);
Texture2D<float4> full_drawn : register(t2); // the interface drawn again at ow x oh (native11/full_hud), with `full` set
Texture2D<float4> full_keep : register(t3);  // the share of the picture under it that stays visible
Buffer<uint> counts : register(t4);          // this picture's own measurement (MEASURE_COVERAGE below), with bit 1 of `given`
cbuffer K : register(b0) { uint w, h, ow, oh, given; float2 jitter; float cover_limit; }; // the drawn picture's size (and the scaled paste's output size)
// NA_PICTURE (na::color::ShaderMode): 2 linear FP16 (the proven rule), 0 SDR display-encoded
// (the stored value is already in display terms), 1 PQ (decoded to the linear scale of mode 2).
#if NA_PICTURE == 0
float3 display(float3 c) { return saturate(c); }
#elif NA_PICTURE == 1
float3 linear80(float3 e)
{
    const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    float3 p = pow(saturate(e), 1.0 / m2);
    return pow(max(p - c1, 0.0) / (c2 - c3 * p), 1.0 / m1) * 125.0;
}
float3 display(float3 c) { return min(pow(max(linear80(c), 0.0), 1.0 / 2.2), 1.0); }
#else
float3 display(float3 c) { return min(pow(max(c, 0.0), 1.0 / 2.2), 1.0); }
#endif
float changed(int2 p)
{
    if (p.x < 0 || p.y < 0 || p.x >= int(w) || p.y >= int(h)) return 0;
    float3 d = abs(display(real_frame[p].rgb) - display(hud_free[p].rgb));
    return max(d.r, max(d.g, d.b));
}
#define NA_DRAWN(p) real_frame[p].rgb
#define NA_BELOW(p) hud_free[p].rgb
#if MEASURE_COVERAGE || SCALED || SEE_THROUGH
#include "see_through.hlsl"
#endif
uint hud_at(int2 p) { return changed(p) > 4.0 / 255.0 ? 1u : 0u; }
#if !MEASURE_COVERAGE
// core/see_through.hpp RemakesTheWorld, on this picture's own count.
bool world_remade()
{
    if (!(given & 2)) return false;
    const uint2 c = uint2(counts[0], counts[1]);
    const uint hits = c.x & 0xFFFF, there = c.y & 0xFFFF, lost = c.y >> 16;
    return float(hits) > cover_limit * 1024.0 && there >= 16 && float(lost) > 0.6 * float(there);
}
// The same layer while it fades in (a pause menu that comes up over a third of a second): the world's detail is still
// there, so it does not count as drawn anew, but it is changed much in many places, and there nothing of the processed
// picture can be put under it. The picture would be put together from two as well, for as long as the fade lasts.
bool layer_over_all()
{
    if (!(given & 2)) return false;
    const uint hits = counts[0] & 0xFFFF, strong = counts[0] >> 16;
    return world_remade() || (float(hits) > cover_limit * 1024.0 && strong >= 64);
}
#endif
#if MEASURE_COVERAGE
RWBuffer<uint> coverage : register(u0); // [0] changed, and changed much (upper half); [1] of the changed: with detail of the world under them, and that detail lost (upper half)
groupshared uint hits, details;
[numthreads(16, 16, 1)]
void main(uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    if (gi == 0) { hits = 0; details = 0; }
    GroupMemoryBarrierWithGroupSync();
    uint count = 0, detail = 0;
    [unroll] for (uint y = 0; y < 2; ++y)
        [unroll] for (uint x = 0; x < 2; ++x) {
            uint2 cell = tid.xy * 2 + uint2(x, y);
            int2 p = (2 * cell + 1) * uint2(w, h) / 64;
            float most = 0;
            [unroll] for (int dy = -1; dy <= 1; ++dy)
                [unroll] for (int dx = -1; dx <= 1; ++dx)
                    most = max(most, changed(p + int2(dx, dy))); // the paste restores the same one-pixel neighbourhood
            // Upper half: where it is changed so much that the scaled paste lays the drawn pixel itself on.
            count += (most > 4.0 / 255.0 ? 1u : 0u) + (most > 0.2 ? 0x10000u : 0u);
            if (most > 4.0 / 255.0) {
                const uint2 seen = detail_at(p, int2(w, h));
                detail += seen.x + seen.y * 0x10000u;
            }
        }
    if (count) InterlockedAdd(hits, count);
    if (detail) InterlockedAdd(details, detail);
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0) { coverage[0] = hits; coverage[1] = details; }
}
#elif SCALED
// The smaller window: `generated` is the DLSS picture at the full size (ow x oh); the pair is at the drawn size (w x h).
// Where the drawn picture differs from its HUD-free one (the same rule, widened by one pixel), its interface is laid
// over DLSS's picture, scaled up with Catmull-Rom clamped to its four nearest pixels (edges kept, no ringing).
// What shows through it (a tint, a flash, a shade, glass) comes from DLSS's picture (core/see_through.hpp): the drawn pixel
// itself brings the small, jittered, not upscaled scene back with it, and the whole picture trembled for as long as the
// effect lasted. Only the see-through share of it: adding the whole change to DLSS's picture is right for a faint tint, but
// where the layer had blurred the world it left DLSS's sharp detail minus the small picture's, shaking with every shift.
RWTexture2D<float4> generated : register(u0);
SamplerState linear_clamp : register(s0);
float4 sharp(float2 uv)
{
    float2 size = float2(w, h);
    float2 sp = uv * size;
    float2 t1 = floor(sp - 0.5) + 0.5;
    float2 f = sp - t1;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 t12 = (t1 + w2 / w12) / size, t0 = (t1 - 1.0) / size, t3 = (t1 + 2.0) / size;
    float4 r = real_frame.SampleLevel(linear_clamp, float2(t12.x, t0.y), 0) * (w12.x * w0.y) +
               real_frame.SampleLevel(linear_clamp, float2(t0.x, t12.y), 0) * (w0.x * w12.y) +
               real_frame.SampleLevel(linear_clamp, t12, 0) * (w12.x * w12.y) +
               real_frame.SampleLevel(linear_clamp, float2(t3.x, t12.y), 0) * (w3.x * w12.y) +
               real_frame.SampleLevel(linear_clamp, float2(t12.x, t3.y), 0) * (w12.x * w3.y);
    r /= w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    int2 b = int2(floor(sp - 0.5));
    int2 lo = clamp(b, int2(0, 0), int2(w - 1, h - 1)), hi = clamp(b + 1, int2(0, 0), int2(w - 1, h - 1));
    float4 a = real_frame[lo], c = real_frame[int2(hi.x, lo.y)], d = real_frame[int2(lo.x, hi.y)], e = real_frame[hi];
    return clamp(r, min(min(a, c), min(d, e)), max(max(a, c), max(d, e)));
}
// How far the drawn picture is smooth around p: 1 a blur or a plain panel, 0 text and edges.
float smooth_at(int2 p)
{
    float s = 0, ss = 0;
    [unroll] for (int y = -2; y <= 2; ++y)
        [unroll] for (int x = -2; x <= 2; ++x) {
            const float v = dot(display(real_frame[clamp(p + int2(x, y), int2(0, 0), int2(w - 1, h - 1))].rgb), float3(0.299, 0.587, 0.114));
            s += v; ss += v * v;
        }
    return 1.0 - smoothstep(0.0005, 0.004, ss / 25.0 - s * s / 625.0);
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= ow || id.y >= oh) return;
    float2 uv = (float2(id.xy) + 0.5) / float2(ow, oh);
    float2 sp = uv * float2(w, h) - 0.5;
    int2 b = int2(floor(sp));
    float2 f = sp - float2(b);
    // The flags of the 4x4 drawn pixels around this point, then each of the four nearest widened by one pixel.
    uint flag[16];
    [unroll] for (int i = 0; i < 16; ++i) flag[i] = hud_at(b + int2(i % 4 - 1, i / 4 - 1));
    float m[4];
    [unroll] for (int k = 0; k < 4; ++k) {
        int cx = k % 2 + 1, cy = k / 2 + 1;
        uint any = 0;
        [unroll] for (int dy = -1; dy <= 1; ++dy)
            [unroll] for (int dx = -1; dx <= 1; ++dx) any |= flag[(cy + dy) * 4 + cx + dx];
        m[k] = float(any);
    }
    float cover = lerp(lerp(m[0], m[1], f.x), lerp(m[2], m[3], f.x), f.y);
    // The layer drew the world anew and the copy point past it is not known yet: its smooth part is laid on where it
    // belongs without this picture's shift (what lies at uv was drawn at uv + shift), or the background shakes.
    // Nothing of DLSS's sharp world is put under it: that showed as specks of texture on the blur.
    const bool remade = world_remade();
    const float calm = remade ? smooth_at(int2(uv * float2(w, h))) : 0.0;
    const float3 still = calm > 0.0 ? real_frame.SampleLevel(linear_clamp, uv + jitter / float2(w, h), 0).rgb : float3(0, 0, 0);
    if (remade) cover = 1.0;
    if (cover <= 0.0) return;
    float4 finished = generated[id.xy];
    float3 below = hud_free.SampleLevel(linear_clamp, uv, 0).rgb;
    if (given & 1) {
        // What the game drew small around this pixel, and our full-size one averaged to about that size: where they do
        // not agree, the second run went differently (a draw left out, a shader that counts pixels) and is not used.
        float3 least = 1e9, most = -1e9, mean = 0;
        [unroll] for (int n = 0; n < 9; ++n) {
            int2 o = int2(n % 3 - 1, n / 3 - 1);
            float3 s = display(real_frame[clamp(int2(uv * float2(w, h)) + o, int2(0, 0), int2(w - 1, h - 1))].rgb);
            least = min(least, s); most = max(most, s);
            mean += display(full_drawn[clamp(int2(id.xy) + o, int2(0, 0), int2(ow - 1, oh - 1))].rgb);
        }
        mean /= 9.0;
        // A thin stroke over an edge of the scene can fall between the small picture's pixels: one ring wider before the
        // full-size pixel is given up, or single pixels of a letter go missing.
        if (any(mean < least - 0.12) || any(mean > most + 0.12)) {
            [unroll] for (int r = 0; r < 16; ++r) {
                int2 o = r < 5 ? int2(r - 2, -2) : r < 10 ? int2(r - 7, 2) : r < 13 ? int2(-2, r - 11) : int2(2, r - 14);
                float3 s = display(real_frame[clamp(int2(uv * float2(w, h)) + o, int2(0, 0), int2(w - 1, h - 1))].rgb);
                least = min(least, s); most = max(most, s);
            }
        }
        if (all(mean >= least - 0.12) && all(mean <= most + 0.12)) {
            float3 whole = full_drawn[id.xy].rgb + (remade ? float3(0, 0, 0) : full_keep[id.xy].rgb) * (finished.rgb - below);
            whole = max(whole, 0.0);
            if (remade) whole = lerp(whole, still, calm);
            generated[id.xy] = float4(whole, finished.a);
            return;
        }
    }
    float4 drawn = sharp(uv);
    float3 change = abs(display(drawn.rgb) - display(below));
    float share = remade ? 0.0 : see_through(int2(uv * float2(w, h)), int2(w, h), max(change.r, max(change.g, change.b)));
    float3 laid = max(drawn.rgb + share * (finished.rgb - below), 0.0);
    if (remade) laid = lerp(laid, still, calm);
    generated[id.xy] = float4(lerp(finished.rgb, laid, cover), lerp(finished.a, drawn.a, cover));
}
#else
// SEE_THROUGH: what shows through the interface comes from the generated picture (core/see_through.hpp), so the world
// goes on moving behind glass, a tint or a flash. Without it (a format the card cannot read back) the drawn pixel stays.
// A layer that drew the world anew (a pause menu's blur) is not taken apart: where the blur happens to be as bright as the
// sharp world the rule above finds no interface, and the seam between the two showed as a border around a bright sky for as
// long as the copy point past the blur was not known. `given` >> 2 (HudPaste::Layer) says what is done in such a picture.
RWTexture2D<float4> generated : register(u0);
groupshared uint flags[18 * 18];
[numthreads(16, 16, 1)]
void main(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    const uint layer = given >> 2; // 0 interface, 1 whole, 2 kept as processed, 3 without the layer; 1 and 3 touch no other picture
    int2 origin = int2(gid.xy) * 16 - 1;
    if (!(layer & 1))
        for (uint i = gi; i < 18 * 18; i += 256) flags[i] = hud_at(origin + int2(i % 18, i / 18));
    GroupMemoryBarrierWithGroupSync();
    uint2 p = gid.xy * 16 + tid.xy;
    if (p.x >= w || p.y >= h) return;
    const bool remade = layer_over_all();
    if (remade || (layer & 1)) {
        if (remade && layer != 2) generated[p] = layer == 3 ? hud_free[p] : real_frame[p];
        return;
    }
    uint any = 0;
    [unroll] for (int dy = 0; dy < 3; ++dy)
        [unroll] for (int dx = 0; dx < 3; ++dx) any |= flags[(tid.y + dy) * 18 + tid.x + dx];
    if (!any) return;
#if SEE_THROUGH
    generated[p] = float4(laid_over(int2(p), int2(w, h), generated[p].rgb), real_frame[p].a);
#else
    generated[p] = real_frame[p];
#endif
}
#endif
)"
