#include "core/motion_arbiter_gpu.hpp"

#include <d3dcompiler.h>
#include "core/shader_cache.hpp"
#include "core/surface_motion.hpp"

#include <cstring>

using Microsoft::WRL::ComPtr;

namespace na::motion::gpu {
namespace {

// The shader mirrors motion_arbiter.cpp. Comments cite the CPU lines.
const char kSource[] = R"(
Texture2D<float2> t_engine   : register(t0);
Texture2D<float>  t_evalid   : register(t1);
Texture2D<float>  t_depth    : register(t2);
Texture2D<float2> t_residual : register(t3);
Texture2D<float>  t_mask     : register(t4);
Texture2D<float>  t_rvalid   : register(t5);
ByteAddressBuffer t_fix      : register(t6);   // M3 correction G (16 floats) + valid word (F_FIX)
Texture2D<float2> t_est      : register(t7);   // measured total motion behind tier 1 (F_EST)
Texture2D<float>  t_estvalid : register(t8);   // its validity (F_ESTMASK)
Texture2D<float4> t_observations : register(t9); // Z, W: what accept says about this pair at each place
Texture2D<float4> t_still : register(t10); // eight regions, two picture displacement witnesses each
Texture2D<float4> t_estimated_decisions : register(t11);
Texture2D<float4> t_now : register(t12);    // surface_verify: the pair's pictures, each in its unjittered frame
Texture2D<float4> t_before : register(t13);
SamplerState s_lin : register(s0);
RWTexture2D<float2> u_xy     : register(u0);
RWTexture2D<uint>   u_prov   : register(u1);
RWByteAddressBuffer u_stats  : register(u2);
RWTexture2D<float>  u_valid  : register(u3);   // DeriveResidual: per-pixel validity
RWByteAddressBuffer u_background : register(u4); // validity, dominant XY, eight stillness weights
RWByteAddressBuffer u_surfaces : register(u5); // per tile of the picture: the surface that disproves the camera, and its motion

cbuffer C : register(b0) {
    row_major float4x4 inv_vp_cur;   // row-major storage (same bytes as the CPU Mat4), row-vector algebra
    row_major float4x4 vp_prev;
    float2 jitter_cur;
    float  depth_clear;
    float  snap_px;
    float  max_px;
    uint   width;
    uint   height;
    uint   flags;          // bit0 tier1, bit1 tier1 mask, bit2 tier2, bit3 tier3, bit4 tier3 mask, bit5 tier3 valid, bit6 stats
    float2 jitter_prev;    // DeriveResidual only
    uint   sample;         // main only: block x | block y << 8 | pick x << 16 | pick y << 24; 0 = every pixel
    uint   out_size;       // main only, with sample: the output's width | height << 16 (blocks)
};

#define F_T1      1u
#define F_T1MASK  2u
#define F_T2      4u
#define F_T3      8u
#define F_T3MASK  16u
#define F_T3VALID 32u
#define F_STATS   64u
#define F_FIX     128u
#define F_T1EST   256u   // tier 1 is measured total motion (Tier1Source::Estimated), not the game's own vectors
#define F_EST     512u   // measured total motion stands behind tier 1 (EstimatedInput)
#define F_ESTMASK 1024u
#define F_ESTFOLD 2048u  // sampled output: the measured field is the OUTPUT's size and in its pixels (the flow ran on the folded picture)

#define PROV_INVALID 0u
#define PROV_ENGINE 1u
#define PROV_CAMERA 2u
#define PROV_CAMERA_RESIDUAL 3u
#define PROV_ESTIMATED 4u
#define PROV_F_FILTERED 0x10u
#define PROV_F_OFFSCREEN 0x20u

uint2 sample_size() { return uint2(out_size & 65535u, out_size >> 16); }
uint2 sample_step() { return uint2(max(sample & 255u, 1u), max((sample >> 8) & 255u, 1u)); }
uint2 source_at(uint2 q) {
    return sample == 0u ? q : q * sample_step() + uint2((sample >> 16) & 255u, sample >> 24);
}

// Bit test: exponent all ones = Inf or NaN. isnan()/isinf() can be folded away by compilers/drivers.
bool finite1(float a) { return (asuint(a) & 0x7fffffffu) < 0x7f800000u; }
bool finite2(float2 a) { return finite1(a.x) && finite1(a.y); }
void stat(uint slot) { if (flags & F_STATS) { uint old; u_stats.InterlockedAdd(slot * 4, 1u, old); } }

// mask_state: 0 valid, 1 not written, 2 malformed (motion_arbiter.cpp:28)
uint mask_state(float m) {
    if (!finite1(m) || m < 0.0 || m > 1.0) return 2u;
    return m > 0.0 ? 0u : 1u;
}

float4 mulrow(float4 p, float4x4 m) {
    // row-vector product, same summation order as the CPU (p0*m0c + p1*m1c + p2*m2c + p3*m3c)
    return float4(
        p.x * m._11 + p.y * m._21 + p.z * m._31 + p.w * m._41,
        p.x * m._12 + p.y * m._22 + p.z * m._32 + p.w * m._42,
        p.x * m._13 + p.y * m._23 + p.z * m._33 + p.w * m._43,
        p.x * m._14 + p.y * m._24 + p.z * m._34 + p.w * m._44);
}

// M3: ndc * (C + G) when a valid fitted correction is supplied (camera_fit_gpu.cpp).
float4x4 current_matrix() {
    float4x4 m = inv_vp_cur;
    if ((flags & F_FIX) && t_fix.Load(64) != 0u) {
        [unroll] for (uint r = 0; r < 4; ++r) {
            const float4 g = asfloat(t_fix.Load4(r * 16));
            m[r] += g;
        }
    }
    return m;
}

// ReprojectPixel (motion_arbiter.cpp:69-97)
bool reproject(uint x, uint y, float depth, out float2 v, out bool offscreen) {
    v = 0; offscreen = false;
    if (!finite1(depth) || depth < 0.0 || depth > 1.0) return false;
    // Sky / no geometry: a point just inside the far plane (rotation moves it; motion_arbiter.cpp).
    if (depth == depth_clear) depth = depth_clear == 0.0 ? 1e-6 : 0.999999;
    if (!finite2(jitter_cur)) return false;
    float px = (float)x + 0.5 - jitter_cur.x;
    float py = (float)y + 0.5 - jitter_cur.y;
    float4 ndc = float4(px / width * 2.0 - 1.0, 1.0 - py / height * 2.0, depth, 1.0);
    float4 world = mulrow(ndc, current_matrix());
    if (!finite1(world.w) || abs(world.w) < 1e-20) return false;
    world /= world.w;
    world.w = 1.0;
    float4 clip = mulrow(world, vp_prev);
    if (!finite1(clip.w) || clip.w <= 0.0) return false;
    float nx = clip.x / clip.w, ny = clip.y / clip.w;
    if (!finite2(float2(nx, ny))) return false;
    float ppx = (nx + 1.0) * 0.5 * width, ppy = (1.0 - ny) * 0.5 * height;
    v = float2(ppx - px, ppy - py);
    offscreen = ppx < 0.0 || ppy < 0.0 || ppx >= width || ppy >= height;
    return finite2(v);
}

)" R"(
#ifdef SURFACE_MOTION
// VARIANT: surface/whose-motion. core/surface_motion.hpp is this program on the CPU (its tests run on it); the two are
// kept in step by hand: same numbers, same order of decisions.
// A thing the player holds or sits in, or a figure that walks beside the camera, does not move as the camera says. Its
// parts with detail prove that by themselves; its plain parts cannot, and were given the camera's motion: beside a
// zoom or a turn they were read from tens of pixels away. So every tile of the picture is asked once a picture which
// surface (a range of depths) disproves the camera there and how that surface moves, and its plain parts follow it.
//  - Votes: a strong match of the pictures with a motion of its own, against a place where the pictures confirm the
//    camera (accept writes both into W). Four times as many places are asked for the first as for the second.
//  - A plain part says nothing alone, but many together do: a faint pattern that fits the camera better than standing
//    still (than places beside it, where the camera itself stands still) keeps its bin with the camera, where the bin
//    has no surface of its own.
//  - One bin is a fifth of a distance. A surface is a run of bins, from near to far, in which own motion is seen at
//    least twice as often as the camera's; a bin of the camera ends it, and so does a gap of an octave.
//    A thing's plain parts reach a little farther and nearer than its marks do.
//  - Its motion is the mean of its votes, taken only when they agree. A tile without votes asks the tiles around it.
//  - Two kinds of surfaces do not stand on their own. One with few votes at a distance where two tiles around it see the
//    camera's motion confirmed is a wrong search beside a moving edge. One where the camera points outside the last
//    picture (nothing there could have spoken for the camera) needs a tile near it that moves alike.
#define TILE_COLUMNS 32u
#define TILE_ROWS 9u
#define TILE_WORDS 8u    // motion x, y; votes << 16 | nearest bin << 8 | farthest bin (0: none); mostly outside << 16 | nearest << 8 | farthest bin where its votes lie; the camera's bins (128 bits)
#define TILE_STRIDE (TILE_COLUMNS * TILE_WORDS * 4u)
#define TILES_FILLED (TILE_STRIDE * TILE_ROWS)
#define DEPTH_BINS 128u
#define VOTE_SHARE 256u // votes a surface needs: one of 64 places asked and never below 40; a wrong block of the flow makes 16
#define EDGE_REACH 4 // pixels
#define EDGE_NEARER 1.5 // times: less is the shape of the thing itself
#define NEAR_BINS 4 // a thing reaches this much nearer than its marks, and FAR_BINS farther, up to a bin of the camera
#define FAR_BINS 2
#define ALIKE 4.0 // pixels between tiles that see one thing
#define PLAIN_PLACES 16u
#define STRAY_SHARE 16u // of its votes: so few at an end of the range do not say where a surface lies
#define PLAIN_BETTER 4u // of 16384: a sixteenth of one step of an 8-bit picture, on the mean of the places
uint tile_size() { return (max((height + TILE_ROWS - 1u) / TILE_ROWS, (width + TILE_COLUMNS - 1u) / TILE_COLUMNS) + 7u) & ~7u; }
uint tile_at(uint2 tile, bool filled) { return tile.y * TILE_STRIDE + tile.x * TILE_WORDS * 4u + (filled ? TILES_FILLED : 0u); }
// Four bins per octave of distance from clear depth, as the packed depth beside the flow's pictures. Nearer is higher; 0 says nothing.
uint depth_bin(float depth) {
    if (!finite1(depth) || depth <= 0.0 || depth >= 1.0) return 0u;
    return uint(clamp(int(asuint(depth_clear == 0.0 ? depth : 1.0 - depth) >> 21) - 96 * 4, 0, int(DEPTH_BINS) - 1));
}
// Does something clearly nearer stand within the few pixels that a match compares? Then the match is that thing's edge, and
// says nothing about the surface behind it.
bool beside_nearer(int2 p, float depth) {
    const float far = EDGE_NEARER * (depth_clear == 0.0 ? depth : 1.0 - depth);
    [loop] for (int i = 0; i < 9; ++i) {
        const int2 o = p + (int2(i % 3, i / 3) - 1) * EDGE_REACH;
        if (any(o < 0) || o.x >= int(width) || o.y >= int(height)) continue;
        const float d = t_depth[o];
        if ((depth_clear == 0.0 ? d : 1.0 - d) > far) return true;
    }
    return false;
}
bool holds(uint surface, uint bin) { return surface != 0u && bin >= (surface & 255u) && bin <= ((surface >> 8) & 255u); }

groupshared uint bin_own[DEPTH_BINS], bin_camera[DEPTH_BINS], bin_square[DEPTH_BINS], bin_apart[DEPTH_BINS];
groupshared uint bin_plain[DEPTH_BINS], bin_outside[DEPTH_BINS];
groupshared int bin_x[DEPTH_BINS], bin_y[DEPTH_BINS], bin_rough_x[DEPTH_BINS], bin_rough_y[DEPTH_BINS], bin_faint[DEPTH_BINS];
[numthreads(16, 16, 1)]
void surface_votes(uint3 id : SV_GroupThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    if (lane < DEPTH_BINS) {
        bin_own[lane] = bin_camera[lane] = bin_square[lane] = bin_apart[lane] = 0u;
        bin_x[lane] = bin_y[lane] = bin_rough_x[lane] = bin_rough_y[lane] = bin_faint[lane] = 0;
        bin_plain[lane] = bin_outside[lane] = 0u;
    }
    GroupMemoryBarrierWithGroupSync();
    const uint tile = tile_size(), places = tile / 2u, blocks = (places + 15u) / 16u;
    [loop] for (uint k = 0; k < blocks * blocks; ++k) {
        const uint2 place = id.xy + 16u * uint2(k % blocks, k / blocks);
        const uint2 p = group.xy * tile + 2u * place;
        if (any(place >= places) || p.x >= width || p.y >= height) continue;
        float2 told = t_observations[p].zw;
        if (told.y != 0.0 && abs(told.y) < 0.03125) told = float2(16.0 * told.y, -0.5); // a plain part with a measurement of its own (accept)
        const float said = told.y > 0.0 && told.y < 0.5 ? 0.0 : told.y; // a refused match is no vote
        [branch] if (said != 0.0) {
            const float depth = t_depth[p];
            const uint bin = depth_bin(depth);
            if (bin == 0u) continue;
            if (said < 0.0) {
                if (said == -1.0) InterlockedAdd(bin_camera[bin], 1u);
                else { InterlockedAdd(bin_plain[bin], 1u); InterlockedAdd(bin_faint[bin], int(round(told.x * 16384.0))); }
                continue;
            }
            float2 c; bool off;
            const float2 r = t_residual[p];
            if (!finite2(r) || dot(r, r) < 1.0 || !reproject(p.x, p.y, depth, c, off)) continue;
            const float2 own = c + r;
            if (any(abs(own) > 64.0) || beside_nearer(int2(p), depth)) continue;
            const int2 fine = int2(round(own * 16.0)), rough = int2(round(own * 4.0));
            InterlockedAdd(bin_own[bin], 1u);
            if (off) InterlockedAdd(bin_outside[bin], 1u);
            InterlockedAdd(bin_x[bin], fine.x);
            InterlockedAdd(bin_y[bin], fine.y);
            InterlockedAdd(bin_rough_x[bin], rough.x);
            InterlockedAdd(bin_rough_y[bin], rough.y);
            InterlockedAdd(bin_square[bin], uint(dot(rough, rough)));
            InterlockedAdd(bin_apart[bin], uint(min(length(r), 256.0) * 4.0));
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane != 0u) return;
    const uint needed = max(40u, tile * tile / VOTE_SHARE);
    uint camera_bins[4] = {0u, 0u, 0u, 0u};
    uint best = 0u, best_reach = 0u, best_voted = 0u;
    float2 best_motion = 0;
    // The run: its votes, and between which bins they lie; limit: how near it may reach.
    uint own = 0u, seen = 0u, square = 0u, apart = 0u, outside = 0u;
    int first = 0, last = 0, limit = int(DEPTH_BINS) - 1;
    int2 sum = 0, rough_sum = 0;
    // From the nearest bin to the farthest, and once more past the end so that the last run is closed too.
    [loop] for (int b = int(DEPTH_BINS) - 1; b >= 0; --b) {
        const uint n = b > 0 ? bin_own[b] : 0u, camera = b > 0 ? bin_camera[b] : 0u;
        const bool cameras = (camera >= 2u && 8u * camera > n) ||
                             (b > 0 && n < needed && bin_plain[b] >= PLAIN_PLACES && bin_faint[b] >= int(PLAIN_BETTER * bin_plain[b]));
        if (cameras) camera_bins[uint(b) >> 5] |= 1u << (uint(b) & 31u);
        if (own != 0u && (cameras || b == 0 || last - b > 4)) {
            const float2 mean = float2(sum) / (16.0 * own);
            // Squares and mean of the same rounded numbers: against the finer mean, equal votes of a fast surface disagreed
            // by their rounding alone.
            const float2 rough_mean = float2(rough_sum) / (4.0 * own);
            const float spread = sqrt(max(float(square) / (16.0 * own) - dot(rough_mean, rough_mean), 0.0));
            if (own >= needed && own >= 8u * seen && own > best && spread <= 1.0 + 0.1 * float(apart) / (4.0 * own)) {
                best = own; best_motion = mean;
                best_reach = uint(min(first + NEAR_BINS, limit)) << 8 | uint(max(last - FAR_BINS, b + 1));
                best_voted = (2u * outside > own ? 1u << 16 : 0u) | uint(first) << 8 | uint(last);
            }
            own = seen = square = apart = outside = 0u; sum = rough_sum = 0; limit = b + 1;
        }
        if (cameras) limit = b - 1;
        else if (n != 0u) {
            if (own == 0u) first = b;
            own += n; seen += camera; square += bin_square[b]; apart += bin_apart[b]; outside += bin_outside[b];
            sum += int2(bin_x[b], bin_y[b]); rough_sum += int2(bin_rough_x[b], bin_rough_y[b]); last = b;
        } else if (own != 0u) seen += camera;
    }
    // Where the votes really lie (surface_motion.hpp Votes::Trim).
    if (best != 0u) {
        uint nearest = (best_voted >> 8) & 255u, farthest = best_voted & 255u, count = bin_own[nearest];
        const uint stray = best / STRAY_SHARE;
        [loop] while (nearest > farthest && count <= stray) { --nearest; count += bin_own[nearest]; }
        count = bin_own[farthest];
        [loop] while (nearest > farthest && count <= stray) { ++farthest; count += bin_own[farthest]; }
        best_voted = (best_voted & 65536u) | nearest << 8 | farthest;
    }
    const uint at = tile_at(group.xy, false);
    u_surfaces.Store4(at, uint4(asuint(best_motion.x), asuint(best_motion.y),
                                best == 0u ? 0u : min(best, 65535u) << 16 | best_reach, best_voted));
    u_surfaces.Store4(at + 16u, uint4(camera_bins[0], camera_bins[1], camera_bins[2], camera_bins[3]));
}

// Bits first to last of a bin range, as the camera's bins are kept.
uint4 bins_between(uint first, uint last) {
    uint4 bits = 0;
    [unroll] for (uint k = 0; k < 4u; ++k) {
        const uint lo = max(first, 32u * k), hi = min(last, 32u * k + 31u);
        if (lo <= hi) bits[k] = (0xffffffffu >> (31u - (hi - lo))) << (lo - 32u * k);
    }
    return bits;
}
uint bits_of(uint4 bits) { const uint4 n = countbits(bits); return n.x + n.y + n.z + n.w; }
// Does the surface that this tile voted for stand (the two kinds above)?
bool stands(int2 t, int2 tiles, uint4 surface) {
    if (surface.z == 0u) return false;
    const uint tile = tile_size(), needed = max(40u, tile * tile / VOTE_SHARE);
    const bool few = (surface.z >> 16) < 4u * needed, outside = (surface.w >> 16) != 0u;
    if (!few && !outside) return true;
    const uint4 voted = bins_between(surface.w & 255u, (surface.w >> 8) & 255u);
    const uint wide = bits_of(voted);
    uint against = 0u;
    bool backed = !outside;
    [loop] for (int y = -2; y <= 2; ++y) [loop] for (int x = -3; x <= 3; ++x) {
        const int2 o = t + int2(x, y);
        if ((x == 0 && y == 0) || any(o < 0) || any(o >= tiles)) continue;
        const uint at = tile_at(uint2(o), false);
        if (few && abs(x) <= 1 && abs(y) <= 1 && 2u * bits_of(voted & u_surfaces.Load4(at + 16u)) >= wide) ++against;
        [branch] if (!backed) {
            const uint4 other = u_surfaces.Load4(at);
            backed = other.z != 0u && (other.w >> 16) == 0u && holds(other.z, surface.w & 255u) &&
                     length(asfloat(other.xy) - asfloat(surface.xy)) <= ALIKE;
        }
    }
    return backed && against < 2u;
}
// A tile inside a large plain part has no vote of its own: it takes the surface of the strongest tile near it. Its own
// camera bins still stand, so a wall seen in that tile stays with the camera.
[numthreads(8, 8, 1)]
void surface_fill(uint3 id : SV_DispatchThreadID) {
    const uint tile = tile_size();
    const int2 tiles = int2((uint2(width, height) + tile - 1u) / tile);
    if (any(int2(id.xy) >= tiles)) return;
    uint4 surface = u_surfaces.Load4(tile_at(id.xy, false));
    [branch] if (!stands(int2(id.xy), tiles, surface)) {
        float most = 0.0;
        surface = 0;
        [loop] for (int y = -2; y <= 2; ++y) [loop] for (int x = -2; x <= 2; ++x) {
            const int2 o = int2(id.xy) + int2(x, y);
            if (any(o < 0) || any(o >= tiles)) continue;
            const uint4 other = u_surfaces.Load4(tile_at(uint2(o), false));
            const float weight = float(other.z >> 16) / float(max(x * x + y * y, 1));
            if (weight > most && stands(o, tiles, other)) { most = weight; surface = other; }
        }
    }
    const uint at = tile_at(id.xy, true);
    u_surfaces.Store4(at, surface);
    u_surfaces.Store4(at + 16u, u_surfaces.Load4(tile_at(id.xy, false) + 16u));
}

// The motion of the surface pixel p lies on, where that surface disproved the camera.
bool surface_motion(uint2 p, float depth, float2 camera, out float2 motion) {
    motion = 0;
    const uint tile = tile_size();
    const uint2 here = p / tile;
    const uint at = tile_at(here, true);
    const uint3 surface = u_surfaces.Load3(at);
    [branch] if (surface.z == 0u) return false;
    const uint bin = depth_bin(depth);
    if (bin == 0u || !holds(surface.z, bin)) return false;
    if ((u_surfaces.Load(at + 16u + 4u * (bin >> 5)) >> (bin & 31u)) & 1u) return false;
    const float2 own = asfloat(surface.xy);
    const float apart = length(own - camera);
    if (apart < 1.0) return false;
    // Between the middles of the tiles, over the tiles that see the same surface move alike.
    const float2 middle = (float2(p) + 0.5) / float(tile) - 0.5;
    const int2 first = int2(floor(middle));
    const float2 f = middle - float2(first);
    const int2 tiles = int2((uint2(width, height) + tile - 1u) / tile);
    float total = 0.0;
    [unroll] for (int i = 0; i < 4; ++i) {
        const int2 o = first + int2(i & 1, i >> 1);
        if (any(o < 0) || any(o >= tiles)) continue;
        const uint3 other = u_surfaces.Load3(tile_at(uint2(o), true));
        const float2 v = asfloat(other.xy);
        if (!holds(other.z, bin) || length(v - own) > max(2.0, 0.25 * apart)) continue;
        const float weight = ((i & 1) != 0 ? f.x : 1.0 - f.x) * ((i >> 1) != 0 ? f.y : 1.0 - f.y);
        motion += weight * v;
        total += weight;
    }
    motion = total > 0.0 ? motion / total : own;
    return true;
}

)" R"(
// What pixel p follows where accept gave it no motion of its own (c: the camera's motion there). False: the camera.
bool follows_surface(uint2 p, float depth, float2 c, out float2 surface) {
    surface = 0;
    // Where the flow engine saw the place move with the camera (accept, 0.125), a surface does not take it away: floor and
    // rock beside a figure at the same distance have nothing else that speaks for them.
    const float4 told = t_observations[p];
    if (abs(told.w) == 0.125) return false;
    if (!surface_motion(p, depth, c, surface)) return false;
    // Its own measurement is the finer one where it says the same. A body does not move as one piece: where accept
    // found nothing against the measurement (or only waits for it to repeat), it may differ by half of what
    // parts the surface from the camera, on a plain part by a few pixels.
    const float apart = length(surface - c);
    const bool detail = told.w > 0.3 || any(told.xy != 0.0), fits = detail || abs(told.w) == 0.25;
    const float reach = !fits ? 1.5 + 0.1 * apart : detail ? 1.5 + 0.5 * apart : 1.5 + min(0.5 * apart, ALIKE);
    if ((flags & F_T3) && (!(flags & F_T3VALID) || mask_state(t_rvalid[p]) == 0u)) {
        const float2 measured = c + t_residual[p];
        if (finite2(measured) && length(measured - surface) <= reach) surface = measured;
    }
    return true;
}

// The votes come from the places with detail; the motion goes to the others, and nothing asked those whether it suits
// them. Still floor, plain background and a hanging cloth beside a moving figure took its motion on hundreds and
// thousands of honest votes, so no number of votes tells them from a held weapon (saved recordings, 2026-12-30). So
// the pictures are asked at the receiving places: up to 256 of them a tile, each compared with the last picture where the
// surface's motion puts it and where the camera's does. A distance (bin) at which the camera explains them better goes back to the
// camera in this tile. Where neither is better, as on a wholly plain part, the surface keeps it.
#define FIT_ALONE 8u  // places that a bin needs to speak for itself; bins with fewer are asked together
#define FIT_WORSE 18u // of 16: how much worse than the camera the surface may fit, and besides that
#define FIT_STEP 4u   // of 4096 a place: a quarter of one step of an 8-bit picture
groupshared uint fit_places[DEPTH_BINS], fit_surface[DEPTH_BINS], fit_camera[DEPTH_BINS];
bool fits_worse(uint places, uint surface, uint camera) { return places != 0u && 16u * surface > FIT_WORSE * camera + 16u * FIT_STEP * places; }
float brightness(Texture2D<float4> picture, float2 at) { return dot(picture.SampleLevel(s_lin, at / float2(width, height), 0).rgb, float3(0.299, 0.587, 0.114)); }
[numthreads(16, 16, 1)]
void surface_verify(uint3 id : SV_GroupThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    if (lane < DEPTH_BINS) fit_places[lane] = fit_surface[lane] = fit_camera[lane] = 0u;
    GroupMemoryBarrierWithGroupSync();
    const uint tile = tile_size(), at = tile_at(group.xy, true);
    const uint2 p = group.xy * tile + (id.xy * tile + tile / 2u) / 16u;
    // Only where the pixel really receives the surface's motion: not where accept gave it one of its own (main, tier 3).
    [branch] if (p.x < width && p.y < height && u_surfaces.Load(at + 8u) != 0u) {
        const float2 r = t_residual[p];
        const bool own = mask_state(t_rvalid[p]) == 0u && t_mask[p] > 0.0 && finite2(r) && length(r * t_mask[p]) >= snap_px;
        const float depth = t_depth[p];
        float2 c, v; bool off;
        [branch] if (!own && reproject(p.x, p.y, depth, c, off) && !off) {
            [branch] if (follows_surface(p, depth, c, v)) {
                const float2 here = float2(p) + 0.5 - jitter_cur, there = here + v;
                if (all(there >= 0.0) && there.x <= float(width) && there.y <= float(height)) {
                    float surface = 0, camera = 0;
                    [unroll] for (int j = -1; j <= 1; ++j) [unroll] for (int i = -1; i <= 1; ++i) {
                        const float2 o = float2(i, j);
                        const float now = brightness(t_now, here + o);
                        surface += abs(now - brightness(t_before, there + o));
                        camera += abs(now - brightness(t_before, here + c + o));
                    }
                    const uint bin = depth_bin(depth);
                    InterlockedAdd(fit_places[bin], 1u);
                    InterlockedAdd(fit_surface[bin], uint(round(min(surface / 9.0, 1.0) * 4096.0)));
                    InterlockedAdd(fit_camera[bin], uint(round(min(camera / 9.0, 1.0) * 4096.0)));
                }
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane != 0u) return;
    uint few_places = 0u, few_surface = 0u, few_camera = 0u;
    uint back[4] = {0u, 0u, 0u, 0u}, few[4] = {0u, 0u, 0u, 0u};
    [loop] for (uint b = 1u; b < DEPTH_BINS; ++b) {
        if (fit_places[b] == 0u) continue;
        const uint bit = 1u << (b & 31u);
        if (fit_places[b] >= FIT_ALONE) { if (fits_worse(fit_places[b], fit_surface[b], fit_camera[b])) back[b >> 5] |= bit; }
        else { few[b >> 5] |= bit; few_places += fit_places[b]; few_surface += fit_surface[b]; few_camera += fit_camera[b]; }
    }
    const bool together = fits_worse(few_places, few_surface, few_camera);
    uint4 bins = uint4(back[0], back[1], back[2], back[3]);
    if (together) bins |= uint4(few[0], few[1], few[2], few[3]);
    if (any(bins != 0u)) u_surfaces.Store4(at + 16u, u_surfaces.Load4(at + 16u) | bins);
}
#endif

)" R"(
#ifdef VERIFIED_STILLNESS
// Measure's direct and recovered movers keep their own answer. A null
// decisions texture never qualifies a measured estimate for suppression.
bool measured_background(uint2 ep) {
    const uint why = uint(t_estimated_decisions[ep].z + 0.5) & 15u;
    return why == 2u || why == 3u || why == 7u;
}
float region_weight(uint2 at) {
    return asfloat(u_background.Load((3u + at.y * 4u + at.x) * 4u));
}
float2 steady_motion(uint2 p, float2 v) {
    [branch] if (u_background.Load(0) == 0u) return v;
    const float2 dominant = asfloat(u_background.Load2(4));
    const float support = (1.0 - smoothstep(0.13, 0.30, length(v - dominant))) *
                          (1.0 - smoothstep(0.8, 1.0, length(v)));
    if (support == 0.0) return v;
    const float2 margin = float2(0.03, 0.07);
    const float2 uv = (float2(p) + 0.5) / float2(width, height);
    if (any(uv < margin) || any(uv > 1.0 - margin)) return v;
    const float2 region = clamp((uv - margin) / (1.0 - 2.0 * margin) * float2(4, 2) - 0.5,
                                0.0, float2(3, 1));
    const uint2 a = uint2(region), b = min(a + 1, uint2(3, 1));
    const float2 f = frac(region);
    const float weight = lerp(lerp(region_weight(a), region_weight(uint2(b.x, a.y)), f.x),
                              lerp(region_weight(uint2(a.x, b.y)), region_weight(b), f.x), f.y);
    return v * (1.0 - weight * support);
}

groupshared float2 background_vectors[64];
groupshared uint background_count, picture_still;
[numthreads(64, 1, 1)]
void still_background(uint lane : SV_GroupIndex) {
    if (lane == 0) {
        background_count = 0;
        picture_still = 0;
        u_background.Store(0, 0);
        float4 sorted[8];
        uint count = 0;
        [unroll] for (uint i = 0; i < 8; ++i) {
            float4 v = t_still[uint2(i % 4, i / 4)];
            const bool known = all(abs(v) < 100.0);
            const float weight = known
                ? (1.0 - smoothstep(0.05, 0.105, max(length(v.xy), length(v.zw)))) *
                  (1.0 - smoothstep(0.035, 0.085, length(v.xy - v.zw)))
                : 0.0;
            u_background.Store((3u + i) * 4u, asuint(weight));
            if (known) {
                // Independent component medians, as in the picture fit.
                for (uint j = 0; j < count; ++j) {
                    const float4 lower = min(sorted[j], v);
                    v = max(sorted[j], v);
                    sorted[j] = lower;
                }
                sorted[count++] = v;
            }
        }
        if (count >= 5) {
            const float4 scene = (sorted[(count - 1) / 2] + sorted[count / 2]) * 0.5;
            picture_still = max(length(scene.xy), length(scene.zw)) <= 0.075;
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (picture_still == 0u) return;
    const uint2 grid = sample == 0u ? uint2(width, height) : sample_size();
    const float2 uv = float2(0.12, 0.15) + (float2(lane % 8, lane / 8) + 0.5) * float2(0.66, 0.63) / 8.0;
    const uint2 q = uint2(uv * float2(grid)), p = source_at(q);
    float2 v = 0;
    bool valid = false;
    if (all(p < uint2(width, height))) {
        if (flags & F_EST) {
            const bool folded = (flags & F_ESTFOLD) != 0u;
            const uint2 ep = folded ? q : p;
            v = t_est[ep] * (folded ? float2(sample_step()) : float2(1, 1));
            valid = measured_background(ep) && (!(flags & F_ESTMASK) || mask_state(t_estvalid[ep]) == 0u);
        } else if (flags & F_T2) {
            bool offscreen;
            valid = reproject(p.x, p.y, t_depth[p], v, offscreen) && !offscreen;
        }
    }
    valid = valid && finite2(v) && all(abs(v) < 100.0);
    if (valid) InterlockedAdd(background_count, 1);
    background_vectors[lane] = valid ? v : float2(1000, 1000);
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint size = 2; size <= 64; size *= 2) {
        for (uint step = size / 2; step > 0; step /= 2) {
            const uint peer = lane ^ step;
            const float2 a = background_vectors[lane], b = background_vectors[peer];
            GroupMemoryBarrierWithGroupSync();
            background_vectors[lane] = ((lane & size) == 0) == (lane < peer) ? min(a, b) : max(a, b);
            GroupMemoryBarrierWithGroupSync();
        }
    }
    if (lane == 0 && background_count >= 16) {
        const float2 v = (background_vectors[(background_count - 1) / 2] + background_vectors[background_count / 2]) * 0.5;
        if (length(v) < 1.0) {
            u_background.Store2(4, asuint(v));
            u_background.Store(0, 1);
        }
    }
}
#endif

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    // p: the full-size pixel decided (every input is read there); q: where its result is written.
    uint2 p = id.xy, q = id.xy;
    if (sample != 0u) {
        if (any(id.xy >= sample_size())) return;
        p = source_at(q);
    }
    if (p.x >= width || p.y >= height) return;
    float2 o = 0;
    uint prov = PROV_INVALID;

    // ---- Tier 1 (motion_arbiter.cpp:150-164)
    if (flags & F_T1) {
        uint ms = (flags & F_T1MASK) ? mask_state(t_evalid[p]) : 0u;
        if (ms == 2u) stat(7);
        if (ms == 0u) {
            float2 e = t_engine[p];
            if (finite2(e)) {
                u_xy[q] = e;
                u_prov[q] = (flags & F_T1EST) ? PROV_ESTIMATED : PROV_ENGINE;
                stat(0);
                return;
            }
            stat(7);
        }
    }

    // ---- Measured total motion behind tier 1 (EstimatedInput): where tier 1 gave nothing here.
    // Counter 8 is its own, so the game's vectors and measured ones are never added together.
    if (flags & F_EST) {
        const bool est_fold = (flags & F_ESTFOLD) != 0u && sample != 0u;
        const uint2 ep = est_fold ? q : p;
        uint ms = (flags & F_ESTMASK) ? mask_state(t_estvalid[ep]) : 0u;
        if (ms == 2u) stat(7);
        if (ms == 0u) {
            float2 e = t_est[ep];
            // Folded pixels to the full-size pixels every other tier and the output are in.
            if (est_fold) e *= float2(sample_step());
            if (finite2(e)) {
#ifdef VERIFIED_STILLNESS
                if (measured_background(ep)) e = steady_motion(p, e);
#endif
                u_xy[q] = e;
                u_prov[q] = PROV_ESTIMATED;
                stat(8);
                return;
            }
            stat(7);
        }
    }

    // ---- Tier 2 (166-175)
    bool have_cam = false, offscreen = false;
    float2 c = 0;
    if (flags & F_T2) {
        have_cam = reproject(p.x, p.y, t_depth[p], c, offscreen);
        if (!have_cam) stat(7);
    }
    if (!have_cam) {
        u_xy[q] = 0;
        u_prov[q] = PROV_INVALID;
        stat(6);
        return;
    }

    // ---- Tier 3 (177-198) with shape_residual (42-59)
    float2 r = 0;
    bool have_res = false, filtered = false;
    if (flags & F_T3) {
        uint vs = (flags & F_T3VALID) ? mask_state(t_rvalid[p]) : 0u;
        if (vs == 2u) stat(7);
        bool rvalid = vs == 0u;
        float m = (flags & F_T3MASK) ? t_mask[p] : 1.0;
        if (rvalid && finite1(m) && m >= 0.0 && m <= 1.0) {
            if (m > 0.0) {
                float2 rr = t_residual[p];
                if (finite2(rr)) {
                    r = rr * m;
                    float mag = sqrt(r.x * r.x + r.y * r.y);
                    if (mag < snap_px) {
                        if (mag != 0.0) filtered = true;
                        r = 0;
                        stat(3);
                        have_res = false;
                    } else {
                        if (mag > max_px) {
                            float k = max_px / mag;
                            r *= k;
                            stat(4);
                            filtered = true;
                        }
                        have_res = true;
                    }
                } else {
                    stat(7);
                }
            }
        } else if (rvalid) {
            stat(7);
        }
    }

#ifdef SURFACE_MOTION
    [branch] if (!have_res) {
        float2 surface;
        if (follows_surface(p, t_depth[p], c, surface)) {
            u_xy[q] = surface;
            u_prov[q] = PROV_ESTIMATED;
            stat(8u);
            return;
        }
    }
#endif
    o = c + r;
#ifdef VERIFIED_STILLNESS
    if (!have_res && !offscreen) o = steady_motion(p, o);
#endif
    prov = have_res ? PROV_CAMERA_RESIDUAL : PROV_CAMERA;
    if (filtered) prov |= PROV_F_FILTERED;
    if (offscreen) { prov |= PROV_F_OFFSCREEN; stat(5); }
    stat(1);
    if (have_res) stat(2);
    u_xy[q] = o;
    u_prov[q] = prov;
}

// DeriveResidual (motion_arbiter.cpp:99-122): residual = raw_flow - V_cam - (jitter_prev - jitter_cur);
// valid = 1 where the camera vector exists, the raw flow is finite and (flag F_T3VALID)
// the supplied raw validity t_rvalid is in the mask domain's valid range; else 0 with residual 0.
// Inputs: t_residual = RAW flow (RG32), t_depth, optional t_rvalid; outputs u_xy = residual, u_valid.
[numthreads(8, 8, 1)]
void derive_residual(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) return;
    uint2 p = id.xy;
    float2 jd = jitter_prev - jitter_cur;
    float2 f = t_residual[p];
    float2 c = 0; bool off = false;
    bool rv_ok = (flags & F_T3VALID) ? (mask_state(t_rvalid[p]) == 0u) : true;
    bool ok = rv_ok && finite2(jd) && reproject(p.x, p.y, t_depth[p], c, off) && finite2(f);
    u_xy[p] = ok ? f - c - jd : float2(0, 0);
    u_valid[p] = ok ? 1.0 : 0.0;
}
)";

struct Constants {
    float inv_vp_cur[16];
    float vp_prev[16];
    float jitter[2];
    float depth_clear, snap_px, max_px;
    uint32_t width, height, flags;
    float jitter_prev[2];
    uint32_t sample, out_size;
};
static_assert(sizeof(Constants) == 44 * 4, "root constant size");

bool create_dummy(ID3D12Device* dev, DXGI_FORMAT fmt, ComPtr<ID3D12Resource>& out)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = 1;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    return SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                                                  IID_PPV_ARGS(&out)));
}

} // namespace

