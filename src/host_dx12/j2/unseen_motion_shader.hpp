#pragma once
// core/unseen_motion.hpp on the graphics card, kept in step with it by hand. One raw buffer holds everything small:
//   [0, 256)    the count over steps of difference (64 words)
//   [256, 288)  limit and middle tile's difference (floats), tiles with detail, tiles that need the short history, tiles that
//               carry weight now (read back)
//   [kState..)  twice, this picture's and the last one's, per tile 16 bytes: weight as it was (8 bits), weight now (8 bits), told still (bit 16), short history
//               kept here (bit 17), two motions here (bit 18), trial (bits 24 to 31); difference (float); evidence (four halves)
//   [kKept ..)  per kept picture and tile: six sums of 10 bits, and four bits of the picture's number = 8 bytes
namespace na::j2::unseen {
inline constexpr char kUnseenShader[] = R"(
Texture2D<float4> picture : register(t0);
Texture2D<float2> motion : register(t1);
RWByteAddressBuffer words : register(u0);
RWTexture2D<float4> output : register(u1);
Texture2D<float4> own_before : register(t2);  // the short history of the picture before
Texture2D<float> tone_before : register(t3);  // its brightness, as it was drawn
RWTexture2D<float4> own : register(u2);
RWTexture2D<float> tone_now : register(u3);
cbuffer K : register(b0) {
    uint width, height, tiles_x, tiles_y;
    float2 motion_scale, jitter;
    float2 jitter_before;
    uint state_at, last_at;
    uint now_at, then_at, flags, numbers; // numbers: this picture's, and the earlier one's from bit 4; // flags: 1 there is an earlier picture, 2 linear light, 4 the short history is there, 8 a new start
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
#define SUSPECT .5
#define SEEN (1.0 / 48.0)
#define LOST_ALL .60
#define LOST_NONE .70
#define LOST_SOME .5
#define STAYS_ALL .72
#define STAYS_NONE .82
#define ALL_ROUND 3
#define STRIPED .01
#define ALIKE 1.0
#define UNLIKE 1.12
#define SAME .25
#define OTHER .35
#define APART 1.5
#define EVIDENCE .125
#define TRIAL_UP 32.0
#define TRIAL_DOWN 8.0
#define TRIAL_DONE 160
#define TRIAL_ASKS 64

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
uint tile_at(uint2 t) { return state_at + (t.y * tiles_x + t.x) * 16; }
uint last_tile_at(uint2 t) { return last_at + (t.y * tiles_x + t.x) * 16; }
// The short history is kept in even steps too, at 10 bits.
float3 pack(float3 c) { return (flags & 2u) != 0 ? sqrt(c) : c; }
float3 unpack(float3 c) { return (flags & 2u) != 0 ? c * c : c; }
int wrapped(uint a) { return int(a << 22) >> 22; }

static const uint2 masks[48] = {
    uint2(0xE3F4908Fu, 0xAE0F03B8u), uint2(0x8A7A21F2u, 0xF46A51E9u), uint2(0xBFFB54F5u, 0x418C8091u), uint2(0x87AE1F5Cu, 0xD80157CAu), uint2(0xEEE632A2u, 0x309D698Eu), uint2(0x2282CC07u, 0xFFF22D65u),
    uint2(0x110782ADu, 0x43D7FCB3u), uint2(0x5C1A7B3Eu, 0x415A898Fu), uint2(0xEA419839u, 0x365B8EBCu), uint2(0x0CE470D3u, 0x13DA51F7u), uint2(0x454087C8u, 0xCF729DDEu), uint2(0x32BB4E05u, 0xDCBC2517u),
    uint2(0x5561BFE4u, 0xB6656828u), uint2(0xCB1B58DFu, 0x2695C826u), uint2(0xCF29A23Cu, 0x851EDD89u), uint2(0x7BAA8D56u, 0xA0A6A61Eu), uint2(0xE785F44Cu, 0x7CAC0C6Au), uint2(0x1E7618A5u, 0x6ADB02F9u),
    uint2(0x4AC956B5u, 0x2A36D1B5u), uint2(0xB23E5EA4u, 0xCF203732u), uint2(0x58B6F305u, 0x93B718E2u), uint2(0x019A3A3Eu, 0xEB8EA687u), uint2(0x56B0767Du, 0x4E6B6029u), uint2(0xA75D84E3u, 0x52D3039Eu),
    uint2(0xE4478B1Au, 0xB124F717u), uint2(0x4D90F8FAu, 0x1E613E07u), uint2(0x62B54F64u, 0x2A3D662Eu), uint2(0x20CF79F6u, 0xC14B2C55u), uint2(0x113B2B5Bu, 0x12EEA696u), uint2(0x9EA4834Fu, 0x5DC079E1u),
    uint2(0x0E0B5DACu, 0xF46C514Fu), uint2(0xA6FB4A97u, 0x881A13D6u), uint2(0xABDB4749u, 0xB941E462u), uint2(0xFE49B839u, 0x9C355690u), uint2(0x6A8F7B22u, 0xE2897992u), uint2(0x3D3481CCu, 0x8ACE3F8Du),
    uint2(0x9165ED09u, 0x7E28F589u), uint2(0x69D3BD2Bu, 0x63F2A006u), uint2(0xF318A4E6u, 0x57A07EC4u), uint2(0xA0976B26u, 0x0B7F6C98u), uint2(0xBDC0EB98u, 0xC6E429ACu), uint2(0x74E311FDu, 0xA029D0F3u),
    uint2(0x4AD12E79u, 0x70BC26BCu), uint2(0x6CBC9195u, 0x7BB80AC9u), uint2(0x4C1E36DFu, 0x3561F460u), uint2(0x774621C5u, 0x1BAD05B7u), uint2(0xE0B15259u, 0xF32B85D6u), uint2(0xB1CACE25u, 0xCDDA8E28u)};
groupshared float tones[64], shown[64], shorter[64], change[64], around[64];
groupshared uint still[64], held;
groupshared float2 told_motion[64];
// Eight lanes each add up a row, one adds up the rows: the others do not wait for 64 steps.
groupshared float4 row_a[8], row_b[8], row_c[8];
groupshared float2 row_d[8];
// What the tile here was the picture before: read where the motion says it came from.
void last(int2 t, float part, inout float weight, inout float trial, inout float4 evidence) {
    if (part <= 0 || any(t < 0) || any(t >= int2(tiles_x, tiles_y))) return;
    const uint4 w = words.Load4(last_tile_at(uint2(t)));
    weight += part * float(w.x >> 8 & 0xFFu);
    trial += part * float(w.x >> 24);
    if ((w.x >> 17 & 1u) != 0) evidence += part * float4(f16tof32(w.z), f16tof32(w.z >> 16), f16tof32(w.w), f16tof32(w.w >> 16));
}
[numthreads(8, 8, 1)]
void sums(uint3 group : SV_GroupID, uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
    const uint2 p = min(id.xy, uint2(width, height) - 1);
    tones[lane] = tone(picture[p].rgb);
    shown[lane] = tone(output[p].rgb);
    const float2 v = motion[p] * motion_scale;
    told_motion[lane] = all(isfinite(v)) ? clamp(v, -16384, 16384) : 0;
    still[lane] = all(isfinite(v)) && dot(v, v) <= TOLD_STILL * TOLD_STILL ? 1u : 0u;
    GroupMemoryBarrierWithGroupSync();
    uint told = 0, i, k;
    float s[6] = {0, 0, 0, 0, 0, 0};
    float2 lowest = 0, highest = 0;
    // Has DLSS lost detail this picture has? The inner pixels, each against its four neighbours.
    float drawn = 0, made = 0, wide = 0;
    if (lane < 8) {
        const uint set = (group.x * 3 + group.y * 5) % 8 * 6;
        uint2 bits[6];
        [unroll] for (k = 0; k < 6; ++k) bits[k] = masks[set + k];
        lowest = highest = told_motion[lane * 8];
        [loop] for (uint x = 0; x < 8; ++x) {
            i = lane * 8 + x;
            lowest = min(lowest, told_motion[i]); highest = max(highest, told_motion[i]);
            told += still[i];
            const float here = tones[i];
            [unroll] for (k = 0; k < 6; ++k) s[k] += (((i < 32 ? bits[k].x : bits[k].y) >> (i & 31u)) & 1u) != 0 ? here : -here;
            if (x == 0 || x == 7 || lane == 0 || lane == 7) continue;
            const float a = here * 4 - tones[i - 1] - tones[i + 1] - tones[i - 8] - tones[i + 8];
            const float b = shown[i] * 4 - shown[i - 1] - shown[i + 1] - shown[i - 8] - shown[i + 8];
            const float2 across = float2(tones[i - 1] - tones[i + 1], tones[i - 8] - tones[i + 8]);
            drawn += a * a; made += b * b; wide += dot(across, across);
        }
        row_a[lane] = float4(s[0], s[1], s[2], s[3]);
        row_b[lane] = float4(s[4], s[5], drawn, made);
        row_c[lane] = float4(lowest, highest);
        row_d[lane] = float2(wide, told);
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane != 0) return;
    [loop] for (i = 1; i < 8; ++i) { // the first row is its own
        const float4 a = row_a[i], b = row_b[i], c = row_c[i];
        s[0] += a.x; s[1] += a.y; s[2] += a.z; s[3] += a.w; s[4] += b.x; s[5] += b.y;
        drawn += b.z; made += b.w; wide += row_d[i].x;
        told += uint(row_d[i].y);
        lowest = min(lowest, c.xy); highest = max(highest, c.zw);
    }
    uint2 kept = 0;
    bool detail = false;
    [unroll] for (k = 0; k < 6; ++k) {
        s[k] *= .125;
        detail = detail || abs(s[k]) >= DETAIL;
        const uint value = uint(clamp(int(floor(s[k] / UNIT + .5)), -512, 511)) & 1023u;
        if (k < 3) kept.x |= value << (k * 10); else kept.y |= value << ((k - 3) * 10);
    }
    kept |= uint2(numbers & 3u, numbers >> 2 & 3u) << 30;
    const uint at = (group.y * tiles_x + group.x) * 8;
    float difference = 0;
    if ((flags & 1u) != 0) {
        const uint2 then = words.Load2(then_at + at);
        const bool ran = then.x >> 30 == (numbers >> 4 & 3u) && then.y >> 30 == (numbers >> 6 & 3u); // else its commands were thrown away
        float sum = 0;
        [unroll] for (k = 0; k < 6; ++k) {
            const uint shift = (k % 3) * 10;
            const float e = float(wrapped((k < 3 ? kept.x : kept.y) >> shift) - wrapped((k < 3 ? then.x : then.y) >> shift)) * UNIT;
            sum += e * e;
        }
        if (ran) difference = sqrt(sum / 6);
        if (detail && ran) {
            uint was;
            words.InterlockedAdd(uint(clamp((log2(max(difference, 1e-6)) + 12) * 5, 0, float(BINS - 1))) * 4, 1u, was);
        }
    }
    words.Store2(now_at + at, kept);
    // Two motions in one tile: the outline of something that moves, not cloth.
    const bool mixed = dot(highest - lowest, highest - lowest) > APART * APART;
    // One pixel on, one off: no two pictures say which way that went.
    const bool suspect = !mixed && wide >= drawn * STRIPED && drawn >= 36 * SEEN * SEEN && made < drawn * SUSPECT * SUSPECT;
    float weight = 0, trial = 0;
    float4 evidence = 0;
    if ((flags & 8u) == 0) {
        const float2 v = motion[min(group.xy * TILE + TILE / 2, uint2(width, height) - 1)] * motion_scale;
        if (all(isfinite(v)) && all(abs(v) < 16384)) {
            const float2 from = float2(group.xy) + v / TILE;
            const int2 t = int2(floor(from));
            const float2 a = from - float2(t);
            last(t, (1 - a.x) * (1 - a.y), weight, trial, evidence);
            last(t + int2(1, 0), a.x * (1 - a.y), weight, trial, evidence);
            last(t + int2(0, 1), (1 - a.x) * a.y, weight, trial, evidence);
            last(t + int2(1, 1), a.x * a.y, weight, trial, evidence);
        }
    }
    trial = suspect ? min(trial + TRIAL_UP, 255) : max(trial - TRIAL_DOWN, 0);
    if (mixed) { trial = 0; weight = 0; }
    if (made >= drawn * LOST_SOME) difference = 0; // DLSS lost nothing worth it here: whatever moved, it knew
    if ((flags & 4u) == 0) { trial = min(trial, TRIAL_ASKS); evidence = 0; } // nothing to judge by yet
    words.Store4(state_at + (group.y * tiles_x + group.x) * 16,
                 uint4(uint(weight + .5) | (told >= TOLD_PIXELS ? 1u << 16 : 0u) | (mixed ? 1u << 18 : 0u) | uint(trial) << 24, asuint(difference),
                       f32tof16(evidence.x) | f32tof16(evidence.y) << 16, f32tof16(evidence.z) | f32tof16(evidence.w) << 16));
}

)"
// (One literal holds 16,380 bytes at most.)
R"([numthreads(1, 1, 1)]
void level() {
    uint count = 0, sum = 0, b = 0, i;
    [loop] for (i = 0; i < BINS; ++i) count += words.Load(i * 4);
    float limit = 0, middle = 0;
    if (count >= DETAIL_TILES) {
        [loop] for (b = 0; b + 1 < BINS; ++b) { sum += words.Load(b * 4); if (sum * 2 >= count) break; }
        if (b + 1 == BINS) sum += words.Load(b * 4);
        middle = exp2((float(b + 1) - (float(sum) - float(count) * .5) / float(max(words.Load(b * 4), 1u))) / 5 - 12);
        if (middle <= STILL_VIEW) limit = max(middle * ABOVE, FLOOR);
    }
    [loop] for (i = 0; i < BINS; ++i) words.Store(i * 4, 0u);
    words.Store4(256, uint4(asuint(limit), asuint(middle), count, 0u));
    words.Store4(272, uint4(0, 0, 0, 0));
}

// A tile that is taken, or lies among taken ones, stays with them as long as DLSS's picture is the softer one there: cloth
// slows down and speeds up in the wind, and DLSS needs many pictures to win its detail back.
float staying(uint4 state) {
    if (state.z >> 16 == 0) return 0;
    const float lost = sqrt(f16tof32(state.z) / (f16tof32(state.z >> 16) + 1e-6));
    const float changed = sqrt(f16tof32(state.w) / (f16tof32(state.w >> 16) + 1e-5));
    return saturate((STAYS_NONE - lost) / (STAYS_NONE - STAYS_ALL)) * saturate((UNLIKE - changed) / (UNLIKE - ALIKE));
}
float turning(uint4 state) {
    if ((state.x >> 24) < TRIAL_DONE || state.z >> 16 == 0) return 0;
    const float lost = sqrt(f16tof32(state.z) / (f16tof32(state.z >> 16) + 1e-6));
    const float changed = sqrt(f16tof32(state.w) / (f16tof32(state.w >> 16) + 1e-5));
    return saturate((LOST_NONE - lost) / (LOST_NONE - LOST_ALL)) * saturate((UNLIKE - changed) / (UNLIKE - ALIKE)) *
           saturate((changed - SAME) / (OTHER - SAME));
}
[numthreads(8, 8, 1)]
void weigh(uint3 id : SV_DispatchThreadID) {
    if (id.x >= tiles_x || id.y >= tiles_y) return;
    const uint4 state = words.Load4(tile_at(id.xy));
    if ((state.x >> 18 & 1u) != 0) return; // its weight is 0 already
    const float limit = asfloat(words.Load(256)), difference = asfloat(state.y);
    const bool told = (state.x >> 16 & 1u) != 0, moves = limit > 0 && told && difference > limit;
    const float before = float(state.x & 0xFFu) / 255, turned = turning(state), stays = staying(state);
    float wanted = 0;
    if (moves || turned > 0 || stays > 0) {
        uint beside = 0, turned_beside = 0, taken = 0;
        [unroll] for (int j = -1; j <= 1; ++j) [unroll] for (int i = -1; i <= 1; ++i) {
            const int2 n = int2(id.xy) + int2(i, j);
            if ((i == 0 && j == 0) || any(n < 0) || any(n >= int2(tiles_x, tiles_y))) continue;
            const uint4 near = words.Load4(tile_at(uint2(n)));
            if ((near.x >> 16 & 1u) != 0 && asfloat(near.y) > limit) ++beside;
            if (turning(near) > 0) ++turned_beside;
            if ((near.x & 0xFFu) >= 128) ++taken;
        }
        const float t = min(difference / max(limit, 1e-6) - 1, 1);
        if (moves && beside >= BESIDE) wanted = t * t * (3 - 2 * t);
        if (turned_beside >= BESIDE) wanted = max(wanted, turned);
        if (before >= .5 || taken >= ALL_ROUND) wanted = max(wanted, stays);
    }
    float weight = saturate(before + clamp(wanted - before, -FALL, RISE));
    if (!told && wanted <= 0) weight = before * .5 < 1.0 / 32 ? 0 : before * .5;
    const uint kept = uint(weight * 255 + .5);
    uint was;
    words.InterlockedOr(tile_at(id.xy), kept << 8, was); // beside the old one, which the tiles around may still have to read
    if (kept != 0 || (state.x >> 24) >= TRIAL_ASKS) words.InterlockedAdd(268, 1u, was);
    if (kept != 0) words.InterlockedAdd(272, 1u, was);
}

// The picture around this group, two pixels on each side, read once: calm(), and the brightness.
groupshared float4 near_by[144];
groupshared float near_weight[9]; // of the tiles around this one
bool kept_before(int2 p) { return (words.Load(last_tile_at(uint2(clamp(p, 0, int2(width, height) - 1)) / TILE)) >> 17 & 1u) != 0; }
float3 cubic(float3 a, float3 b, float3 c, float3 d, float t) { return b + .5 * t * (c - a + t * (2 * a - 5 * b + 4 * c - d + t * (3 * (b - c) + d - a))); }
float tone_cubic(float a, float b, float c, float d, float t) { return b + .5 * t * (c - a + t * (2 * a - 5 * b + 4 * c - d + t * (3 * (b - c) + d - a))); }
float3 history(float2 q) {
    const int2 base = int2(floor(q));
    const float2 part = q - float2(base);
    float3 row[4], least = 65504, most = 0;
    [unroll] for (int j = 0; j < 4; ++j) {
        float3 v[4];
        [unroll] for (int i = 0; i < 4; ++i) {
            v[i] = unpack(own_before[uint2(clamp(base + int2(i - 1, j - 1), 0, int2(width, height) - 1))].rgb);
            if (i % 3 != 0 && j % 3 != 0) { least = min(least, v[i]); most = max(most, v[i]); }
        }
        row[j] = cubic(v[0], v[1], v[2], v[3], part.x);
    }
    return clamp(cubic(row[0], row[1], row[2], row[3], part.y), least, most);
}
float drawn_before(float2 q) {
    const int2 base = int2(floor(q));
    const float2 part = q - float2(base);
    float row[4];
    [unroll] for (int j = 0; j < 4; ++j) {
        float v[4];
        [unroll] for (int i = 0; i < 4; ++i) v[i] = tone_before[uint2(clamp(base + int2(i - 1, j - 1), 0, int2(width, height) - 1))];
        row[j] = tone_cubic(v[0], v[1], v[2], v[3], part.x);
    }
    return tone_cubic(row[0], row[1], row[2], row[3], part.y);
}
[numthreads(8, 8, 1)]
void restore(uint3 group : SV_GroupID, uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
    if (lane == 0) { // the short history is kept where it is shown or on trial, and one tile around
        uint any_near = 0;
        [loop] for (int n = 0; n < 9; ++n) {
            const int2 t = int2(group.xy) + int2(n % 3 - 1, n / 3 - 1);
            const uint state = words.Load(tile_at(uint2(clamp(t, 0, int2(tiles_x, tiles_y) - 1))));
            near_weight[n] = float(state >> 8 & 0xFFu) / 255;
            any_near |= state & 0xFF00FF00u;
        }
        held = any_near;
    }
    GroupMemoryBarrierWithGroupSync();
    const bool inside = id.x < width && id.y < height, keep = held != 0;
    const uint2 in_group = id.xy - group.xy * TILE;
    const uint middle = (in_group.y + 2) * 12 + in_group.x + 2;
    float drawn = 0, made = 0, own_tone = 0, changed = 0, deviations = 0;
    [branch] if (keep) {
        [loop] for (uint n = lane; n < 144; n += 64) {
            const float3 c = picture[uint2(clamp(int2(group.xy) * TILE + int2(n % 12, n / 12) - 2, 0, int2(width, height) - 1))].rgb;
            near_by[n] = all(isfinite(c)) ? float4(calm(c), tone(c)) : 0;
        }
    } else if (inside) tone_now[id.xy] = tone(picture[id.xy].rgb);
    GroupMemoryBarrierWithGroupSync();
    [branch] if (inside && keep) {
        const int2 p = int2(id.xy);
        drawn = near_by[middle].w;
        tone_now[id.xy] = drawn;
        const float2 f = (float2(p) + .5) / TILE - .5;
        const int2 t = int2(floor(f));
        const float2 a = f - float2(t);
        const uint corner = uint((t.y - int(group.y) + 1) * 3 + t.x - int(group.x) + 1);
        const float w = (words.Load(tile_at(group.xy)) >> 18 & 1u) != 0 ? 0 : 
            lerp(lerp(near_weight[corner], near_weight[corner + 1], a.x), lerp(near_weight[corner + 3], near_weight[corner + 4], a.x), a.y);
        // Its sample was taken at the pixel's middle less the jitter.
        const int2 back = int2(jitter.x < 0 ? -1 : 0, jitter.y < 0 ? -1 : 0), base = p + back;
        const float2 part = saturate(p + jitter - float2(base));
        float3 row[4], least = 65504, most = 0;
        [unroll] for (int j = 0; j < 4; ++j) {
            float3 v[4];
            [unroll] for (int i = 0; i < 4; ++i) {
                v[i] = near_by[int(middle) + (back.y + j - 1) * 12 + back.x + i - 1].rgb;
                if (i % 3 != 0 && j % 3 != 0) { least = min(least, v[i]); most = max(most, v[i]); }
            }
            row[j] = cubic(v[0], v[1], v[2], v[3], part.x);
        }
        const float3 here = clamp(cubic(row[0], row[1], row[2], row[3], part.y), least, most);
        float3 sum = 0, squares = 0, darkest = here, brightest = here;
        float2 light = 0;
        [unroll] for (int y = -1; y <= 1; ++y) [unroll] for (int x = -1; x <= 1; ++x) {
            const float4 c = near_by[int(middle) + y * 12 + x];
            const float3 v = c.rgb;
            const float l = c.w;
            darkest = min(darkest, v); brightest = max(brightest, v);
            sum += v; squares += v * v; light += float2(l, l * l);
        }
        deviations = max(light.y / 9 - light.x * light.x / 81, 0);
        float3 result = here;
        const float2 v = motion[p] * motion_scale, q = float2(p) + v;
        [branch] if ((flags & 4u) != 0 && all(isfinite(v)) && all(q >= 0) && all(q <= float2(width, height) - 1)) {
            const float d = drawn - drawn_before(q - jitter + jitter_before);
            changed = d * d;
            const int2 m = int2(q);
            [branch] if (kept_before(m + int2(-1, -1)) && kept_before(m + int2(2, -1)) && kept_before(m + int2(-1, 2)) && kept_before(m + int2(2, 2))) {
                const float3 mean = sum / 9, reach = sqrt(max(squares / 9 - mean * mean, 0)) * SPREAD;
                // Never past what is there now: folded light grows without end near 1.
                result = lerp(clamp(history(q), max(min(here, mean - reach), darkest), min(max(here, mean + reach), brightest)), here, THIS_ONE);
            }
        } else changed = deviations * 4; // came from nowhere: like nothing before it
        own[p] = float4(pack(result), 1);
        const float4 dlss = output[p];
        made = tone(dlss.rgb);
        own_tone = tone(bright(result));
        if (w > 0) output[p] = float4(bright(lerp(calm(dlss.rgb), result, w)), dlss.a);
    }
    shown[lane] = made; shorter[lane] = own_tone; change[lane] = changed; around[lane] = deviations;
    GroupMemoryBarrierWithGroupSync();
    float4 now = 0;
    [branch] if (keep && lane < 8) {
        [loop] for (uint x = 0; x < 8; ++x) {
            const uint i = lane * 8 + x;
            now.zw += float2(change[i], around[i]) / 64;
            if (x == 0 || x == 7 || lane == 0 || lane == 7 || group.x * TILE + x + 1 >= width || group.y * TILE + lane + 1 >= height) continue;
            const float a = shown[i] * 4 - shown[i - 1] - shown[i + 1] - shown[i - 8] - shown[i + 8];
            const float b = shorter[i] * 4 - shorter[i - 1] - shorter[i + 1] - shorter[i - 8] - shorter[i + 8];
            now.xy += float2(a * a, b * b) / 36;
        }
        row_a[lane] = now;
    }
    GroupMemoryBarrierWithGroupSync();
    if (keep && lane == 0) {
        const uint at = tile_at(group.xy);
        uint was;
        words.InterlockedOr(at, 1u << 17, was);
        if ((flags & 4u) == 0) return; // the first picture has none before it to be held against
        [loop] for (uint n = 1; n < 8; ++n) now += row_a[n];
        const uint2 e = words.Load2(at + 8);
        now = lerp(float4(f16tof32(e.x), f16tof32(e.x >> 16), f16tof32(e.y), f16tof32(e.y >> 16)), now, EVIDENCE);
        words.Store2(at + 8, uint2(f32tof16(now.x) | f32tof16(now.y) << 16, f32tof16(now.z) | f32tof16(now.w) << 16));
    }
}
)";
} // namespace na::j2::unseen
