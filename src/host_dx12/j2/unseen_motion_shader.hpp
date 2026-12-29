#pragma once
// core/unseen_motion.hpp on the graphics card, kept in step with it by hand. One raw buffer holds everything small:
//   [0, 256)    the count over steps of difference (64 words)
//   [256, 272)  limit and middle tile's difference (floats), tiles with detail, tiles that carry weight now (read back)
//   [kState..)  per tile: weight now and before (8 bits each), told still (bit 16), difference (float) = 8 bytes
//   [kKept ..)  per kept picture and tile: six sums of 10 bits = 8 bytes
namespace na::j2::unseen {
inline constexpr char kUnseenShader[] = R"(
Texture2D<float4> picture : register(t0);
Texture2D<float2> motion : register(t1);
RWByteAddressBuffer words : register(u0);
RWTexture2D<float4> output : register(u1);
RWTexture2D<float4> own : register(u2);
cbuffer K : register(b0) {
    uint width, height, tiles_x, tiles_y;
    float2 motion_scale, jitter;
    uint state_at, now_at, then_at, flags; // flags: 1 there is an earlier picture, 2 linear light, 4 the short history is there, 8 a new start
};
#define TILE 8
#define UNIT (1.0 / 256.0)
#define DETAIL (1.0 / 96.0)
#define DETAIL_TILES 32
#define FLOOR (1.0 / 256.0)
#define ABOVE 4.0
#define STILL_VIEW (6.0 / 255.0)
#define TOLD_STILL .125
#define TOLD_PIXELS 48
#define BESIDE 2
#define RISE .25
#define FALL (1.0 / 16.0)
#define THIS_ONE .5
#define SPREAD .75
#define BINS 64

float luma(float3 c) { return dot(c, float3(.2126, .7152, .0722)); }
// Even steps to the eye: a finished picture's values are that already.
float tone(float3 c) {
    if (!all(isfinite(c))) return 0;
    const float y = max(luma(c), 0);
    return (flags & 2u) != 0 ? sqrt(y / (1 + y)) : saturate(y);
}
// The short history is mixed where one bright pixel does not outweigh its surroundings.
float3 calm(float3 c) { c = max(c, 0); return (flags & 2u) != 0 ? c / (1 + max(c.r, max(c.g, c.b))) : c; }
float3 bright(float3 c) { return (flags & 2u) != 0 ? c / max(1 - max(c.r, max(c.g, c.b)), 1.0 / 4096.0) : c; }
uint tile_at(uint2 t) { return state_at + (t.y * tiles_x + t.x) * 8; }
int wrapped(uint a) { return int(a << 22) >> 22; }

static const uint2 masks[6] = {
    uint2(0x0F0F0F0Fu, 0xF0F0F0F0u), uint2(0x33CC33CCu, 0x33CC33CCu), uint2(0x5AA5A55Au, 0xA55A5AA5u),
    uint2(0x6C93B14Eu, 0xD22D369Au), uint2(0x9A65C32Du, 0x6B1C74D2u), uint2(0xC5395AA6u, 0x1E8BD364u)};
groupshared float tones[64];
groupshared uint still[64];
[numthreads(8, 8, 1)]
void sums(uint3 group : SV_GroupID, uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
    const uint2 p = min(id.xy, uint2(width, height) - 1);
    tones[lane] = tone(picture[p].rgb);
    const float2 v = motion[p] * motion_scale;
    still[lane] = !all(isfinite(v)) || dot(v, v) <= TOLD_STILL * TOLD_STILL ? 1u : 0u;
    GroupMemoryBarrierWithGroupSync();
    if (lane != 0) return;
    uint told = 0, i, k;
    float s[6] = {0, 0, 0, 0, 0, 0};
    [loop] for (i = 0; i < 64; ++i) {
        told += still[i];
        [unroll] for (k = 0; k < 6; ++k) s[k] += ((masks[k][i >> 5] >> (i & 31u)) & 1u) != 0 ? tones[i] : -tones[i];
    }
    uint2 kept = 0;
    bool detail = false;
    [unroll] for (k = 0; k < 6; ++k) {
        s[k] *= .125;
        detail = detail || abs(s[k]) >= DETAIL;
        const uint value = uint(clamp(int(floor(s[k] / UNIT + .5)), -512, 511)) & 1023u;
        if (k < 3) kept.x |= value << (k * 10); else kept.y |= value << ((k - 3) * 10);
    }
    const uint at = (group.y * tiles_x + group.x) * 8;
    float difference = 0;
    if ((flags & 1u) != 0) {
        const uint2 then = words.Load2(then_at + at);
        float sum = 0;
        [unroll] for (k = 0; k < 6; ++k) {
            const uint shift = (k % 3) * 10;
            const float e = float(wrapped((k < 3 ? kept.x : kept.y) >> shift) - wrapped((k < 3 ? then.x : then.y) >> shift)) * UNIT;
            sum += e * e;
        }
        difference = sqrt(sum / 6);
        if (detail) {
            uint was;
            words.InterlockedAdd(uint(clamp((log2(max(difference, 1e-6)) + 12) * 5, 0, float(BINS - 1))) * 4, 1u, was);
        }
    }
    words.Store2(now_at + at, kept);
    const uint state = (flags & 8u) != 0 ? 0u : words.Load(state_at + at) & 0xFFu; // the weight of the picture before
    words.Store2(state_at + at, uint2(state | (state << 8) | (told >= TOLD_PIXELS ? 1u << 16 : 0u), asuint(difference)));
}

[numthreads(1, 1, 1)]
void level() {
    uint count = 0, sum = 0, b = 0, i;
    [loop] for (i = 0; i < BINS; ++i) count += words.Load(i * 4);
    float limit = 0, middle = 0;
    if (count >= DETAIL_TILES) {
        [loop] for (b = 0; b + 1 < BINS; ++b) { sum += words.Load(b * 4); if (sum * 2 >= count) break; }
        middle = exp2(float(b + 1) / 5 - 12);
        if (middle <= STILL_VIEW) limit = max(middle * ABOVE, FLOOR);
    }
    [loop] for (i = 0; i < BINS; ++i) words.Store(i * 4, 0u);
    words.Store4(256, uint4(asuint(limit), asuint(middle), count, 0u));
}

[numthreads(8, 8, 1)]
void weigh(uint3 id : SV_DispatchThreadID) {
    if (id.x >= tiles_x || id.y >= tiles_y) return;
    const uint2 state = words.Load2(tile_at(id.xy));
    const float limit = asfloat(words.Load(256)), difference = asfloat(state.y);
    const bool told = (state.x >> 16 & 1u) != 0;
    const float before = float(state.x >> 8 & 0xFFu) / 255;
    float wanted = 0;
    if (limit > 0 && told && difference > limit) {
        uint beside = 0;
        [unroll] for (int j = -1; j <= 1; ++j) [unroll] for (int i = -1; i <= 1; ++i) {
            const int2 n = int2(id.xy) + int2(i, j);
            if ((i == 0 && j == 0) || any(n < 0) || any(n >= int2(tiles_x, tiles_y))) continue;
            const uint2 near = words.Load2(tile_at(uint2(n)));
            if ((near.x >> 16 & 1u) != 0 && asfloat(near.y) > limit) ++beside;
        }
        const float t = min(difference / limit - 1, 1);
        if (beside >= BESIDE) wanted = t * t * (3 - 2 * t);
    }
    float weight = saturate(before + clamp(wanted - before, -FALL, RISE));
    if (!told) weight = before * .5 < 1.0 / 32 ? 0 : before * .5;
    const uint kept = uint(weight * 255 + .5);
    uint was;
    words.InterlockedAnd(tile_at(id.xy), 0xFFFFFF00u, was);
    words.InterlockedOr(tile_at(id.xy), kept, was);
    if (kept != 0) words.InterlockedAdd(268, 1u, was);
}

float2 tile_weights(int2 t) { // now, before
    const uint s = words.Load(tile_at(uint2(clamp(t, 0, int2(tiles_x, tiles_y) - 1))));
    return float2(s & 0xFFu, s >> 8 & 0xFFu) / 255;
}
float3 cubic(float3 a, float3 b, float3 c, float3 d, float t) { return b + .5 * t * (c - a + t * (2 * a - 5 * b + 4 * c - d + t * (3 * (b - c) + d - a))); }
float3 source(int2 p) { const float3 c = picture[uint2(clamp(p, 0, int2(width, height) - 1))].rgb; return all(isfinite(c)) ? calm(c) : 0; }
[numthreads(8, 8, 1)]
void restore(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) return;
    const float2 f = (float2(id.xy) + .5) / TILE - .5;
    const int2 t = int2(floor(f));
    const float2 a = f - float2(t);
    const float2 w = lerp(lerp(tile_weights(t), tile_weights(t + int2(1, 0)), a.x), lerp(tile_weights(t + int2(0, 1)), tile_weights(t + int2(1, 1)), a.x), a.y);
    if (w.x <= 0) return;
    const int2 p = int2(id.xy);
    // Its sample was taken at the pixel's middle less the jitter.
    const int2 base = p + int2(jitter.x < 0 ? -1 : 0, jitter.y < 0 ? -1 : 0);
    const float2 part = saturate(p + jitter - float2(base));
    float3 row[4], least = 65504, most = 0;
    [unroll] for (int j = 0; j < 4; ++j) {
        float3 v[4];
        [unroll] for (int i = 0; i < 4; ++i) {
            v[i] = source(base + int2(i - 1, j - 1));
            if (i % 3 != 0 && j % 3 != 0) { least = min(least, v[i]); most = max(most, v[i]); }
        }
        row[j] = cubic(v[0], v[1], v[2], v[3], part.x);
    }
    const float3 here = clamp(cubic(row[0], row[1], row[2], row[3], part.y), least, most);
    float3 result = here;
    if (w.y > 0 && (flags & 4u) != 0) {
        float3 sum = 0, squares = 0;
        [unroll] for (int y = -1; y <= 1; ++y) [unroll] for (int x = -1; x <= 1; ++x) { const float3 v = source(p + int2(x, y)); sum += v; squares += v * v; }
        const float3 mean = sum / 9, reach = sqrt(max(squares / 9 - mean * mean, 0)) * SPREAD;
        const float3 before = own[id.xy].rgb;
        if (all(isfinite(before))) result = lerp(clamp(before, mean - reach, mean + reach), here, THIS_ONE);
    }
    own[id.xy] = float4(result, 1);
    const float4 dlss = output[id.xy];
    output[id.xy] = float4(bright(lerp(calm(dlss.rgb), result, w.x)), dlss.a);
}
)";
} // namespace na::j2::unseen