bool Arbiter::Init(ID3D12Device* device, uint32_t max_frames_in_flight, Passes passes)
{
    if (!device || max_frames_in_flight == 0) return false;
    device_ = device;
    slots_ = max_frames_in_flight;

    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = kSrvs;
    ranges[0].BaseShaderRegister = 0;
    ranges[0].OffsetInDescriptorsFromTableStart = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = kUavs;
    ranges[1].BaseShaderRegister = 0;
    ranges[1].OffsetInDescriptorsFromTableStart = kSrvs;
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable.NumDescriptorRanges = 2;
    params[0].DescriptorTable.pDescriptorRanges = ranges;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants.Num32BitValues = sizeof(Constants) / 4;
    params[1].Constants.ShaderRegister = 0;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rs{};
    rs.NumParameters = 2;
    rs.pParameters = params;
    D3D12_STATIC_SAMPLER_DESC linear{}; // surface_verify only
    linear.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    linear.AddressU = linear.AddressV = linear.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    linear.MaxLOD = D3D12_FLOAT32_MAX;
    linear.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rs.NumStaticSamplers = 1;
    rs.pStaticSamplers = &linear;
    ComPtr<ID3DBlob> sig, err;
    if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) return false;
    if (FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&root_))))
        return false;

    // Keep ordinary camera, engine-motion and residual derivation shaders small.
    // A uniform branch still made the software driver's ordinary path compile
    // and schedule everything the other paths need on first dispatch.
    auto make_pipeline = [&](const char* entry, const D3D_SHADER_MACRO* defines, ComPtr<ID3D12PipelineState>& pipeline) {
        ComPtr<ID3DBlob> code, errors;
        constexpr UINT compile_flags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS;
        if (FAILED(::na::shader_cache::Compile(kSource, sizeof(kSource) - 1, "motion_arbiter.hlsl", defines, nullptr,
                              entry, "cs_5_0", compile_flags, 0, &code, &errors))) return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root_.Get();
        desc.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        return SUCCEEDED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline)));
    };
    if (!make_pipeline("derive_residual", nullptr, pso_derive_)) return false;
    if (passes == Passes::All) {
        if (!make_pipeline("main", nullptr, pso_)) return false;
        const D3D_SHADER_MACRO verified[]{{"SURFACE_MOTION", "1"}, {nullptr, nullptr}};
        if (make_pipeline("surface_votes", verified, pso_surface_votes_) && make_pipeline("surface_fill", verified, pso_surface_fill_))
            make_pipeline("main", verified, pso_surfaces_); // optional; base arbitration remains available
        if (pso_surfaces_) make_pipeline("surface_verify", verified, pso_surface_verify_); // optional: without it a surface is not checked where it lands
        const D3D_SHADER_MACRO still[]{{"VERIFIED_STILLNESS", "1"}, {nullptr, nullptr}};
        const D3D_SHADER_MACRO both[]{{"VERIFIED_STILLNESS", "1"}, {"SURFACE_MOTION", "1"}, {nullptr, nullptr}};
        if (make_pipeline("still_background", still, pso_still_background_) &&
            make_pipeline("main", still, pso_still_) && pso_surfaces_)
            make_pipeline("main", both, pso_still_surfaces_);
    }

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kDescriptors * slots_;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap_)))) return false;
    stride_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    if (!create_dummy(device, DXGI_FORMAT_R32_FLOAT, dummy_) || !create_dummy(device, DXGI_FORMAT_R32G32_FLOAT, dummy2_))
        return false;
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = 1; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R32_FLOAT; d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                   nullptr, IID_PPV_ARGS(&dummy_uav_))))
            return false;
    }
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 32;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                               nullptr, IID_PPV_ARGS(&dummy_stats_))))
        return false;
    if (pso_still_ && pso_still_background_) {
        bd.Width = 48ull * slots_;
        device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                        nullptr, IID_PPV_ARGS(&still_background_));
    }
    if (pso_surfaces_) {
        // A clear buffer means "no surface": nothing but the vote pass writes it, and main reads it only after that pass.
        bd.Width = surface::kBytes * slots_;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                   nullptr, IID_PPV_ARGS(&surfaces_)))) {
            pso_surfaces_.Reset();
            pso_still_surfaces_.Reset();
        }
    }
    bd.Width = 256;
    bd.Flags = D3D12_RESOURCE_FLAG_NONE;
    return SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                     nullptr, IID_PPV_ARGS(&dummy_fix_)));
}

void Arbiter::fix_srv(D3D12_CPU_DESCRIPTOR_HANDLE h, ID3D12Resource* fix)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = DXGI_FORMAT_R32_TYPELESS;
    d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Buffer.NumElements = 64;
    d.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    device_->CreateShaderResourceView(fix ? fix : dummy_fix_.Get(), &d, h);
}

bool Arbiter::Dispatch(ID3D12GraphicsCommandList* list, const Inputs& in, const Outputs& out, uint32_t frame_slot,
                       RecordedSuppliers* suppliers)
{
    if (!list || !pso_ || !out.xy || !out.provenance || out.width == 0 || out.height == 0 || frame_slot >= slots_)
        return false;
    if (!ValidateConfig(in.config)) return false;
    const bool sampled = out.block_x > 1 || out.block_y > 1;
    const uint32_t src_w = sampled && out.source_width ? out.source_width : out.width;
    const uint32_t src_h = sampled && out.source_height ? out.source_height : out.height;
    if (sampled && (out.block_x == 0 || out.block_y == 0 || out.block_x > 255 || out.block_y > 255 || out.pick_x >= out.block_x ||
                    out.pick_y >= out.block_y || out.width > 0xffffu || out.height > 0xffffu ||
                    (out.width - 1) * out.block_x + out.pick_x >= src_w || (out.height - 1) * out.block_y + out.pick_y >= src_h))
        return false;
    // Extent checks mirror field_ok(): a tier whose extent mismatches is rejected as a whole. The
    // inputs are the full-size picture's, also when the output is sampled.
    auto extent_ok = [&](ID3D12Resource* r) {
        if (!r) return false;
        D3D12_RESOURCE_DESC d = r->GetDesc();
        return d.Width == src_w && d.Height == src_h;
    };
    uint32_t flags = 0;
    bool use1 = in.tier1_valid_flag && extent_ok(in.tier1_motion) && (!in.tier1_valid || extent_ok(in.tier1_valid));
    const bool est_fold = sampled && in.estimated_folded;
    auto est_extent_ok = [&](ID3D12Resource* r) {
        if (!est_fold) return extent_ok(r);
        if (!r) return false;
        D3D12_RESOURCE_DESC d = r->GetDesc();
        return d.Width == out.width && d.Height == out.height;
    };
    bool use_est = in.estimated_valid_flag && est_extent_ok(in.estimated_motion) && (!in.estimated_valid || est_extent_ok(in.estimated_valid));
    bool use2 = in.tier2_valid_flag && extent_ok(in.depth);
    bool use3 = in.tier3_valid_flag && extent_ok(in.tier3_residual) && (!in.tier3_mask || extent_ok(in.tier3_mask)) &&
                (!in.tier3_valid || extent_ok(in.tier3_valid));
    if (use_est) flags |= 512u;
    if (use_est && in.estimated_valid) flags |= 1024u;
    if (use_est && est_fold) flags |= 2048u;
    if (use1) flags |= 1u;
    if (use1 && in.tier1_valid) flags |= 2u;
    if (use2) flags |= 4u;
    const bool residual = use3 && !(use2 && in.prefer_camera_without_residual);
    if (residual) flags |= 8u;
    if (residual && in.tier3_mask) flags |= 16u;
    if (residual && in.tier3_valid) flags |= 32u;
    // Off (2026-12-31): spreading one motion over a 160 pixel tile moved still ground in whole squares, 148,187 pixels in one
    // saved recording against 827 without it. A pixel now moves by itself only on its own pictures' word.
    constexpr bool own_surfaces = false;
    const bool still = in.still_regions && still_background_ && (own_surfaces ? pso_still_surfaces_ : pso_still_) &&
                       (use_est ? in.measured_decisions != nullptr : use2);
    if (out.stats) flags |= 64u;
    if (use2 && in.fix) flags |= 128u;
    if (use1 && in.tier1_source == Tier1Source::Estimated) flags |= 256u; // label and counter only
    // Whole-tier rejections are counted by the caller-visible stats exactly
    // like the CPU (motion_arbiter.cpp:138-140): add width*height per rejected tier.
    uint32_t whole_rejects = 0;
    if (in.tier1_valid_flag && !use1) ++whole_rejects;
    if (in.estimated_valid_flag && !use_est) ++whole_rejects;
    if (in.tier2_valid_flag && !use2) ++whole_rejects;
    if (in.tier3_valid_flag && !use3) ++whole_rejects;

    uint32_t base = frame_slot * kDescriptors;
    auto cpu = [&](uint32_t i) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = heap_->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(base + i) * stride_;
        return h;
    };
    auto srv = [&](uint32_t i, ID3D12Resource* r, DXGI_FORMAT fmt, ID3D12Resource* fallback) {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = fmt;
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(r ? r : fallback, &d, cpu(i));
    };
    srv(0, use1 ? in.tier1_motion : nullptr, DXGI_FORMAT_R32G32_FLOAT, dummy2_.Get());
    srv(1, use1 ? in.tier1_valid : nullptr, DXGI_FORMAT_R32_FLOAT, dummy_.Get());
    srv(2, use2 ? in.depth : nullptr, DXGI_FORMAT_R32_FLOAT, dummy_.Get());
    srv(3, use3 ? in.tier3_residual : nullptr, DXGI_FORMAT_R32G32_FLOAT, dummy2_.Get());
    srv(4, use3 ? in.tier3_mask : nullptr, DXGI_FORMAT_R32_FLOAT, dummy_.Get());
    srv(5, use3 ? in.tier3_valid : nullptr, DXGI_FORMAT_R32_FLOAT, dummy_.Get());
    fix_srv(cpu(6), (flags & 128u) ? in.fix : nullptr);
    srv(7, use_est ? in.estimated_motion : nullptr, DXGI_FORMAT_R32G32_FLOAT, dummy2_.Get());
    srv(8, use_est ? in.estimated_valid : nullptr, DXGI_FORMAT_R32_FLOAT, dummy_.Get());
    srv(9, own_surfaces && extent_ok(in.pair_observations) ? in.pair_observations : nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr);
    srv(10, still ? in.still_regions : nullptr, DXGI_FORMAT_R32G32B32A32_FLOAT, nullptr);
    srv(11, still && use_est ? in.measured_decisions : nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr);
    const bool verify = own_surfaces && pso_surface_verify_ && extent_ok(in.pair_current) && extent_ok(in.pair_previous);
    const DXGI_FORMAT pair_format = verify ? in.pair_current->GetDesc().Format : DXGI_FORMAT_R8G8B8A8_UNORM; // both pictures are made alike
    srv(12, verify ? in.pair_current : nullptr, pair_format, nullptr);
    srv(13, verify ? in.pair_previous : nullptr, pair_format, nullptr);
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
        d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        d.Format = DXGI_FORMAT_R32G32_FLOAT;
        device_->CreateUnorderedAccessView(out.xy, nullptr, &d, cpu(kSrvs + 0));
        d.Format = DXGI_FORMAT_R8_UINT;
        device_->CreateUnorderedAccessView(out.provenance, nullptr, &d, cpu(kSrvs + 1));
        D3D12_UNORDERED_ACCESS_VIEW_DESC b{};
        b.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        b.Format = DXGI_FORMAT_R32_TYPELESS;
        // The ninth counter (measured motion behind tier 1) exists where the caller's buffer holds it;
        // a 32-byte buffer keeps its eight, and a write past the view is dropped by the device.
        b.Buffer.NumElements = out.stats && out.stats->GetDesc().Width >= 4u * kStatCounters ? kStatCounters : 8;
        b.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device_->CreateUnorderedAccessView(out.stats ? out.stats : dummy_stats_.Get(), nullptr, &b, cpu(kSrvs + 2));
        d.Format = DXGI_FORMAT_R32_FLOAT;
        device_->CreateUnorderedAccessView(dummy_uav_.Get(), nullptr, &d, cpu(kSrvs + 3)); // u3 unused by main
        b.Buffer.FirstElement = still ? 12u * frame_slot : 0u;
        b.Buffer.NumElements = still ? 12u : 8u;
        device_->CreateUnorderedAccessView(still ? still_background_.Get() : dummy_stats_.Get(), nullptr, &b, cpu(kSrvs + 4));
        b.Buffer.FirstElement = own_surfaces ? uint64_t(surface::kBytes / 4) * frame_slot : 0u;
        b.Buffer.NumElements = own_surfaces ? surface::kBytes / 4 : 8u;
        device_->CreateUnorderedAccessView(own_surfaces ? surfaces_.Get() : dummy_stats_.Get(), nullptr, &b, cpu(kSrvs + 5));
    }

    Constants c{};
    std::memcpy(c.inv_vp_cur, in.inv_view_proj_current.m, sizeof(c.inv_vp_cur));
    std::memcpy(c.vp_prev, in.view_proj_previous.m, sizeof(c.vp_prev));
    c.jitter[0] = in.jitter_current_px[0];
    c.jitter[1] = in.jitter_current_px[1];
    c.depth_clear = in.depth_clear;
    c.snap_px = in.config.residual_snap_px;
    c.max_px = in.config.residual_max_px;
    c.width = src_w;
    c.height = src_h;
    c.flags = flags;
    if (sampled) {
        c.sample = out.block_x | (out.block_y << 8) | (out.pick_x << 16) | (out.pick_y << 24);
        c.out_size = out.width | (out.height << 16);
    }

    ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(root_.Get());
    D3D12_GPU_DESCRIPTOR_HANDLE g = heap_->GetGPUDescriptorHandleForHeapStart();
    g.ptr += static_cast<UINT64>(base) * stride_;
    list->SetComputeRootDescriptorTable(0, g);
    list->SetComputeRoot32BitConstants(1, sizeof(Constants) / 4, &c, 0);
    if (own_surfaces) {
        D3D12_RESOURCE_BARRIER order{};
        order.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        order.UAV.pResource = surfaces_.Get();
        const uint32_t tile = surface::TileSize(src_w, src_h);
        const uint32_t columns = (src_w + tile - 1) / tile, rows = (src_h + tile - 1) / tile;
        list->SetPipelineState(pso_surface_votes_.Get());
        list->Dispatch(columns, rows, 1);
        list->ResourceBarrier(1, &order);
        list->SetPipelineState(pso_surface_fill_.Get());
        list->Dispatch((columns + 7) / 8, (rows + 7) / 8, 1);
        list->ResourceBarrier(1, &order);
        if (verify) {
            list->SetPipelineState(pso_surface_verify_.Get());
            list->Dispatch(columns, rows, 1);
            list->ResourceBarrier(1, &order);
        }
    }
    if (still) {
        D3D12_RESOURCE_BARRIER order{};
        order.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        order.UAV.pResource = still_background_.Get();
        list->ResourceBarrier(1, &order);
        list->SetPipelineState(pso_still_background_.Get());
        list->Dispatch(1, 1, 1);
        list->ResourceBarrier(1, &order);
    }
    list->SetPipelineState(still ? (own_surfaces ? pso_still_surfaces_.Get() : pso_still_.Get())
                                : (own_surfaces ? pso_surfaces_.Get() : pso_.Get()));
    list->Dispatch((out.width + 7) / 8, (out.height + 7) / 8, 1);
    // Whole-tier rejections are known on the CPU side (extent checks) and are
    // added by DecodeStats, exactly like motion_arbiter.cpp:138-140.
    whole_rejects_last_ = whole_rejects * static_cast<uint64_t>(out.width) * out.height;
    tier1_source_last_ = in.tier1_source;
    if (suppliers) *suppliers = {use_est, use2 && use3};
    return true;
}

bool Arbiter::DispatchDeriveResidual(ID3D12GraphicsCommandList* list, ID3D12Resource* raw_flow, ID3D12Resource* depth,
                                     const Inputs& camera, const float jitter_previous_px[2], ID3D12Resource* residual_out,
                                     ID3D12Resource* valid_out, uint32_t width, uint32_t height, uint32_t frame_slot,
                                     ID3D12Resource* raw_valid,
                                     Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>* recording_heap)
{
    if (!list || !pso_derive_ || !raw_flow || !depth || !residual_out || !valid_out || !jitter_previous_px ||
        width == 0 || height == 0 || frame_slot >= slots_ || !camera.tier2_valid_flag)
        return false;
    auto extent_ok = [&](ID3D12Resource* r) {
        D3D12_RESOURCE_DESC d = r->GetDesc();
        return d.Width == width && d.Height == height;
    };
    if (!extent_ok(raw_flow) || !extent_ok(depth) || !extent_ok(residual_out) || !extent_ok(valid_out)) return false;
    if (raw_valid && !extent_ok(raw_valid)) return false;

    // Optional recording-owned storage: old executable lists retain their
    // descriptors; the caller reuses this heap only after that lease retires.
    if(recording_heap && !*recording_heap){const auto hd=heap_->GetDesc();
        if(FAILED(device_->CreateDescriptorHeap(&hd,IID_PPV_ARGS(recording_heap->ReleaseAndGetAddressOf()))))return false;}
    auto* selected_heap=recording_heap?recording_heap->Get():heap_.Get();
    uint32_t base = frame_slot * kDescriptors;
    auto cpu = [&](uint32_t i) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = selected_heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(base + i) * stride_;
        return h;
    };
    auto srv = [&](uint32_t i, ID3D12Resource* r, DXGI_FORMAT fmt) {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = fmt;
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(r, &d, cpu(i));
    };
    srv(0, dummy2_.Get(), DXGI_FORMAT_R32G32_FLOAT);
    srv(1, dummy_.Get(), DXGI_FORMAT_R32_FLOAT);
    srv(2, depth, DXGI_FORMAT_R32_FLOAT);
    srv(3, raw_flow, DXGI_FORMAT_R32G32_FLOAT);
    srv(4, dummy_.Get(), DXGI_FORMAT_R32_FLOAT);
    srv(5, raw_valid ? raw_valid : dummy_.Get(), DXGI_FORMAT_R32_FLOAT);
    fix_srv(cpu(6), camera.fix);
    srv(7, dummy2_.Get(), DXGI_FORMAT_R32G32_FLOAT);
    srv(8, dummy_.Get(), DXGI_FORMAT_R32_FLOAT);
    for (uint32_t i = 9; i < kSrvs; ++i) srv(i, nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT); // unused by derive_residual
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    d.Format = DXGI_FORMAT_R32G32_FLOAT;
    device_->CreateUnorderedAccessView(residual_out, nullptr, &d, cpu(kSrvs + 0));
    d.Format = DXGI_FORMAT_R8_UINT;
    // u1 (provenance) is unused by derive_residual; bind a dummy typed UAV.
    d.Format = DXGI_FORMAT_R32_FLOAT;
    device_->CreateUnorderedAccessView(dummy_uav_.Get(), nullptr, &d, cpu(kSrvs + 1));
    D3D12_UNORDERED_ACCESS_VIEW_DESC b{};
    b.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    b.Format = DXGI_FORMAT_R32_TYPELESS;
    b.Buffer.NumElements = 8;
    b.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    device_->CreateUnorderedAccessView(dummy_stats_.Get(), nullptr, &b, cpu(kSrvs + 2));
    for (uint32_t i = 4; i < kUavs; ++i) device_->CreateUnorderedAccessView(dummy_stats_.Get(), nullptr, &b, cpu(kSrvs + i)); // unused
    d.Format = DXGI_FORMAT_R32_FLOAT;
    device_->CreateUnorderedAccessView(valid_out, nullptr, &d, cpu(kSrvs + 3));

    Constants c{};
    std::memcpy(c.inv_vp_cur, camera.inv_view_proj_current.m, sizeof(c.inv_vp_cur));
    std::memcpy(c.vp_prev, camera.view_proj_previous.m, sizeof(c.vp_prev));
    c.jitter[0] = camera.jitter_current_px[0];
    c.jitter[1] = camera.jitter_current_px[1];
    c.jitter_prev[0] = jitter_previous_px[0];
    c.jitter_prev[1] = jitter_previous_px[1];
    c.depth_clear = camera.depth_clear;
    c.snap_px = 0.f;
    c.max_px = 0.f;
    c.width = width;
    c.height = height;
    c.flags = 4u | (raw_valid ? 32u : 0u) | (camera.fix ? 128u : 0u); // tier 2 (+ raw validity, + M3 correction)
    ID3D12DescriptorHeap* heaps[] = {selected_heap};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(root_.Get());
    list->SetPipelineState(pso_derive_.Get());
    D3D12_GPU_DESCRIPTOR_HANDLE g = selected_heap->GetGPUDescriptorHandleForHeapStart();
    g.ptr += static_cast<UINT64>(base) * stride_;
    list->SetComputeRootDescriptorTable(0, g);
    list->SetComputeRoot32BitConstants(1, sizeof(Constants) / 4, &c, 0);
    list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
    return true;
}

Stats Arbiter::DecodeStats(const uint32_t* counters, uint32_t count) const
{
    Stats s{};
    // Counter 0 is "tier 1 taken"; whose field that was decides which total it joins.
    if (tier1_source_last_ == Tier1Source::Estimated) s.pixels_estimated = counters[STAT_ENGINE];
    else s.pixels_engine = counters[STAT_ENGINE];
    if (count > STAT_ESTIMATED_BEHIND) s.pixels_estimated += counters[STAT_ESTIMATED_BEHIND];
    s.pixels_camera = counters[STAT_CAMERA];
    s.pixels_residual_added = counters[STAT_RESIDUAL_ADDED];
    s.pixels_residual_snapped = counters[STAT_RESIDUAL_SNAPPED];
    s.pixels_residual_clamped = counters[STAT_RESIDUAL_CLAMPED];
    s.pixels_offscreen = counters[STAT_OFFSCREEN];
    s.pixels_invalid = counters[STAT_INVALID];
    s.pixels_rejected = counters[STAT_REJECTED] + whole_rejects_last_;
    if (s.pixels_engine) s.tier_used = Tier::EngineDxil;
    else if (s.pixels_estimated) s.tier_used = Tier::EstimatedTotal;
    else if (s.pixels_residual_added) s.tier_used = Tier::ResidualOpticalFlow;
    else if (s.pixels_camera) s.tier_used = Tier::CameraReprojection;
    else s.tier_used = Tier::None;
    return s;
}

} // namespace na::motion::gpu
