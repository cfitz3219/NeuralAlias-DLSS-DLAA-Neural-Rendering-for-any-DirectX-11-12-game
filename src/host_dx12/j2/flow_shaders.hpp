#pragma once
// AMD-path scene encode / image-consistency acceptance. Kept in step with j2_flow.cpp's kShader
// (the Anno-run gates: jitter-stabilised encode fe8ea3e, temporal agreement 5c5fb0d/319e2ae,
// ratio image check 8ca89a6, snap 0.5 px aa798b6), with AMD's whole-frame scene-change
// rejection (has_cost 2). NeuralAlias code, not a new optical-flow solver.
//
// `measure`, `cut_state` and `cut_show` are the camera-free path (2026-11-16): the pair's TOTAL
// motion measured on the two pictures, and what a scene cut does to the picture shown. `accept`
// and its gates are the residual path against a camera and are not changed by them.
// `fit_sample`, `fit_accum` and `fit_solve` (2026-11-17) fit the screen's own motion for `measure`
// to follow where the pictures cannot measure (core/screen_motion.hpp, VARIANT motion/screen-fit).
namespace na::j2 {
inline const char kFlowShader[] = R"(
Texture2D<float4> t_color : register(t0);
Texture2D<float2> t_raw   : register(t1);
Texture2D<float2> t_res   : register(t2);
Texture2D<float>  t_valid : register(t3);
Texture2D<uint>   t_cost  : register(t4);
Texture2D<float4> t_cur   : register(t5);
Texture2D<float4> t_prev  : register(t6);
Texture2D<float4> t_hist  : register(t7); // previous pair: xy residual candidate, z agreeing pairs so far
ByteAddressBuffer t_camera : register(t8); // accept only: decision from camera_fit_gpu.hpp
Texture2D<float4> t_prior_raster : register(t9); // raw RGB and quantised depth from the preceding frame
Texture2D<float> t_expansion : register(t10); // 0.5 marks a valid separated far layer
Texture2D<float4> t_tiles : register(t11); // accept only: refine_tiles' answers, one texel per 8 x 8 tile
RWTexture2D<float4> u_enc : register(u0);
RWTexture2D<float>  u_mask : register(u1);
RWByteAddressBuffer u_cnt : register(u2);
RWTexture2D<float4> u_hist : register(u3);
SamplerState s_lin : register(s0);
cbuffer C : register(b0) {
    uint w, h, ew, eh;
    uint mode, block, has_cost, cost_max;
    uint cnt_off, gw, gh; float image_ratio;
    float snap_px, image_margin, image_abs, texture_min;
    uint have_hist, agree_min; float dj_x, dj_y; // dj: this pair's stabilisation jitter delta (current - previous)
    float agree_px, agree_cos, jitter_x, jitter_y;
    float history_dx,history_dy; uint frame_now, frame_reset; // cut_state: this frame; the newest frame submitted with a DLSS reset
};
float3 srgb_encode(float3 v) { v = saturate(v); return v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1.0 / 2.4) - 0.055; }
// One fixed transform for every image (both images of a pair are encoded alike), sampled
// at the frame's jitter offset so the encoded image is in the unjittered frame: texel
// (id + 0.5) covers full-size position q = (id + 0.5) * w / ew, found at texel q + jitter.
[numthreads(8, 8, 1)]
void encode(uint3 id : SV_DispatchThreadID) {
    if (id.x >= ew || id.y >= eh) return;
    float2 q = (float2(id.xy) + 0.5) * float2(w, h) / float2(ew, eh);
    float2 uv = (q + float2(jitter_x, jitter_y)) / float2(w, h);
    // has_cost carries, for this pass only, the block the picture was shaded in (x | y << 8). A
    // block-shaded picture is averaged over one block: its grid stays on the screen while the sample
    // moves, and unsmoothed that grid reads as movement.
    float2 half_block = (float2(has_cost & 255u, (has_cost >> 8) & 255u) - 1.0) * 0.5 / float2(w, h);
    float3 c = t_color.SampleLevel(s_lin, uv, 0).rgb;
    if (half_block.x > 0 || half_block.y > 0)
        c = 0.25 * (t_color.SampleLevel(s_lin, uv + half_block * float2(-1, -1), 0).rgb + t_color.SampleLevel(s_lin, uv + half_block * float2(1, -1), 0).rgb +
                    t_color.SampleLevel(s_lin, uv + half_block * float2(-1, 1), 0).rgb + t_color.SampleLevel(s_lin, uv + half_block * float2(1, 1), 0).rgb);
    // VARIANT: motion/flow-input-prefilter (bit 16 of has_cost, this pass only). The team input study (2026-12-10,
    // combined-wwii-dec10 input_j2.cpp): four bilinear samples half a source pixel off the centre on both
    // diagonals, then twice the intensity before the tone curve. Only the motion images change; the raw-grid
    // colour below and the player's picture do not.
    if (has_cost & 0x10000u) {
        const float2 d = 0.5 / float2(w, h);
        c = 0.25 * (t_color.SampleLevel(s_lin, uv + d, 0).rgb + t_color.SampleLevel(s_lin, uv - d, 0).rgb +
                    t_color.SampleLevel(s_lin, uv + float2(d.x, -d.y), 0).rgb + t_color.SampleLevel(s_lin, uv + float2(-d.x, d.y), 0).rgb);
        c *= 2.0;
    }
    if (any(isnan(c)) || any(isinf(c))) c = float3(0, 0, 0);
    if (mode == 1) { c = max(c, 0.0); c = srgb_encode(c / (1.0 + c)); }
    else c = saturate(c);
    u_enc[id.xy] = float4(c, 1.0); // UAV format B8G8R8A8_UNORM: the view swizzles
    // The same fixed colour transform without an assumed jitter shift. The
    // source calibration needs these exact raw-grid images, not two images
    // that have already been resampled using the convention it is testing.
    float3 raw_color = t_color.SampleLevel(s_lin, q / float2(w, h), 0).rgb;
    if (any(isnan(raw_color)) || any(isinf(raw_color))) raw_color = 0;
    if (mode == 1) { raw_color = max(raw_color, 0.0); raw_color = srgb_encode(raw_color / (1.0 + raw_color)); }
    else raw_color = saturate(raw_color);
    // Only this private raw raster has spare alpha. RGB is still used by the
    // jitter and stillness probes. Keep eight levels per octave of distance
    // from clear depth (exponent + top three mantissa bits). Zero abstains.
    float surface = 0;
    if ((has_cost & 0x20000u) != 0) {
        float z = t_valid[id.xy]; // encode only: the current raster depth
        if (z > 0.0 && z < 1.0) {
            float d = (has_cost & 0x40000u) ? z : 1.0 - z;
            surface = clamp(int(asuint(d) >> 20) - 96*8, 1, 255) / 255.0;
        }
    }
    u_hist[id.xy] = float4(raw_color, surface);
}
float luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }
// One 3x3 window for contrast and both motion hypotheses. The camera
// has a second, distinct position only for unconfirmed jitter.
// `light`: by how much this pair's whole picture became lighter (pair_light).
void image_scores(float2 p, float2 raw, float2 camera, bool shifted, float light,
                  out float contrast, out float flow_error, out float camera_error) {
    float step_x = float(w) / float(ew), step_y = float(h) / float(eh);
    float lo = 1e9, hi = -1e9, ef = 0, ec = 0, ej = 0;
    [unroll] for (int j = -1; j <= 1; ++j) {
        [unroll] for (int i = -1; i <= 1; ++i) {
            float2 at = p + float2(i * step_x, j * step_y);
            float2 size = float2(w, h);
            float c = luma(t_cur.SampleLevel(s_lin, at / size, 0).rgb);
            lo = min(lo, c); hi = max(hi, c);
            ef += abs(c - light - luma(t_prev.SampleLevel(s_lin, (at + raw) / size, 0).rgb));
            ec += abs(c - light - luma(t_prev.SampleLevel(s_lin, (at + camera) / size, 0).rgb));
            if (shifted)
                ej += abs(c - light - luma(t_prev.SampleLevel(s_lin, (at + (camera + float2(dj_x,dj_y))) / size, 0).rgb));
        }
    }
    contrast = hi - lo;
    flow_error = ef / 9.0;
    camera_error = (shifted ? min(ec, ej) : ec) / 9.0;
}
// A moving surface may momentarily travel at exactly the sample step that
// depth rejected for the camera. Look for measurements on this surface that
// already followed the same motion on the preceding pair. Never borrow
// another pixel's vector. Only the current pixel's raw match can pass.
// r: this pixel's motion as handed on (the history holds those); searched: as the search gave it (the neighbours' t_res).
bool surface_track(int2 p, int2 from, float2 r, float2 searched) {
    float d = t_color[p].a; // accept binds the raw raster with packed depth
    if (d == 0) return false;
    const int2 offsets[8] = {int2(-4,0),int2(4,0),int2(0,-4),int2(0,4),
                             int2(-4,-4),int2(4,-4),int2(-4,4),int2(4,4)};
    // First collect history in one batch. With fewer than two plausible
    // tracks, depth and neighbouring residuals cannot change the verdict.
    uint possible = 0;
    [unroll] for (uint n=0; n<8; ++n) {
        float2 prior = t_hist[from+offsets[n]].xy;
        if (!(length(prior-r) > 0.25)) possible |= 1u << n;
    }
    [branch] if (countbits(possible) < 2) return false;
    uint support = 0;
    [loop] while (possible != 0) {
        int2 o = offsets[firstbitlow(possible)];
        possible &= possible - 1;
        if (t_valid[p+o] <= 0 || length(t_res[p+o]-searched) > 0.25) continue;
        if (abs(t_color[p+o].a-d) > 1.5/255.0 || abs(t_color[p+o/2].a-d) > 1.5/255.0) continue;
        if (++support == 2) return true;
    }
    return false;
}
// At an outline a rectangular colour patch can score the surface behind
// the pixel. Compare the same surface on both raw rasters. Only reconsider
// an existing measured vector. Missing evidence leaves the old result alone.
// 0 abstain, 1 reject the local match, 2 support it.
uint edge_verdict(int2 p, float2 flow, float2 searched, float2 camera, bool passed) {
    float d = t_color[p].a;
    if (d == 0.0 || any(p < 3) || any(p >= int2(w,h)-3)) return 0;
    float4 cross_z = float4(t_color[p+int2(-2,0)].a,t_color[p+int2(2,0)].a,
                           t_color[p+int2(0,-2)].a,t_color[p+int2(0,2)].a);
    const float gap = 3.0/255.0, close = 1.5/255.0;
    if (!any(abs(cross_z-d) >= gap)) return 0;
    // A rejected match can only be reinstated on the foreground.
    bool front = any(d-cross_z >= gap);
    // At the sampling scale, require an independently separated foreground
    // before reinstating a rejected match. Jitter alone can mimic this motion.
    [branch] if (!passed && (!front || (t_expansion[p] != 0.5 &&
        length(flow - camera) <= max(1.0, length(float2(history_dx, history_dy)))))) return 0;
    float2 base = float2(p)+0.5+float2(history_dx,history_dy);
    float2 a = base+flow, b = base+camera;
    if (any(min(a,b)<3) || any(max(a,b)>=float2(w,h)-3)) return 0;
    uint n=0, nf=0, nc=0, agreeing=0;
    float ef=0, ec=0, lo=1, hi=0;
    [loop] for (int y=-2;y<=2;y+=2) {
        [unroll] for (int x=-2;x<=2;x+=2) {
            int2 o=int2(x,y);
            float4 now=t_color[p+o];
            if (abs(now.a-d)>close) continue;
            if (!passed && (x || y) && t_valid[p+o]>0 &&
                length(t_raw[p+o]-searched)<=0.5) ++agreeing;
            float zf=t_prior_raster[int2(a)+o].a, zc=t_prior_raster[int2(b)+o].a;
            float c=luma(now.rgb);
            lo=min(lo,c);hi=max(hi,c);++n;
            if (abs(zf-d)<=close) {
                ++nf;ef+=abs(c-luma(t_prior_raster.SampleLevel(s_lin,(a+o)/float2(w,h),0).rgb));
            }
            if (abs(zc-d)<=close) {
                ++nc;ec+=abs(c-luma(t_prior_raster.SampleLevel(s_lin,(b+o)/float2(w,h),0).rgb));
            }
        }
    }
    if (n<3) return 0;
    if (passed) {
        // A previously hidden background cannot be validated by borrowing
        // a nearer moving silhouette. Leave it with the camera.
        // Sub-pixel coverage changes can cost two taps on a curved foreground.
        // Do not discard a measured foreground match on that ambiguity alone.
        if (front ? (nf<=1 && nc>=4) : (nf+2<=nc || nf*2<n)) return 1;
        if (!front && nf<=nc && ec*nf <= ef*nc && nc>=3) return 1;
    } else if (front && agreeing>=2 && nf>=3 && nf>=nc && nf*4>=3*n && hi-lo>=texture_min && ef < 0.045*nf) {
        if (nf>=nc+2 || (nc>=3 && ef*nc<0.5*ec*nf)) return 2;
    }
    return 0;
}
#define PAIR_WORDS 64u // u_cnt: the words after SAME_GONE (compute_flow.cpp kPairAt)
#define PAIR_STEP image_margin // one step of the pictures compared (accept and pair_light only)
#define PAIR_DETAIL 6.0 // noise steps a detail needs; from saved game recordings, 10 bits, full size (2026-12-28)
)"
#include "pair_light_shader.inc"
R"(
// VARIANT: motion/residual-below-a-pixel (refine_tiles below finds the tiles' answers and says why).
#define REFINE_TILE 8u
#define REFINE_ON 0x200u // frame_now, accept only: refine_tiles ran for this pair
#define REFINE_WRITE 0x400u // frame_now, accept only: accept writes every pixel's residual itself (refine_hand cannot run on this card)
static const float kRefineNear = 1.5 / 255.0; // depth keys of one surface (surface_track)
static const float kRefineReach = 1.0;        // pixels from the search's vector, each axis
static const float kRefineRounding = 0.75;    // refine_ask: a search's step this close to the camera, each axis, may be its rounding
static const float kRefineAway = 0.15;        // refine_ask: pixels the pictures must step away from the camera for a tile to be worked on
// The answers of the group's own tile and the eight around it, row by row; w 0: none, or outside. Both programs that ask for
// them run one group of threads a tile, and every pixel read the same nine again.
groupshared float4 gs_tiles[9];
void read_tiles(uint lane, uint2 tile, bool any_answer) {
    if (lane >= 9u) return;
    const int2 t = int2(tile) + int2(lane % 3u, lane / 3u) - 1;
    const int2 tiles = int2((w + REFINE_TILE - 1u) / REFINE_TILE, (h + REFINE_TILE - 1u) / REFINE_TILE);
    float4 answer = 0;
    [branch] if (any_answer && all(t >= 0) && all(t < tiles)) answer = t_tiles[t]; // not bound where no tile was asked
    gs_tiles[lane] = answer;
}
// The answers of the tiles around a pixel that see its own surface move alike, by nearness (after read_tiles and a
// barrier). False: there is none.
// sure: most of that weight comes from tiles that proved the motion (refine_settle).
bool refined_vector(uint2 px, float2 raw, out float2 agreed, out bool sure) {
    agreed = raw;
    sure = false;
    float proven = 0;
    const float key = t_color[px].a;
    const float2 within = float2(px % REFINE_TILE) + 0.5;
    float2 sum = 0;
    float total = 0;
    [unroll] for (int oy = -1; oy <= 1; ++oy) [unroll] for (int ox = -1; ox <= 1; ++ox) {
        const float4 tv = gs_tiles[(oy + 1) * 3 + ox + 1];
        if (!(tv.w > 0.0) || any(abs(tv.xy - raw) > kRefineReach + 0.001)) continue;
        if (key != 0.0 && tv.z != 0.0 && abs(tv.z - key) > kRefineNear) continue;
        // A tent over the tiles' middles.
        const float2 apart = abs((float2(ox, oy) + 0.5) * float(REFINE_TILE) - within) / (1.5 * float(REFINE_TILE));
        const float weight = max(0.0, 1.0 - apart.x) * max(0.0, 1.0 - apart.y);
        sum += weight * tv.xy;
        total += weight;
        if (tv.w > 1.5) proven += weight;
    }
    if (!(total > 0.0)) return false;
    agreed = sum / total;
    sure = proven > 0.5 * total;
    return true;
}
groupshared uint gs[12];
[numthreads(8, 8, 1)]
void accept(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex, uint3 group : SV_GroupID) {
    if (gi < 12) gs[gi] = 0;
    read_tiles(gi, group.xy, (frame_now & REFINE_ON) != 0u);
    GroupMemoryBarrierWithGroupSync();
    if (id.x < w && id.y < h) {
        const float light = asfloat(u_cnt.Load(cnt_off + PAIR_WORDS)), detail = asfloat(u_cnt.Load(cnt_off + PAIR_WORDS + 4u));
        uint why = 0; // 0 accepted, 1 invalid, 2 small, 3 cost, 4 offscreen, 5 image (or flat), 6 flicker (no agreement yet)
        float streak = 0;
        uint cost = 0;
        bool costed = false;
        bool strong_match = false;
        bool clear_motion = false;
        bool once = false; // a strong match of this pair, repeated or not
        bool plain = false; // no detail here that a match could hold on to
        bool fits = false; // refused as proof against the camera, but the pictures have nothing against it either
        float v = t_valid[id.xy];
        float2 r = t_res[id.xy];
        float2 raw = t_raw[id.xy];
        const float2 searched = r, searched_raw = raw, camera = raw - r;
        if (!(v > 0.0 && v <= 1.0) || any(isnan(r)) || any(isnan(raw)) || any(isinf(r)) || any(isinf(raw))) why = 1;
        else if (length(r) < snap_px) why = 2;
        // AMD scene-change output shares the uint input, with a distinct mode (has_cost 2).
        if (has_cost == 2 && (t_cost[int2(1, 0)] & 15u) != 0) why = 1;
        if (why == 0 && has_cost == 1) {
            uint2 b = min(id.xy / block, uint2(gw - 1, gh - 1));
            cost = t_cost[b];
            costed = true;
            if (cost > cost_max) why = 3;
        }
        bool disputed = t_camera.Load(61 * 4) != 0u;
        bool tracked = false;
        bool sure = false; // the tiles around proved this motion
        bool undecided = false; // the pictures speak neither for the measured motion nor against it here
        int2 origin = int2(floor(float2(id.xy) + 0.5 + raw + float2(history_dx,history_dy)));
        [branch] if (why == 0 && disputed) {
            float2 rejected = asfloat(t_camera.Load2(62 * 4));
            float2 diff = r - rejected;
            if (dot(diff,diff) <= max(0.09, 0.1225*dot(rejected,rejected))) {
                // A rejected sample step must not leak through local flow or
                // start its own history. Preserve independently tracked motion.
                if (have_hist == 0) why = 1;
                else if (length(t_hist[origin].xy-r) > 0.25) {
                    tracked = surface_track(id.xy,origin,r,searched);
                    if (!tracked) why = 1;
                }
            }
        }
        [branch] if (why == 0) {
            float2 p = float2(id.xy) + 0.5 - float2(jitter_x,jitter_y);
            float2 q = p + raw;
            if (q.x < 0.0 || q.y < 0.0 || q.x > float(w) || q.y > float(h)) why = 4;
            else {
                float contrast, e_flow, e_cam;
                // Where the tiles have an answer for this pixel's surface, that one is judged, never the search's whole step
                // beside it: neighbours that chose between the two moved apart from each other, and fine detail broke up.
                [branch] if (frame_now & REFINE_ON) {
                    float2 fine;
                    if (refined_vector(id.xy, raw, fine, sure)) { raw = fine; r = fine - camera; }
                }
                [branch] if (dj_x != 0 || dj_y != 0)
                    image_scores(p, raw, camera, true, light, contrast, e_flow, e_cam);
                else
                    image_scores(p, raw, camera, false, light, contrast, e_flow, e_cam);
                plain = contrast < texture_min;
                // What a detail must rise above is this pair's own noise: in haze or at night a right match has less
                // contrast than the fixed limit, and still far more than the noise.
                // Only beside an earlier pair: without one nothing can show that a motion repeats, and on still sky, walls
                // and floor the finer limit let through what the camera already explained (saved recordings, 2026-12-28).
                const bool flat = contrast < (have_hist != 0 ? detail : texture_min);
                // Undecided is a plain spot, where both motions fit and neither can be told from the other, or a spot
                // where the measured one fits better, only not by enough. Where the picture has detail and the
                // camera fits at least as well, the pictures have decided, for the camera: no neighbour changes that
                // (two identical pictures with a camera that fits exactly took a one-pixel motion from four neighbours).
                undecided = e_flow <= image_abs && (flat ? e_flow <= e_cam + 0.25 * texture_min : e_flow < e_cam);
                // A decal, reflection or transparent surface can move across
                // unrelated depth. Keep an already accepted, close image
                // match that clearly beats the camera across the whole patch.
                clear_motion = e_flow <= 0.02 && 2.0 * e_flow < e_cam;
                fits = e_flow <= max(0.02, 0.25 * contrast) && e_flow <= e_cam + 0.25 * texture_min;
                // Camera wins an ambiguous match. The old absolute .02 allowance
                // admitted nonzero motion even when camera-only was exact (WWII
                // still timber). Requiring actual improvement preserves real slow
                // motion without imposing a larger displacement cutoff. At the
                // loosest ratio (1), equal matches still cannot invent movement.
                if (length(r) < snap_px) { why = 2; undecided = clear_motion = fits = false; } // measured finer, it is the camera's own motion
                else if (!(e_flow <= image_abs && e_flow < e_cam && e_flow <= image_ratio * e_cam)) why = 5;
                // VARIANT: flow/flat-contradiction
                // A flat spot cannot confirm a small residual: two right answers differ there by less than its
                // own contrast. It can still refute the camera: when the camera's vector lands on a picture that
                // differs by more than twice that contrast and the measured one matches four times better, the
                // camera does not describe this pixel (a dark weapon or hand held in front of the camera, drawn
                // with its own depth range). Weaker contrast needs independent surface support below.
                else if (flat && !(e_cam > 2.0 * texture_min && e_flow <= 0.25 * e_cam)) {
                    // Losing a whole-screen correction also removes the fallback
                    // for dimmer parts of an independently moving object.
                    if (!(disputed && have_hist != 0 && e_cam > 0.002 && e_flow <= 0.25 * e_cam)) why = 5;
                    else if (!tracked && !surface_track(id.xy,origin,r,searched)) why = 5;
                }
                // An individual match without temporal agreement can support another
                // measurement on this surface. It cannot directly supply motion.
                // It votes for a whole surface, so it needs the detail that a place needs to confirm the camera (below), not the
                // finer limit: a few faint places more made a surface of a wrong search (saved recordings, 2026-12-28).
                else {
                    // A vote makes a whole surface move, still ground at its depth included, and how many votes that takes
                    // was found with the search's whole steps. A finer vector fits four times better than the camera far
                    // more often on some surfaces (and then they took ground that had stood still: 168,617 still pixels
                    // moved in one picture against none), and less often on others, where the tiles' shared answer suits
                    // a place less than its own step (a surface lost 32 of 122 votes and was no longer followed; saved
                    // recordings, 2026-12-29). So where the vector is a finer one, the vote is the search's own step's, as
                    // it always was; the finer vector is what the pixel hands on. surface_votes asks every second pixel both ways.
                    float e_vote = e_flow;
                    [branch] if (((id.x | id.y) & 1u) == 0u && !plain && e_cam > texture_min && any(raw != searched_raw)) {
                        float c2, e_cam2;
                        image_scores(p, searched_raw, camera, false, light, c2, e_vote, e_cam2);
                    }
                    once = strong_match = !plain && e_cam > texture_min && e_vote <= 0.25 * e_cam;
                }
            }
        }
        // VARIANT: surface/whose-motion (motion_arbiter_gpu.cpp). Where nothing shows a motion of its own, one place in
        // sixteen says how well the camera's motion fits against standing still: clearly better (the camera is
        // confirmed), or by how little (a plain part, which speaks only together with many others). A camera that stands
        // still is the same as standing still: it is asked against four places a little beside it instead. Without that
        // nothing could speak for it, and floor with a clear pattern took the motion of whoever walked across it.
        float says = 0, by = 0;
        [branch] if ((why == 2 || ((why == 5 || why == 0) && plain)) && (id.x & 3u) == 0u && (id.y & 3u) == 0u) {
            const float2 p = float2(id.xy) + 0.5 - float2(jitter_x,jitter_y), there = p + raw - r;
            if (all(there >= 0.0) && there.x <= float(w) && there.y <= float(h)) {
                float contrast, e_still, e_cam;
                const float2 beside = 2.0 * float2(w, h) / float2(ew, eh);
                [branch] if (length(raw - r) >= 1.0) image_scores(p, float2(0, 0), raw - r, false, light, contrast, e_still, e_cam);
                else {
                    float a, b, c, d;
                    image_scores(p, raw - r + float2(beside.x, 0), raw - r - float2(beside.x, 0), false, light, contrast, a, b);
                    image_scores(p, raw - r + float2(0, beside.y), raw - r - float2(0, beside.y), false, light, contrast, c, d);
                    image_scores(p, raw - r, raw - r, false, light, contrast, e_still, e_cam);
                    e_still = min(min(a, b), min(c, d));
                }
                const bool confirmed = contrast >= texture_min && e_cam <= image_abs && e_still > texture_min && 2.0 * e_cam < e_still;
                says = confirmed ? -1.0 : -0.5;
                by = clamp(e_still - e_cam, -0.25, 0.25);
            }
        }
        // frame_now contains the active diagnostic mask for this pass only.
        if ((frame_now & 2u) && t_expansion[id.xy] == 0.5) InterlockedAdd(gs[7],1u);
        bool restored=false;
        [branch] if ((frame_now & 4u) && ((why==0 && !clear_motion) || why==5)) {
            uint verdict=edge_verdict(id.xy,raw,searched_raw,camera,why==0);
            if (verdict==1u) { why=5;strong_match=once=undecided=false;InterlockedAdd(gs[10],1u); }
            if (verdict==2u) { why=0;restored=true; }
        }
        if (why == 0) {
            // Temporal agreement: the previous pair's candidate where this point came from.
            if (have_hist != 0) {
                float2 from = float2(id.xy) + 0.5 + raw + float2(history_dx,history_dy);
                float4 hp = t_hist.Load(int3(clamp(int2(floor(from)), int2(0, 0), int2(int(w) - 1, int(h) - 1)), 0));
                float2 hr = hp.xy;
                float lr = length(r), lh = length(hr);
                bool agree = all(isfinite(hr)) && lh >= snap_px && dot(r, hr) > agree_cos * lr * lh &&
                             length(r - hr) <= max(agree_px, lr);
                streak = agree ? hp.z + 1.0 : 0.0;
            }
            if (streak < float(agree_min)) why = 6;
        }
        // VARIANT: flow/own-motion-repeats
        // Motion of its own is believed once it has repeated: in two pairs before this one at this point, or in the pair
        // before at two of sixteen places around it. On a still floor the search takes the next, nearly equal line for
        // this one in about one pixel of a hundred; those answers last one pair (measured: 95 %), a moving thing's go on.
        // The same evidence then also speaks for the pixels of that surface where the pictures cannot decide (a plain
        // part of a moving thing), which would otherwise be left behind with the camera's motion. Such a pixel is no
        // evidence itself (its count stays 0), so nothing spreads by its own.
        [branch] if (have_hist != 0 && ((why == 0 && streak < 2.0) || why == 6 || (why == 5 && undecided))) {
            const float surface = t_color[id.xy].a; // 0: the depth says nothing
            uint around = 0, alike = 0;
            [unroll] for (int ring = 4; ring <= 8; ring += 4) [unroll] for (int oy = -1; oy <= 1; ++oy) [unroll] for (int ox = -1; ox <= 1; ++ox) {
                if (ox == 0 && oy == 0) continue;
                const int2 o = ring * int2(ox, oy);
                const float4 other = t_hist[origin + o];
                if (!(other.z >= 1.0 && length(other.xy - r) <= 0.5)) continue;
                ++around;
                if (surface != 0 && abs(t_color[int2(id.xy) + o].a - surface) <= 1.5 / 255.0) ++alike;
            }
            if (why == 0) { if (around < 2) { why = 6; strong_match = false; } }
            else if (why == 6 ? around >= 2 : alike >= 4) { why = 0; streak = 0; }
        }
        // W, for this pair only: 1 a strong match, 0.5 one that has not repeated yet, -1 the camera's motion confirmed,
        // -0.5 a plain part, with Z how much better the camera fits there than standing still (never a count: below 1).
        // A refused match that fits all the same is no vote, but it counts once the surface it lies on is known to move by
        // itself: 0.375 with detail, 0.25 on a plain part (-0.25 where that part also speaks for the camera).
        if (why == 5 && fits) says = !plain ? 0.375 : says == -0.5 ? -0.25 : says == 0 ? 0.25 : says;
        // A plain part whose own measurement counts here (the finer limit) still says what it says about the
        // camera: a sixteenth of the Z above in W (never 0, at most 1/64), since its own Z is its count.
        // 0.125 (-0.125 where the plain part also speaks for the camera): NVIDIA's engine itself saw the place move with the
        // camera. It carries motion from where it sees detail into the plain parts beside it, so that is an answer too. Our
        // own search takes any of the vectors that fit a plain part alike: from it, it says nothing.
        if (why == 2 && (frame_now & 0x100u)) says = says == 0 ? 0.125 : says == -0.5 ? -0.125 : says;
        u_hist[id.xy] = why == 0 || why == 6 ? float4(r, streak, strong_match ? 1.0 : once ? 0.5 : !plain || says == 0 ? 0.0 : abs(by) < 0.00001 ? 0.000001 : by / 16.0) : float4(0, 0, by, says);
        if (restored && why==0) InterlockedAdd(gs[11],1u);
        // What nine places at a pixel could not decide, or saw for the first time, thirty-two of its tile and the tiles
        // around did. The history above keeps what the pixel itself saw: a proof is for its own pair and never spreads.
        // Not against a pixel whose own pictures decided for the camera (undecided: false).
        if (sure && (why == 6 || (why == 5 && undecided))) why = 0;
        u_mask[id.xy] = why == 0 ? 1.0 : 0.0;
        // The residual handed on, in place of the search's. Only where refine_hand cannot run: writing it for every pixel
        // of the screen was most of what the finer motion cost (40 MB a pair at 3440 x 1440).
        if (frame_now & REFINE_WRITE) u_enc[id.xy] = float4(why == 2 ? float2(0, 0) : r, 0, 0);
        InterlockedAdd(gs[why], 1u);
        if (costed) { InterlockedAdd(gs[8], cost); InterlockedAdd(gs[9], 1u); }
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi < 12 && gs[gi] != 0) u_cnt.InterlockedAdd(cnt_off + gi * 4, gs[gi]);
}

)" R"(
// ---- Measured total motion, no camera. core/total_motion.hpp is this program on the CPU (the
// fixtures run on it); the two are kept in step by hand: same
// samples, same order of decisions, same constants. None of the residual gates above are used and
// the looseness slider does not reach it.
//  - The block search's whole-pixel vector, zero included, is a hypothesis. Each hypothesis is
//    refined below a pixel on the pictures, and "nothing moved" is always one of them.
//  - No small-motion cutoff, no temporal rule.
//  - Where the pictures cannot measure (flat, or no hypothesis explains them) the pixel follows the
//    screen's own motion (the model fit_solve wrote), and the search's raw vector is never handed
//    on. With a model, IT is the hypothesis "nothing moved by itself" in place of exact stillness.
//  - With a model, a pixel's own vector counts only when it leaves the sampling snap's range around
//    the model's motion (kTotalBound either way on each axis) and explains the pictures clearly
//    better than the model does anywhere inside that range: the stabilised pictures are a jittered,
//    point-sampled raster shifted back, so a thing thinner than a pixel moves by up to a pixel
//    between them while standing still (total_motion.hpp says what was seen and what this costs).
//  - One sample is not a texture: the window's contrast is taken with the one sample that carries
//    most of its range set aside.
//  - Validity written: 1 measured (with the screen, or moving by itself), 0.5 the screen's own
//    motion where the pictures could not measure (or the engine's refined vector, where it explains them
//    clearly better: motion/engine-answer-where-undecided), 0 nothing known (no model to follow).
static const float kTotalImageAbs = 0.08, kTotalImageRel = 0.15, kTotalTextureMin = 0.03;
static const float kTotalStillRatio = 0.5, kTotalBound = 1.0, kTotalDamp = 2e-5, kTotalEdge = 0.05;
static const float kTotalApproximate = 0.5;
// VARIANT: motion/engine-answer-where-undecided (total_motion.hpp EngineAnswersUndecided, Params::undecided_slack).
static const float kTotalUndecidedSlack = 3.0;
float cur_luma(float2 q) { return luma(t_cur.SampleLevel(s_lin, q / float2(w, h), 0).rgb); }
float prev_luma(float2 q) { return luma(t_prev.SampleLevel(s_lin, q / float2(w, h), 0).rgb); }
// The current picture around p: nine places two pixels apart, each one's gradient (central
// differences one pixel either side), the structure sums and the local contrast (with the one
// sample that carries most of the range set aside). 33 reads.
struct Window { float lc[9]; float2 g[9]; float3 a; float2 mean_g; float contrast; };
Window window_at(float2 p, bool match_light) {
    Window win;
    win.a = 0;
    win.mean_g = 0;
    float side[12], updown[12];
    [unroll] for (int sj = -1; sj <= 1; ++sj) {
        [unroll] for (int sm = 0; sm < 4; ++sm) side[(sj + 1) * 4 + sm] = cur_luma(p + float2(2 * sm - 3, 2 * sj));
    }
    [unroll] for (int um = 0; um < 4; ++um) {
        [unroll] for (int ui = -1; ui <= 1; ++ui) updown[um * 3 + (ui + 1)] = cur_luma(p + float2(2 * ui, 2 * um - 3));
    }
    float lo = 1e9, lo2 = 1e9, hi = -1e9, hi2 = -1e9; // the darkest and the brightest sample, and the next of each
    [unroll] for (int wj = -1; wj <= 1; ++wj) {
        [unroll] for (int wi = -1; wi <= 1; ++wi) {
            int k = (wj + 1) * 3 + (wi + 1);
            float c = cur_luma(p + float2(2 * wi, 2 * wj));
            float2 g = 0.5 * float2(side[(wj + 1) * 4 + wi + 2] - side[(wj + 1) * 4 + wi + 1],
                                    updown[(wj + 2) * 3 + wi + 1] - updown[(wj + 1) * 3 + wi + 1]);
            win.lc[k] = c;
            win.g[k] = g;
            win.a += float3(g.x * g.x, g.x * g.y, g.y * g.y);
            if (match_light) win.mean_g += g;
            if (c > hi) { hi2 = hi; hi = c; }
            else if (c > hi2) hi2 = c;
            if (c < lo) { lo2 = lo; lo = c; }
            else if (c < lo2) lo2 = c;
        }
    }
    if (match_light) {
        win.mean_g /= 9.0;
        win.a -= 9.0 * float3(win.mean_g.x * win.mean_g.x, win.mean_g.x * win.mean_g.y, win.mean_g.y * win.mean_g.y);
        win.a.xz = max(0.0, win.a.xz);
    }
    win.contrast = max(0.0, min(hi2 - lo, hi - lo2));
    return win;
}
// Bounded refinement of one hypothesis v0: two damped Gauss-Newton steps on the window with the
// current picture's gradients; on an edge the vector moves across the edge only. Returns the best
// vector met (v0 included) in xy, its mean |luma| error in z, and the error of v0 exactly in w.
float4 refine(float2 p, float2 v0, Window win, bool match_light) {
    float a11 = win.a.x + kTotalDamp, a22 = win.a.z + kTotalDamp, a12 = win.a.y;
    float det = a11 * a22 - a12 * a12;
    float mid = 0.5 * (a11 + a22);
    float spread = sqrt(max(0.0, 0.25 * (a11 - a22) * (a11 - a22) + a12 * a12));
    float l1 = mid + spread, l2 = mid - spread;
    float2 strong = float2(a12, l1 - a11);
    float len = length(strong);
    if (len < 1e-12) strong = float2(1, 0); else strong /= len;
    bool one_way = l2 < kTotalEdge * l1;
    float2 c = v0, best = v0;
    float e = 0, e0 = 0;
    [unroll] for (int it = 0; it <= 2; ++it) {
        float2 b = 0;
        float mean = 0, err = 0;
        float difference[9];
        [unroll] for (int rj = -1; rj <= 1; ++rj) {
            [unroll] for (int ri = -1; ri <= 1; ++ri) {
                int k = (rj + 1) * 3 + (ri + 1);
                float d = prev_luma(p + float2(2 * ri, 2 * rj) + c) - win.lc[k];
                b += win.g[k] * d;
                if (match_light) { mean += d; difference[k] = d; }
                else err += abs(d);
            }
        }
        if (match_light) {
            b -= win.mean_g * mean;
            mean /= 9.0;
            [unroll] for (int k = 0; k < 9; ++k) err += abs(difference[k] - mean);
        }
        err /= 9.0;
        if (it == 0) { e0 = err; e = err; }
        else if (err < e) { e = err; best = c; }
        if (it < 2) {
            // previous(x + v + d) ~ previous(x + v) + g.d  =>  d = -A^-1 b
            float2 d2 = one_way ? (-dot(strong, b) / l1) * strong
                                : -float2(a22 * b.x - a12 * b.y, a11 * b.y - a12 * b.x) / det;
            c = clamp(c + d2, v0 - kTotalBound, v0 + kTotalBound);
        }
    }
    return float4(best, e, e0);
}
// VARIANT: motion/residual-below-a-pixel. Beside a camera, accept judged and handed on the search's vector as the search
// gave it: AMD's whole pixels. A body that sways by fractions of a pixel was then told up to half a pixel wrong, another
// way each picture, and DLSS let its fine detail go (saved recordings, 2026-12-29: detail kept on a swaying suit 44 % with
// it, 85 % with exact motion, 38 % with that exact motion rounded to whole pixels again). The camera-free path refines
// (measure); here one answer is found for each 8 x 8 tile, over the pixels of the tile that the search moved alike and that
// lie at the same depth, and accept lets each pixel take the answers of the tiles around it that see its surface move alike
// (refined_vector). Refined one by one from a few pixels each, neighbours on one sleeve got different answers and the suit
// came out blurrier than before.
//  - Only tiles whose middle differs from the camera by a quarter pixel or more: what is closer goes to the camera by
//    accept's own small-motion rule, and a still screen costs one look a tile.
//  - Every other pixel of the tile, as on a chess board. The tile's light change is taken out; at most a pixel from the
//    search's vector either way; an answer is kept only where it explains the tile better than the search's own vector.
// t0 the raw raster (depth key in alpha), t1 raw, t2 residual, t3 its validity, t5 / t6 the stabilised pictures;
// u3 one texel per tile: the refined vector, depth key, weight (0: none).
#define REFINE_LANES 32u
#define ASK_ROW 1024u // a list of places to work on: words 0..2 the groups to start (x up to this many, y, 1), word 3 the places, then x | y << 16 each
// refine_settle's own groups: 64 tiles of the same list each, so its first three words stand behind the longest list there can be.
uint ask_tail() { return 16u + 4u * (((w + REFINE_TILE - 1u) / REFINE_TILE) * ((h + REFINE_TILE - 1u) / REFINE_TILE)); }
#define REFINE_LOOKS 3u // at the search's vector, then after each step
groupshared float rf_sum[10][REFINE_LANES];
groupshared float4 rf_state; // xy: the vector asked next; z: the error of the search's vector; w: the best error so far
groupshared float2 rf_best;
groupshared uint rf_go;
groupshared float rf_count; // pixels that took part in the best look
groupshared float3 rf_detail; // that many times the detail (xx, xy, yy) of those pixels, their mean taken out
// The tile this group was started for (refine_ask's list, t8); x 0xffff: none.
uint2 refine_listed(uint2 group) {
    const uint place = group.y * ASK_ROW + group.x;
    const uint word = place < t_camera.Load(12) ? t_camera.Load(16u + 4u * place) : 0xffffu;
    return uint2(word & 0xffffu, word >> 16);
}
bool rf_member(uint2 px, float2 raw_ref, float key_ref) {
    if (px.x >= w || px.y >= h) return false;
    const float2 r = t_res[px], raw = t_raw[px];
    const float v = t_valid[px];
    if (!(v > 0.0 && v <= 1.0) || !all(isfinite(r)) || !all(isfinite(raw)) || dot(r, r) < 0.0625) return false;
    if (any(abs(raw - raw_ref) > 0.5)) return false;
    const float key = t_color[px].a;
    return key_ref == 0.0 || key == 0.0 || abs(key - key_ref) <= kRefineNear;
}
// The tiles that have something to refine, one thread a tile; the others get their "no answer" here. refine_tiles then runs
// on the asked ones only (ASK_*: the layout of the list). u2 / t8: the list.
[numthreads(8, 8, 1)]
void refine_ask(uint3 id : SV_DispatchThreadID) {
    const uint2 base = id.xy * REFINE_TILE;
    if (base.x >= w || base.y >= h) return;
    const uint2 ref = min(base + REFINE_TILE / 2u, uint2(w - 1u, h - 1u));
    const float2 raw_ref = t_raw[ref];
    const float key_ref = t_color[ref].a;
    bool wanted = rf_member(ref, raw_ref, key_ref);
    // A whole-pixel search differs from the camera by its rounding nearly everywhere, so nearly every tile of a picture
    // whose camera moves was listed, refined, joined and settled, only to find the camera's motion again, and the finer
    // motion cost more than it saved elsewhere. Where the search's step is within its rounding of the
    // camera, the pictures are asked first, at sixteen pixels of the tile, which way they would step from the camera's
    // own vector: only a tile that steps away from it is worked on. The others stay with the search and the camera, as
    // they were before the finer motion.
    [branch] if (wanted && all(abs(t_res[ref]) <= kRefineRounding)) {
        const float2 camera = raw_ref - t_res[ref];
        float count = 0, sd = 0;
        float2 sg = 0, sdg = 0;
        float3 sgg = 0;
        [loop] for (uint k = 0; k < 16u; ++k) {
            const uint2 px = base + uint2(2u * (k & 3u) + ((k >> 2) & 1u), 2u * (k >> 2));
            if (!rf_member(px, raw_ref, key_ref)) continue;
            const float2 p = float2(px) + 0.5 - float2(jitter_x, jitter_y);
            const float c = cur_luma(p), d = prev_luma(p + camera) - c;
            const float2 g = 0.5 * float2(cur_luma(p + float2(1, 0)) - cur_luma(p - float2(1, 0)), cur_luma(p + float2(0, 1)) - cur_luma(p - float2(0, 1)));
            count += 1.0; sd += d; sg += g; sdg += d * g;
            sgg += float3(g.x * g.x, g.x * g.y, g.y * g.y);
        }
        [branch] if (count >= 6.0) {
            // refine_tiles' own step, the light change taken out.
            const float2 mg = sg / count;
            const float md = sd / count;
            const float a11 = sgg.x / count - mg.x * mg.x + kTotalDamp, a12 = sgg.y / count - mg.x * mg.y, a22 = sgg.z / count - mg.y * mg.y + kTotalDamp;
            const float2 b = sdg / count - mg * md;
            const float mid = 0.5 * (a11 + a22), spread = sqrt(max(0.0, 0.25 * (a11 - a22) * (a11 - a22) + a12 * a12));
            const float l1 = mid + spread, l2 = mid - spread;
            float2 strong = float2(a12, l1 - a11);
            const float len = length(strong);
            strong = len < 1e-12 ? (a11 >= a22 ? float2(1, 0) : float2(0, 1)) : strong / len;
            const float2 away = l2 < kTotalEdge * l1 ? (-dot(strong, b) / l1) * strong
                                                    : -float2(a22 * b.x - a12 * b.y, a11 * b.y - a12 * b.x) / (a11 * a22 - a12 * a12);
            wanted = all(isfinite(away)) && l1 > kTotalDamp * 4.0 && dot(away, away) >= kRefineAway * kRefineAway;
        }
    }
    if (!wanted) { u_hist[id.xy] = 0; u_enc[id.xy] = 0; return; }
    uint n;
    u_cnt.InterlockedAdd(12, 1u, n);
    u_cnt.Store(16u + 4u * n, id.x | (id.y << 16));
    if (n == 0u) u_cnt.Store(8, 1u);
    uint before;
    if (n == 0u) u_cnt.Store2(ask_tail() + 4u, uint2(1u, 1u));
    if (n % 64u == 0u) u_cnt.InterlockedMax(ask_tail(), n / 64u + 1u, before);
    if (n < ASK_ROW) u_cnt.InterlockedMax(0, n + 1u, before);
    if (n % ASK_ROW == 0u) u_cnt.InterlockedMax(4, n / ASK_ROW + 1u, before);
}
[numthreads(8, 4, 1)]
void refine_tiles(uint3 group : SV_GroupID, uint3 at : SV_GroupThreadID, uint lane : SV_GroupIndex) {
    const uint2 tile = refine_listed(group.xy);
    const bool listed = tile.x != 0xffffu;
    const uint2 base = tile * REFINE_TILE, px = base + uint2(at.x, 2u * at.y + (at.x & 1u));
    const uint2 ref = min(base + REFINE_TILE / 2u, uint2(w - 1u, h - 1u));
    const float2 raw_ref = t_raw[ref];
    const float key_ref = t_color[ref].a;
    if (lane == 0) {
        rf_state = float4(raw_ref, 0, 1e9); rf_best = raw_ref; rf_count = 0; rf_detail = 0;
        rf_go = listed ? 1u : 0u; // refine_ask looked at the tile
    }
    GroupMemoryBarrierWithGroupSync();
    if (rf_go == 0u) { // the same shared word for every thread, after the barrier
        return;
    }
    const bool member = rf_member(px, raw_ref, key_ref);
    const float2 p = float2(px) + 0.5 - float2(jitter_x, jitter_y);
    float c = 0;
    float2 g = 0;
    [branch] if (member) {
        c = cur_luma(p);
        g = 0.5 * float2(cur_luma(p + float2(1, 0)) - cur_luma(p - float2(1, 0)), cur_luma(p + float2(0, 1)) - cur_luma(p - float2(0, 1)));
    }
    // The looks are the same in every thread (a barrier must not sit in a loop the threads leave apart); rf_go only stops
    // the steps.
    [unroll] for (uint it = 0; it < REFINE_LOOKS; ++it) {
        GroupMemoryBarrierWithGroupSync();
        const float2 v = rf_state.xy;
        const bool asked = member && rf_go != 0u;
        float d = 0;
        [branch] if (asked) d = prev_luma(p + v) - c;
        const float n = asked ? 1.0 : 0.0;
        // The first six are the same at every look.
        if (it == 0u) {
            rf_sum[0][lane] = n; rf_sum[1][lane] = n * g.x; rf_sum[2][lane] = n * g.y;
            rf_sum[3][lane] = n * g.x * g.x; rf_sum[4][lane] = n * g.x * g.y; rf_sum[5][lane] = n * g.y * g.y;
        }
        rf_sum[6][lane] = d; rf_sum[7][lane] = d * d; rf_sum[8][lane] = d * g.x; rf_sum[9][lane] = d * g.y;
        GroupMemoryBarrierWithGroupSync();
        // Each sum by a thread of its own.
        [branch] if (lane < 10u && (it == 0u || lane >= 6u)) {
            float sum = 0;
            [unroll] for (uint i = 0; i < REFINE_LANES; ++i) sum += rf_sum[lane][i];
            rf_sum[lane][0] = sum;
        }
        GroupMemoryBarrierWithGroupSync();
        if (lane == 0 && rf_go != 0u) {
            const float count = rf_sum[0][0];
            if (count < 8.0) rf_go = 0u;
            else {
                const float2 mg = float2(rf_sum[1][0], rf_sum[2][0]) / count;
                const float md = rf_sum[6][0] / count;
                const float err = sqrt(max(rf_sum[7][0] / count - md * md, 0.0)); // light change taken out
                if (it == 0u) rf_state.z = err;
                if (err < rf_state.w) { rf_state.w = err; rf_best = v; rf_count = count; }
                // previous(x + v + s) ~ previous(x + v) + g.s, light offset free: A s = -b
                const float a11 = rf_sum[3][0] / count - mg.x * mg.x + kTotalDamp, a12 = rf_sum[4][0] / count - mg.x * mg.y;
                const float a22 = rf_sum[5][0] / count - mg.y * mg.y + kTotalDamp;
                const float2 b = float2(rf_sum[8][0], rf_sum[9][0]) / count - mg * md;
                // The same pixels at every look.
                if (it == 0u) rf_detail = count * float3(a11 - kTotalDamp, a12, a22 - kTotalDamp);
                const float mid = 0.5 * (a11 + a22), spread = sqrt(max(0.0, 0.25 * (a11 - a22) * (a11 - a22) + a12 * a12));
                const float l1 = mid + spread, l2 = mid - spread;
                float2 strong = float2(a12, l1 - a11);
                const float len = length(strong);
                strong = len < 1e-12 ? (a11 >= a22 ? float2(1, 0) : float2(0, 1)) : strong / len;
                const float2 s = l2 < kTotalEdge * l1 ? (-dot(strong, b) / l1) * strong
                                                     : -float2(a22 * b.x - a12 * b.y, a11 * b.y - a12 * b.x) / (a11 * a22 - a12 * a12);
                if (!all(isfinite(s)) || l1 <= kTotalDamp * 4.0) rf_go = 0u;
                else rf_state.xy = clamp(v + s, raw_ref - kRefineReach, raw_ref + kRefineReach);
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0) {
        const bool better = rf_state.w < rf_state.z && any(rf_best != raw_ref);
        u_hist[tile] = better ? float4(rf_best, key_ref, rf_count) : float4(0, 0, 0, 0);
        u_enc[tile] = float4(rf_detail, rf_state.w);
    }
}
// One tile's answer from 32 pixels is off by a quarter pixel here and there, and the pixels of a surface took the mean of
// the tiles around them, where a plain tile, or one with detail in one direction only, counted as much as a good one.
// So the tiles of one surface are solved together, each with what its own detail can tell, are measured once more at the
// answer they share, and solved together again (saved recordings, 2026-12-29: 0.19 px off the true motion -> 0.15, and
// neighbours disagree by 0.09 px instead of 0.14).
// t_tiles: vector, depth key, pixels (0: no answer); t_hist: the detail, pixels x (xx, xy, yy) with the light change taken out,
// and the error; again: t_prior_raster has the slope of the error at the vector (xy) and the error there (z).
bool refine_together(int2 tile, float2 raw_ref, float key_ref, bool again, out float2 joined) {
    const int2 tiles = int2((w + REFINE_TILE - 1u) / REFINE_TILE, (h + REFINE_TILE - 1u) / REFINE_TILE);
    float3 sa = 0;
    float2 sr = 0, sv = 0;
    float k_sum = 0, kn_sum = 0;
    [unroll] for (int oy = -1; oy <= 1; ++oy) [unroll] for (int ox = -1; ox <= 1; ++ox) {
        const int2 t = tile + int2(ox, oy);
        if (any(t < 0) || any(t >= tiles)) continue;
        const float4 tv = t_tiles[t];
        if (!(tv.w > 0.0) || any(abs(tv.xy - raw_ref) > kRefineReach + 0.001)) continue;
        if (key_ref != 0.0 && tv.z != 0.0 && abs(tv.z - key_ref) > kRefineNear) continue;
        const float4 detail = t_hist[t];
        float2 slope = 0;
        float e = detail.w;
        if (again) { const float3 look = t_prior_raster[t].xyz; slope = look.xy; e = look.z; }
        const float k = (1.0 - abs(float(ox)) / 1.5) * (1.0 - abs(float(oy)) / 1.5) / (e * e + 1.0 / (255.0 * 255.0));
        sa += k * detail.xyz;
        sr += k * (float2(dot(detail.xy, tv.xy), dot(detail.yz, tv.xy)) - tv.w * slope);
        sv += k * tv.xy;
        k_sum += k; kn_sum += k * tv.w;
    }
    joined = raw_ref;
    if (!(k_sum > 0.0)) return false;
    const float2 mean = sv / k_sum;
    const float damp = kTotalDamp * kn_sum, a11 = sa.x + damp, a22 = sa.z + damp, a12 = sa.y;
    const float2 b = sr - float2(dot(sa.xy, mean), dot(sa.yz, mean));
    const float2 change = float2(a22 * b.x - a12 * b.y, a11 * b.y - a12 * b.x) / (a11 * a22 - a12 * a12);
    joined = clamp(all(isfinite(change)) ? mean + change : mean, raw_ref - kRefineReach, raw_ref + kRefineReach);
    return true;
}
// u3: the joined vector, depth key and pixels; u0: the slope of the error at it, and the error.
[numthreads(8, 4, 1)]
void refine_join(uint3 group : SV_GroupID, uint3 at : SV_GroupThreadID, uint lane : SV_GroupIndex) {
    const uint2 tile = refine_listed(group.xy), base = tile * REFINE_TILE, px = base + uint2(at.x, 2u * at.y + (at.x & 1u));
    const uint2 ref = min(base + REFINE_TILE / 2u, uint2(w - 1u, h - 1u));
    const float2 raw_ref = t_raw[ref];
    const float key_ref = t_color[ref].a;
    if (lane == 0) {
        float2 v = raw_ref;
        rf_go = 0u;
        [branch] if (tile.x != 0xffffu) { if (refine_together(tile, raw_ref, key_ref, false, v)) rf_go = 1u; }
        rf_best = v;
    }
    GroupMemoryBarrierWithGroupSync();
    if (rf_go == 0u) { // the same shared word for every thread, after the barrier
        if (lane == 0 && tile.x != 0xffffu) { u_hist[tile] = 0; u_enc[tile] = 0; } // u_enc too: refine_settle read the proof of an earlier picture there
        return;
    }
    const float2 v = rf_best;
    const float2 camera = raw_ref - t_res[ref];
    float d = 0, dc = 0, n = 0;
    float2 g = 0;
    [branch] if (rf_member(px, raw_ref, key_ref)) {
        const float2 p = float2(px) + 0.5 - float2(jitter_x, jitter_y);
        g = 0.5 * float2(cur_luma(p + float2(1, 0)) - cur_luma(p - float2(1, 0)), cur_luma(p + float2(0, 1)) - cur_luma(p - float2(0, 1)));
        const float c = cur_luma(p);
        d = prev_luma(p + v) - c;
        dc = prev_luma(p + camera) - c;
        n = 1;
    }
    rf_sum[0][lane] = n; rf_sum[1][lane] = g.x; rf_sum[2][lane] = g.y;
    rf_sum[3][lane] = d; rf_sum[4][lane] = d * d; rf_sum[5][lane] = d * g.x; rf_sum[6][lane] = d * g.y;
    rf_sum[7][lane] = dc; rf_sum[8][lane] = dc * dc;
    GroupMemoryBarrierWithGroupSync();
    [branch] if (lane < 9u) {
        float sum = 0;
        [unroll] for (uint i = 0; i < REFINE_LANES; ++i) sum += rf_sum[lane][i];
        rf_sum[lane][0] = sum;
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0) {
        const float count = rf_sum[0][0];
        const bool enough = count >= 8.0;
        const float2 mg = float2(rf_sum[1][0], rf_sum[2][0]) / max(count, 1.0);
        const float md = rf_sum[3][0] / max(count, 1.0);
        u_hist[tile] = enough ? float4(v, key_ref, count) : float4(0, 0, 0, 0);
        const float error = sqrt(max(rf_sum[4][0] / max(count, 1.0) - md * md, 0.0));
        // The whole tile's pictures: does the motion explain them clearly better than the camera's?
        const float mc = rf_sum[7][0] / max(count, 1.0), camera_error = sqrt(max(rf_sum[8][0] / max(count, 1.0) - mc * mc, 0.0));
        const bool better = enough && error <= 0.65 * camera_error && error <= 0.04 && length(v - camera) >= 0.25;
        u_enc[tile] = float4(float2(rf_sum[5][0], rf_sum[6][0]) / max(count, 1.0) - mg * md, error, better ? 1.0 : 0.0);
    }
}
// u3: what accept reads (refined_vector): the vector, the depth key, 1 (0: no answer; 2: proven).
// Proven: the tile's own pictures speak for the motion (refine_join), so do those of at least four of the eight tiles
// two away, for the same motion, and the motion is not the step between the two pictures' samples. Without the
// neighbours, scattered bits of roof edge and floor moved; the last of them moved by that very step
// (saved recordings, 2026-12-29).
[numthreads(64, 1, 1)]
void refine_settle(uint3 id : SV_DispatchThreadID) {
    const uint2 tile = refine_listed(uint2(id.x, 0));
    if (tile.x == 0xffffu) return;
    const uint2 ref = min(tile * REFINE_TILE + REFINE_TILE / 2u, uint2(w - 1u, h - 1u));
    const float key_ref = t_color[ref].a;
    float2 v;
    const bool found = refine_together(tile, t_raw[ref], key_ref, true, v);
    bool proven = found && t_prior_raster[tile].w > 0.5;
    [branch] if (proven) {
        const int2 tiles = int2((w + REFINE_TILE - 1u) / REFINE_TILE, (h + REFINE_TILE - 1u) / REFINE_TILE);
        uint alike = 0;
        [unroll] for (int oy = -2; oy <= 2; oy += 2) [unroll] for (int ox = -2; ox <= 2; ox += 2) {
            const int2 t = int2(tile) + int2(ox, oy);
            if ((ox == 0 && oy == 0) || any(t < 0) || any(t >= tiles)) continue;
            const float4 other = t_tiles[t];
            if (other.w > 0.0 && t_prior_raster[t].w > 0.5 && length(other.xy - v) <= 0.5) ++alike;
        }
        const float2 own = v - (t_raw[ref] - t_res[ref]), jitter_step = -float2(history_dx, history_dy), off = own - jitter_step;
        const bool grid_locked = any(jitter_step != 0.0) && length(own) <= 1.5 && length(off - round(off)) <= 0.15;
        proven = alike >= 4u && !grid_locked;
    }
    u_hist[tile] = found ? float4(v, key_ref, proven ? 2 : 1) : float4(0, 0, 0, 0);
}
// The finer residual is handed on in the search's own residual picture, and only where there is one: after accept, the
// pixels of the tiles that have an answer, or lie beside one, take what accept judged (refined_vector, the same call
// on the same values). Everywhere else the picture stays as the search wrote it, and nothing is written at all.
// refine_hand_ask: t_tiles the settled answers; u2 the list. refine_hand: t0 the raw raster, t1 raw, t3 its validity,
// t8 the list, t_tiles; u0 the residual, read and written at the thread's own pixel only.
[numthreads(8, 8, 1)]
void refine_hand_ask(uint3 id : SV_DispatchThreadID) {
    const int2 tiles = int2((w + REFINE_TILE - 1u) / REFINE_TILE, (h + REFINE_TILE - 1u) / REFINE_TILE);
    if (any(int2(id.xy) >= tiles)) return;
    bool answered = false;
    [unroll] for (int oy = -1; oy <= 1; ++oy) [unroll] for (int ox = -1; ox <= 1; ++ox) {
        const int2 t = int2(id.xy) + int2(ox, oy);
        if (all(t >= 0) && all(t < tiles) && t_tiles[t].w > 0.0) answered = true;
    }
    if (!answered) return;
    uint n;
    u_cnt.InterlockedAdd(12, 1u, n);
    u_cnt.Store(16u + 4u * n, id.x | (id.y << 16));
    if (n == 0u) u_cnt.Store(8, 1u);
    uint before;
    if (n < ASK_ROW) u_cnt.InterlockedMax(0, n + 1u, before);
    if (n % ASK_ROW == 0u) u_cnt.InterlockedMax(4, n / ASK_ROW + 1u, before);
}
RWTexture2D<float2> u_fine : register(u0); // refine_hand only
[numthreads(8, 8, 1)]
void refine_hand(uint3 group : SV_GroupID, uint3 at : SV_GroupThreadID, uint lane : SV_GroupIndex) {
    const uint2 tile = refine_listed(group.xy);
    read_tiles(lane, tile, tile.x != 0xffffu);
    GroupMemoryBarrierWithGroupSync();
    if (tile.x == 0xffffu) return;
    const uint2 px = tile * REFINE_TILE + at.xy;
    if (px.x >= w || px.y >= h) return;
    const float v = t_valid[px];
    const float2 raw = t_raw[px], r = u_fine[px];
    // accept's own first questions: where it never asked the tiles, the search's residual stays.
    if (!(v > 0.0 && v <= 1.0) || any(isnan(r)) || any(isnan(raw)) || any(isinf(r)) || any(isinf(raw)) || length(r) < snap_px) return;
    float2 fine;
    bool sure;
    if (refined_vector(px, raw, fine, sure)) { const float2 camera = raw - r; u_fine[px] = fine - camera; }
}
bool window_two_way(Window win) {
    float a11 = win.a.x + kTotalDamp, a22 = win.a.z + kTotalDamp, a12 = win.a.y;
    float mid = 0.5 * (a11 + a22);
    float spread = sqrt(max(0.0, 0.25 * (a11 - a22) * (a11 - a22) + a12 * a12));
    return !(mid - spread < kTotalEdge * (mid + spread));
}
// The vector that explains the window best, among the refined hypothesis `hyp` and the refined
// search vector (total_motion.hpp BestVector). False: the pictures cannot measure here (flat, or
// neither explains them). e_with: the error `hyp` leaves exactly; limit: what counts as explaining;
// e_snap: the least error `hyp` leaves within its refinement's bound (the sampling snap's range).
// eng / e_eng: the search's (the engine's) vector after its refinement and the error it leaves; e_eng < 0
// when it was not refined (a flat window, or no vector other than `hyp`) (total_motion.hpp EngineAnswer).
bool best_vector(float2 p, float2 hyp, bool raw_on, float2 raw, bool match_light,
                 out float2 best, out float e_best, out float e_with, out float limit, out float e_snap,
                 out float2 eng, out float e_eng) {
    best = hyp; e_best = 0; e_with = 0; limit = 0; e_snap = 0; eng = 0; e_eng = -1.0;
    Window win = window_at(p, match_light);
    bool textured = win.contrast >= kTotalTextureMin && (!match_light || win.a.x + win.a.z >= kTotalDamp);
    if (textured) {
        float4 z = refine(p, hyp, win, match_light);
        best = z.xy; e_best = z.z; e_snap = z.z; e_with = z.w;
        if (raw_on && any(raw != hyp)) {
            float4 r = refine(p, raw, win, match_light);
            if (r.z <= z.z) { best = r.xy; e_best = r.z; }
            eng = r.xy; e_eng = r.z;
        }
        // Explaining the picture: a small error in itself and small beside the window's own contrast.
        limit = min(kTotalImageAbs, kTotalImageRel * win.contrast);
    }
    return textured && e_best <= limit;
}
)" R"(
// ---- The screen's own motion. core/screen_motion.hpp is these programs on the CPU (and says why
// they exist and what the eleven terms are); the two are kept in step by hand: same samples, same
// terms, same weights, same order of decisions, same constants.
// VARIANT: motion/screen-fit
// The fit's programs and `measure` read three of the residual path's constants under other names
// (their own meaning is not used by them, and the block stays the 28 words every user binds):
#define depth_far history_dx  // the depth value at the far end: 0 for reversed depth, 1 otherwise
#define fit_scale history_dy  // fit_accum: this step's weight scale in pixels; 0 = the plain first step
//      mode                     fit_solve: 0 a solving step, 1 the final evaluation, 2 the depth groups' split
#define fit_shift float2(dj_x, dj_y) // fit_sample, fit_accum: from a pixel's centre to the centre of its shading block (VARIANT motion/screen-fit/block-centres)
#define fit_flags frame_reset // fit_accum, fit_solve: 1 this pass is the last one the host asks for; 2 a tile that contradicts the fit must have the pictures' word for it (VARIANT motion/region-confirmed-by-pictures)
#define fit_row cnt_off       // which group of depths this fit is: 0 the far group (every depth when there is no split), 1 the near group
#define fit_tile_now agree_px  // the tile scale of the weights this pass uses; 0 no tile weights at all; under 0 none yet at this step
#define fit_tile_next agree_cos // the tile scale of the weights this pass leaves for the next; 0 or less: every weight 1
#define sample_code have_hist  // measure: block x | block y << 8 | pick x << 16 | pick y << 24; 0 = every pixel (accept's own words)
#define sample_size agree_min  // measure, sampled: the grid of kept pixels, width | height << 16
#define undecided_engine cost_max // measure: 1 = where the picture check is undecided the engine's refined vector may answer
#define neighbour_aux image_margin // measure: > 0.5 also writes the pixel's hypothesis and decision to u_hist (VARIANT motion/neighbour-motion, nb_apply)
                                  // (VARIANT motion/engine-answer-where-undecided); 0 = the screen's motion always does there
static const float kFitLeastDivisor = 0.25; // screen_motion.hpp kLeastDivisor
static const float kFitRobust = 1.5, kFitMinSamples = 256.0, kFitMinAgree = 0.5, kFitMaxVector = 512.0, kFitDamping = 1e-4;
static const float kFitTileFinal = 0.1, kFitTileNoise = 9.0; // screen_motion.hpp Params::tile_final_px, tile_noise
// screen_motion.hpp LayerParams and kDepthBins.
#define FIT_BINS 50
static const uint kFitGapBins = 3u, kFitNearSpan = 6u;
static const float kFitGapStray = 0.002;
#define FIT_TERMS 11
#define FIT_PAIRS 66   // the normal matrix's upper triangle, row by row
#define FIT_COUNT 77   // confirmed samples
#define FIT_ENERGY 78  // their robust error at the current terms
#define FIT_INLIERS 79 // those within kFitRobust of the model
#define FIT_NEAREST 80     // the largest depth distance among those (a maximum, not a sum)
#define FIT_VALUES 81
// The fit's buffer (u_cnt in fit_accum and fit_solve), in words: 0..10 the terms, 11 nearness_limit,
// 12 valid, 13 confirmed samples, 14 those agreeing, 15 their mean robust error, 16 the fit failed
// (too few samples, or a step could not be solved), 17 steps solved, 18 the stop state (FIT_STOP: 0
// solving; 1 the last step no longer moved its samples, so the next pass over them is the final
// evaluation; 2 that pass is in the buffer and the remaining passes do nothing); from FIT_HEAD each
// thread group's FIT_VALUES partial sums, and after the last group's each group's FIT_TILE words. A
// thread group is one TILE of 8 x 8 samples (screen_motion.hpp TileGrid). Its tile words: the sums
// over its samples of w rx, w ry, w, w r^2 with the sample weight alone, as this pass found them,
// the tile's weight for the next pass (fit_solve writes it; screen_motion.hpp WeighTiles), and from
// word 5 the own vectors of the tile's samples that move together (those within kFitRegionReach of its
// best supported sample; screen_motion.hpp Together), every one counting alike: how many, the sums of
// x, y and x^2 + y^2, the least and the largest nearness among them, the sums of w and w r^2 over them
// alone, and last how many samples the tile measured in all (screen_motion.hpp TileGrid un..uhi, iw,
// i2, uall: measured motion by region). Words 14..16 hold the count and minimum and maximum nearness
// of the two-dimensional observations that agree with the fitted perspective motion. Word 17: how many of
// the samples that move together confirm on the pictures that the tile's own motion explains them clearly
// better than the fit's does (fit_errors), plus kFitWholeMark when those samples' summed error is clearly less
// with the tile's motion. Words 5 to 17 are written by the pass that is the final evaluation alone.
// After the final evaluation word 18 also carries, above its low byte: bit 8 the fit is not a camera's
// movement, bits 9..19 the tiles that contradict it, bits 20..31 the tiles that speak for themselves
// (both capped). Word 17 then carries, above its low byte, the tiles whose samples' vectors contradicted the
// fit and whose pictures did not confirm it (capped at 65535): they follow the fit.
// Word 19: the nearness that parts the far group from the near group; 0 with one group
// (screen_motion.hpp FindSplit). fit_solve's mode 2 writes it and the fits of both groups read it.
#define FIT_HEAD 20
#define FIT_STOP 18
#define FIT_SPLIT 19
#define FIT_TILE 18
#define FIT_GATHER (FIT_VALUES + 16) // model values, tile residuals, region observations and support for the perspective fit
// screen_motion.hpp "A guess only where the picture does not contradict it": Params::consensus_px,
// consensus_share, region_samples, region_spread_px, region_reach_px, region_share.
static const float kFitConsensus = 0.5, kFitConsensusShare = 0.15, kFitRegionSamples = 8.0, kFitRegionSpread = 0.5, kFitRegionReach = 1.0, kFitRegionShare = 0.6;
// The model texture below its two rows of terms: per group of depths (row) four planes of one texel
// per tile, each `down` rows high. Plane 0: the tile's own measured motion; plane 1: the least and the
// largest nearness of its samples; plane 2: x 1 unless the tile speaks and contradicts the fit,
// y 1 when the tile speaks for itself (a texel never written reads 0: neither). Plane 3 says WHY a tile
// is silent, for the log and the tests: the samples it measured, and how many of them move together
// (plane 0 holds their mean whenever there are any; only plane 2 says whether the tile speaks).
uint fit_tiles_down() { return (gh + 7u) / 8u; }
uint2 fit_plane(uint tx, uint ty, uint row, uint plane) { return uint2(tx, 2u + (row * 4u + plane) * fit_tiles_down() + ty); }
// Append two depth-range planes after the existing eight diagnostic planes.
uint2 supported_depth_at(uint tx, uint ty, uint row) { return uint2(tx, 2u + (8u + row) * fit_tiles_down() + ty); }
uint fit_tiles_across() { return (gw + 7u) / 8u; }
uint fit_tiles() { return fit_tiles_across() * ((gh + 7u) / 8u); }
// The tile word a gathered tile value is kept in: 0..3 as they are, word 4 is the weight, the rest follow it.
uint fit_tile_slot(uint k) { return k < 4u ? k : k + 1u; }
uint fit_tile_word(uint tile, uint k) { return (FIT_HEAD + fit_tiles() * FIT_VALUES + tile * FIT_TILE + k) * 4; }
// Whether a sample of this nearness belongs to the group this fit is for (screen_motion.hpp Window).
bool fit_holds(float nearness, float split) { return fit_row == 0u ? (split <= 0.0 || nearness < split) : (split > 0.0 && nearness >= split); }
static const float kFitConverged = 0.001; // screen_motion.hpp Params::converged_px
bool fin(float a) { return (asuint(a) & 0x7fffffffu) < 0x7f800000u; }
// Match screen_motion.hpp Usable/Window before either fitting or binning.
// A zero distance (sky) is valid. A negative distance cannot belong to a depth group.
bool fit_usable(float4 a) {
    return a.w > 0.5 && fin(a.x) && fin(a.y) && fin(a.z) &&
           a.z >= 0.0 && a.z < 3.0e38 && abs(a.x) < kFitMaxVector && abs(a.y) < kFitMaxVector;
}
// A depth value's distance from the far end; 0 for a value that is not a depth.
float nearness_of(float d) { return fin(d) && d >= 0.0 && d <= 1.0 ? abs(d - depth_far) : 0.0; }
// The two rows of one position's terms (screen_motion.hpp Terms).
void fit_terms(float2 p, float nearness, out float bu[FIT_TERMS], out float bv[FIT_TERMS]) {
    float sc = 2.0 / float(h);
    float X = (p.x - 0.5 * float(w)) * sc, Y = (p.y - 0.5 * float(h)) * sc;
    bu[0] = 1; bu[1] = X; bu[2] = Y; bu[3] = 0; bu[4] = 0; bu[5] = 0; bu[6] = X * X; bu[7] = X * Y; bu[8] = nearness; bu[9] = 0;   bu[10] = nearness * X;
    bv[0] = 0; bv[1] = 0; bv[2] = 0; bv[3] = 1; bv[4] = X; bv[5] = Y; bv[6] = X * Y; bv[7] = Y * Y; bv[8] = 0;   bv[9] = nearness; bv[10] = nearness * Y;
}
// The exact motion (screen_motion.hpp Perspective): 1 / the divisor at a position, from terms 6, 7 and 10.
// `follows`: 1 while the divisor follows the terms, 0 where it is held at its least.
float fit_divide(float2 p, float nearness, float a6, float a7, float c3, out float3 place, out float follows) {
    const float s = 2.0 / float(h);
    place = float3((p.x - 0.5 * float(w)) * s, (p.y - 0.5 * float(h)) * s, nearness);
    const float d = 1.0 - dot(float3(a6, a7, c3), place) * s;
    follows = d > kFitLeastDivisor ? 1.0 : 0.0;
    return 1.0 / max(d, kFitLeastDivisor);
}
// Evaluate the vector and its projective basis at the same block centre.
uint2 fit_location(uint2 cell) {
    return cell * block + block / 2;
}
// Where a sample is taken in the stabilised pictures: the centre of the shading block its pixel is in
// (screen_motion.hpp SampleShift says why; without block shading this is the pixel's own centre).
float2 fit_position(uint2 pixel) { return float2(pixel) + 0.5 + fit_shift - float2(jitter_x, jitter_y); }
)" R"(
// VARIANT: motion/region-confirmed-by-pictures (screen_motion.hpp Confirm, total_motion.hpp WindowErrors)
// The picture error the sample's window at p is left with by `with_fit` (x) and by `own` (y): refine's nine
// places and the error it uses for a sample (each difference less the window's mean difference, so a change of
// light is not a movement). 27 reads. "Clearly better" is the margin a pixel's own vector needs against the
// screen's motion (kTotalStillRatio), for one sample and for a tile's samples summed.
static const float kFitWholeMark = 1024.0; // tile word 17: added to the votes (at most 64) when the tile's samples confirm as a whole
float2 fit_errors(float2 p, float2 with_fit, float2 own) {
    float ef[9], eo[9];
    float mf = 0, mo = 0;
    [unroll] for (int j = -1; j <= 1; ++j) {
        [unroll] for (int i = -1; i <= 1; ++i) {
            const int k = (j + 1) * 3 + (i + 1);
            const float2 at = p + float2(2 * i, 2 * j);
            const float c = cur_luma(at);
            ef[k] = prev_luma(at + with_fit) - c;
            eo[k] = prev_luma(at + own) - c;
            mf += ef[k];
            mo += eo[k];
        }
    }
    mf /= 9.0;
    mo /= 9.0;
    float sf = 0, so = 0;
    [unroll] for (int k2 = 0; k2 < 9; ++k2) { sf += abs(ef[k2] - mf); so += abs(eo[k2] - mo); }
    return float2(sf, so);
}
// One sample per 8x8 block, near its centre: the best vector itself, with no preference for
// stillness (total_motion.hpp SamplePixel). t_color is bound as the depth; u_enc as the fit's grid
// (RGBA32F, one texel per block): xy the vector, z the depth's distance from its far end, w 1 when
// the pictures confirm the vector and 2 when its window also shows movement both ways (only such a
// sample may speak for its region; screen_motion.hpp Sample::two_way).
[numthreads(8, 8, 1)]
void fit_sample(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gw || id.y >= gh) return;
    uint2 c = fit_location(id.xy);
    float4 o = 0;
    bool cut = has_cost == 2 && (t_cost[int2(1, 0)] & 15u) != 0; // a scene change: no vector of this pair means anything
    if (!cut && c.x < w && c.y < h) {
        float ev = t_valid[c];
        float2 raw = t_raw[c];
        bool have_raw = ev > 0.0 && ev <= 1.0 && !any(isnan(raw)) && !any(isinf(raw));
        float2 p = fit_position(c);
        float2 q = p + raw;
        bool raw_on = have_raw && q.x >= 0.0 && q.y >= 0.0 && q.x <= float(w) && q.y <= float(h);
        float2 best; float e_best, e_with, limit, e_snap;
        // A coherent brightness change is not a shift. Without this, a
        // changing light on a strong slope biases the fitted camera motion.
        float2 eng_unused; float e_eng_unused;
        bool confirmed = best_vector(p, float2(0, 0), raw_on, raw, true, best, e_best, e_with, limit, e_snap, eng_unused, e_eng_unused);
        o = float4(best, nearness_of(t_color[c].x), !confirmed ? 0.0 : window_two_way(window_at(p, true)) ? 2.0 : 1.0);
    }
    u_enc[id.xy] = o;
}
// One pass over the samples at the buffer's terms (screen_motion.hpp Accumulate): 64 samples a
// thread group, their sums stored per group. t_hist is bound as the fit's grid. Each lane writes
// its own sample's values, then lane t sums value t (and t + 64) over the group's samples in lane
// order: one barrier, and the 81 sums are made and stored side by side.
groupshared float gf[64 * FIT_GATHER];
groupshared uint gc[64]; // bit 0: the lane's sample is used; bit 1: it shows movement both ways
groupshared uint gsup[64]; // how many of the tile's samples lie within kFitRegionReach of this lane's
[numthreads(64, 1, 1)]
void fit_accum(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    // The fit has stopped and its final pass is already in the buffer: nothing to do. (No lane
    // leaves before the barrier.)
    const uint stopped = u_cnt.Load(FIT_STOP * 4) & 255u;
    const bool idle = stopped >= 2u || (fit_row==1u && u_cnt.Load(FIT_SPLIT * 4)==0u);
    // The pass whose sums become the final evaluation: the fit stopped moving, or the host's last pass. What the tiles say
    // for themselves (their words 5 to 17) is read from this pass alone and does not depend on the terms, so the search
    // for the samples that move together, 64 against 64, is made in this pass only.
    const bool final_pass = !idle && (stopped == 1u || (fit_flags & 1u) != 0u);
    const uint across = fit_tiles_across();
    const uint2 cell = uint2((gid.x % across) * 8u + (gi & 7u), (gid.x / across) * 8u + (gi >> 3));
    uint used = 0u;
    float2 fit_here = 0; // the fit's motion at this lane's sample, at the terms this pass has
    if (!idle && cell.x < gw && cell.y < gh) {
        const float4 a = t_hist[cell];
        if (fit_usable(a) && fit_holds(a.z, asfloat(u_cnt.Load(FIT_SPLIT * 4)))) {
            used = a.w > 1.5 ? 3u : 1u; // bit 1: shows movement both ways, and may speak for the tile
            const uint base = gi * FIT_GATHER;
            const float2 p = fit_position(fit_location(cell));
            float bu[FIT_TERMS], bv[FIT_TERMS];
            fit_terms(p, a.z, bu, bv);
            float2 m = 0;
            [unroll] for (uint k = 0; k < FIT_TERMS; ++k) m += asfloat(u_cnt.Load(k * 4)) * float2(bu[k], bv[k]);
            float3 place; float follows;
            const float inv = fit_divide(p, a.z, asfloat(u_cnt.Load(6 * 4)), asfloat(u_cnt.Load(7 * 4)), asfloat(u_cnt.Load(10 * 4)), place, follows);
            m *= inv;
            // The rows become the motion's derivatives with respect to the terms.
            const float2 lean = m * (follows * 2.0 / float(h));
            bu[6] += lean.x * place.x; bu[7] += lean.x * place.y; bu[10] += lean.x * place.z;
            bv[6] += lean.y * place.x; bv[7] += lean.y * place.y; bv[10] += lean.y * place.z;
            [unroll] for (uint kd = 0; kd < FIT_TERMS; ++kd) { bu[kd] *= inv; bv[kd] *= inv; }
            const float2 r = a.xy - m;
            fit_here = m;
            const float rr = dot(r, r), c2 = kFitRobust * kFitRobust;
            // 1 / (1 + r^2 / s^2)^2: its pull on the fit falls as 1 / r^3 (screen_motion.hpp).
            const float qw = fit_scale > 0.0 ? 1.0 / (1.0 + rr / (fit_scale * fit_scale)) : 1.0;
            // The tile's weight, made from the pass before this one (screen_motion.hpp WeighTiles).
            const float tile = fit_tile_now > 0.0 ? asfloat(u_cnt.Load(fit_tile_word(gid.x, 4))) : 1.0;
            const float ws = qw * qw, wgt = ws * tile;
            uint idx = 0;
            [unroll] for (uint ia = 0; ia < FIT_TERMS; ++ia) {
                [unroll] for (uint ib = ia; ib < FIT_TERMS; ++ib) { gf[base + idx] = wgt * (bu[ia] * bu[ib] + bv[ia] * bv[ib]); ++idx; }
            }
            // The right-hand side holds what the terms so far leave unexplained: each step solves for a correction.
            [unroll] for (uint ic = 0; ic < FIT_TERMS; ++ic) gf[base + FIT_PAIRS + ic] = wgt * (bu[ic] * r.x + bv[ic] * r.y);
            const bool agrees = rr <= c2;
            gf[base + FIT_COUNT] = 1.0;
            gf[base + FIT_ENERGY] = 0.5 * rr / (1.0 + rr / c2);
            gf[base + FIT_INLIERS] = agrees ? 1.0 : 0.0;
            // The model is asked no nearer than the nearest agreeing sample of a tile that still holds the fit.
            gf[base + FIT_NEAREST] = agrees && tile > 0.5 ? a.z : 0.0;
            // This pass's own disagreement for the tile, with the sample weight alone.
            gf[base + FIT_VALUES + 0] = ws * r.x;
            gf[base + FIT_VALUES + 1] = ws * r.y;
            gf[base + FIT_VALUES + 2] = ws;
            gf[base + FIT_VALUES + 3] = ws * rr;
            // The sample's own vector, every sample counting alike (measured motion by region).
            gf[base + FIT_VALUES + 4] = 1.0;
            gf[base + FIT_VALUES + 5] = a.x;
            gf[base + FIT_VALUES + 6] = a.y;
            gf[base + FIT_VALUES + 7] = dot(a.xy, a.xy);
            gf[base + FIT_VALUES + 8] = a.z; // the least of the tile
            gf[base + FIT_VALUES + 9] = a.z; // the largest
            gf[base + FIT_VALUES + 10] = ws;
            gf[base + FIT_VALUES + 11] = ws * rr;
            // Independent two-dimensional observations supporting the fitted motion at
            // each sample's own depth, even when perspective changes across this tile.
            gf[base + FIT_VALUES + 13] = 1.0;
            gf[base + FIT_VALUES + 14] = a.z;
            gf[base + FIT_VALUES + 15] = a.z;
            gf[base + FIT_VALUES + 12] = 1.0; // all the tile measured both ways
        }
    }
    gc[gi] = used;
    GroupMemoryBarrierWithGroupSync();
    // The tile's samples that move together (screen_motion.hpp Together): each lane counts the samples within
    // reach of its own, the best supported sample (the first of equals) is the centre, and the own-vector sums
    // take only the samples within reach of it.
    const float reach2 = kFitRegionReach * kFitRegionReach;
    uint support = 0u;
    [branch] if (final_pass && (used & 2u) != 0u) {
        const float2 mine = float2(gf[gi * FIT_GATHER + FIT_VALUES + 5], gf[gi * FIT_GATHER + FIT_VALUES + 6]);
        [loop] for (uint other = 0; other < 64; ++other) {
            if ((gc[other] & 2u) != 0u) {
                const float2 dv = float2(gf[other * FIT_GATHER + FIT_VALUES + 5], gf[other * FIT_GATHER + FIT_VALUES + 6]) - mine;
                support += dot(dv, dv) <= reach2 ? 1u : 0u;
            }
        }
    }
    gsup[gi] = support;
    GroupMemoryBarrierWithGroupSync();
    uint best = 0u, most = 0u;
    if (!idle) {
        [branch] if (final_pass) [loop] for (uint cand = 0; cand < 64; ++cand) { if (gsup[cand] > most) { most = gsup[cand]; best = cand; } }
        const float2 centre = float2(gf[best * FIT_GATHER + FIT_VALUES + 5], gf[best * FIT_GATHER + FIT_VALUES + 6]);
        [unroll] for (uint part = 0; part < 2; ++part) {
            const uint t = gi + part * 64;
            [branch] if (t < FIT_VALUES + 4 || (final_pass && t < FIT_GATHER)) {
                const bool least = t == FIT_VALUES + 8 || t == FIT_VALUES + 14;
                const bool largest = t == FIT_NEAREST || t == FIT_VALUES + 9 || t == FIT_VALUES + 15;
                const bool together = t >= FIT_VALUES + 4 && t <= FIT_VALUES + 11, both_ways = t >= FIT_VALUES + 4;
                float sum = least ? 3.0e38 : 0.0;
                [loop] for (uint lane = 0; lane < 64; ++lane) {
                    if (gc[lane] != 0u) {
                        bool counts = !both_ways || (gc[lane] & 2u) != 0u;
                        if (t >= FIT_VALUES + 13) counts = counts && gf[lane * FIT_GATHER + FIT_INLIERS] > 0.0;
                        if (counts && together) {
                            const float2 dc = float2(gf[lane * FIT_GATHER + FIT_VALUES + 5], gf[lane * FIT_GATHER + FIT_VALUES + 6]) - centre;
                            counts = most != 0u && dot(dc, dc) <= reach2;
                        }
                        if (!counts) continue;
                        const float x = gf[lane * FIT_GATHER + t];
                        sum = largest ? max(sum, x) : least ? min(sum, x) : sum + x;
                    }
                }
                if (t < FIT_VALUES) u_cnt.Store((FIT_HEAD + gid.x * FIT_VALUES + t) * 4, asuint(sum));
                else u_cnt.Store(fit_tile_word(gid.x, fit_tile_slot(t - FIT_VALUES)), asuint(sum));
            }
        }
    }
    // VARIANT: motion/region-confirmed-by-pictures (screen_motion.hpp Confirm says why).
    // In the final pass each sample that moves together with its tile asks the two pictures whether the tile's own motion explains
    // its window clearly better than the fit's motion does. fit_solve lets a tile contradict the fit only
    // with kFitRegionSamples such samples, or, past the sampling snap's range, when those samples' errors
    // summed say so. The tile's own motion here is the mean fit_solve forms from the same samples.
    const bool ask = final_pass && (fit_flags & 2u) != 0u;
    float2 vote = float2(0.0, -1.0); // y < 0: this lane has no say
    [branch] if (ask && (used & 2u) != 0u) {
        const float2 centre2 = float2(gf[best * FIT_GATHER + FIT_VALUES + 5], gf[best * FIT_GATHER + FIT_VALUES + 6]);
        float together_n = 0;
        float2 together_sum = 0;
        [loop] for (uint lane3 = 0; lane3 < 64; ++lane3) {
            if ((gc[lane3] & 2u) != 0u) {
                const float2 v3 = float2(gf[lane3 * FIT_GATHER + FIT_VALUES + 5], gf[lane3 * FIT_GATHER + FIT_VALUES + 6]);
                const float2 d3 = v3 - centre2;
                if (dot(d3, d3) <= reach2) { together_n += 1.0; together_sum += v3; }
            }
        }
        const float2 own = float2(gf[gi * FIT_GATHER + FIT_VALUES + 5], gf[gi * FIT_GATHER + FIT_VALUES + 6]);
        const float2 d4 = own - centre2;
        [branch] if (most != 0u && together_n >= kFitRegionSamples && dot(d4, d4) <= reach2)
            vote = fit_errors(fit_position(fit_location(cell)), fit_here, together_sum / together_n);
    }
    // The two errors go where the gathered values were: every lane is done with those after this barrier. Group
    // memory of their own made every pass of the fit slower, not only this one (0.07 to 0.12 ms a picture on an
    // RTX card at 3440 x 1440, measured 2026-12-24).
    GroupMemoryBarrierWithGroupSync();
    gf[gi * 2u] = vote.x;
    gf[gi * 2u + 1u] = vote.y;
    GroupMemoryBarrierWithGroupSync();
    if (final_pass && gi == 0u) {
        float votes = 0.0;
        float2 sum = 0;
        [branch] if (ask) [loop] for (uint lane4 = 0; lane4 < 64; ++lane4) {
            const float2 e = float2(gf[lane4 * 2u], gf[lane4 * 2u + 1u]);
            if (e.y >= 0.0) { sum += e; votes += e.x > 0.0 && e.y <= kTotalStillRatio * e.x ? 1.0 : 0.0; } // nothing is clearly better than no error
        }
        const bool whole = sum.x > 0.0 && sum.y <= kTotalStillRatio * sum.x;
        u_cnt.Store(fit_tile_word(gid.x, 17), asuint(votes + (whole ? kFitWholeMark : 0.0)));
    }
}
)" R"(
// One thread group: the groups' sums reduced, then one step of the fit (screen_motion.hpp Solve:
// the scaled, damped normal equations by Cholesky, as a correction to the terms) or, with mode 1,
// the final evaluation (screen_motion.hpp Fit's last pass). u_enc is bound as the model `measure`
// reads (RG32F, 9 x 2; row fit_row: 0 the far group or the one fit of every depth, 1 the near
// group): texels 0..4 the terms in pairs, 5 the last term and nearness_limit, 6 valid and the
// confirmed samples, 7 those agreeing and their mean robust error, 8 the split's nearness.
// A solving step also leaves every tile's weight for the next pass (screen_motion.hpp WeighTiles).
// Mode 2, before the fits: the samples' depths are counted in half-octave bins (t_hist is bound as
// the fit's grid) and the split is found (screen_motion.hpp DepthCounts, FindSplit).
// The 81 values are reduced side by side: lane v + 81 k (k = 0, 1, 2) sums value v over every third
// group, then lane v joins its three parts. Two barriers in all.
groupshared float gr[256];
groupshared float gt[FIT_VALUES];
groupshared float gq[512];             // each lane's share of the tiles' spread and weight
groupshared float gvar;                // the samples' spread about their tiles' means
groupshared uint gbin[64 * FIT_BINS];  // mode 2: 64 lanes' own counts per bin
groupshared uint gout[768];            // the final evaluation: each lane's tiles that contradict the fit, its tiles that speak, and its tiles the pictures did not confirm
uint fit_bin(float nearness) { // screen_motion.hpp DepthBin
    if (!(nearness > 5.9604645e-8)) return 0u;
    return uint(clamp(49 + int(floor(2.0 * log2(nearness))), 1, FIT_BINS - 1));
}
void fit_split(uint gi) {
    const uint batches=(gw*gh+255u)/256u;
    if (gi < FIT_BINS) {
        uint sum=0;
        for (uint g=0;g<batches;++g) sum += u_cnt.Load((FIT_HEAD+g*FIT_BINS+gi)*4);
        gbin[gi]=sum;
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi != 0u) return;
    float bins[FIT_BINS]; float total=0;
    [loop] for(uint i=0;i<FIT_BINS;++i) { bins[i]=float(gbin[i]); total+=bins[i]; }
    const float stray_max = kFitGapStray * total;
    // The nearest bin that holds more than strays.
    uint top = FIT_BINS - 1;
    float nearer = 0;
    [loop] for (uint q = 0; q < FIT_BINS; ++q) {
        if (top > 0u && nearer + bins[top] <= stray_max) { nearer += bins[top]; --top; }
    }
    float split = 0, below = 0;
    uint best = 0u;
    [loop] for (uint first = 1; first < FIT_BINS; ++first) {
        below += bins[first - 1];
        // The longest run starting here that holds no more than the stray allowance.
        float held = 0;
        uint run = 0u;
        bool open = true;
        [loop] for (uint c = 0; c < FIT_BINS; ++c) {
            if (c >= first && open) {
                if (held + bins[c] <= stray_max) { held += bins[c]; ++run; }
                else open = false;
            }
        }
        const float above = total - below - held;
        const bool near_is_one_group = top < first + run + kFitNearSpan;
        if (below >= kFitMinSamples && run >= kFitGapBins && above >= kFitMinSamples && run > best && near_is_one_group) {
            best = run;
            split = exp2(0.5 * (float(first + run / 2u) - 49.0)); // the lower edge of the run's middle bin
        }
    }
    u_cnt.Store(FIT_SPLIT * 4, asuint(split));
}

groupshared float cachedTerms[8*256];
[numthreads(256,1,1)]
void fit_reduce(uint3 group : SV_GroupID,uint lane : SV_GroupIndex) {
    const uint tiles=fit_tiles(), chain=group.x%3u, band=group.x/3u;
    const uint term=band*8u+(lane%8u);
    const bool active=!(mode==0u && (u_cnt.Load(FIT_STOP*4u)&255u)>=1u);
    float sum=0;
    const uint rows=(tiles+2u-chain)/3u;
    for(uint base=0;base<rows;base+=256u){
        [unroll] for(uint s=0;s<8u;++s){
            uint slot=lane+256u*s, row=base+slot/8u;
            cachedTerms[slot]=(active && row<rows && term<FIT_VALUES)?
              asfloat(u_cnt.Load((FIT_HEAD+(row*3u+chain)*FIT_VALUES+term)*4u)):0;
        }
        GroupMemoryBarrierWithGroupSync();
        if(active && lane<8u && term<FIT_VALUES){
            [loop] for(uint i=0;i<min(256u,rows-base);++i) {
                float v=cachedTerms[i*8u+lane];
                sum=term==FIT_NEAREST?max(sum,v):sum+v;
            }
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if(lane<8u && term<FIT_VALUES) u_cnt.Store((FIT_HEAD+tiles*(FIT_VALUES+FIT_TILE)+chain*FIT_VALUES+term)*4u,asuint(sum));
}
[numthreads(256, 1, 1)]
void fit_solve(uint gi : SV_GroupIndex, uint3 group : SV_GroupID) {
    if(mode==3u) {
        if(gi<FIT_BINS) gbin[gi]=0;
        GroupMemoryBarrierWithGroupSync();
        uint at=group.x*256u+gi;
        if(at<gw*gh) {float4 a=t_hist[uint2(at%gw,at/gw)]; if(fit_usable(a)) InterlockedAdd(gbin[fit_bin(a.z)],1u);}
        GroupMemoryBarrierWithGroupSync();
        if(gi<FIT_BINS) u_cnt.Store((FIT_HEAD+group.x*FIT_BINS+gi)*4,gbin[gi]);
        return;
    }
    if (mode == 2u) { fit_split(gi); return; }
    const uint groups = fit_tiles();
    const uint stop = u_cnt.Load(FIT_STOP * 4) & 255u;
    // A solving step after the fit has stopped: 1 keeps this pass's sums as the final evaluation,
    // 2 has nothing left to do. Either way nothing is reduced or solved.
    const bool absent=fit_row==1u && u_cnt.Load(FIT_SPLIT * 4)==0u;
    const bool idle = absent || (mode == 0u && stop >= 1u);
    float part = 0;
    if (!idle && gi < 3 * FIT_VALUES) {
        const uint value = gi % FIT_VALUES;
        if (fit_row==0u) part=asfloat(u_cnt.Load((FIT_HEAD+groups*(FIT_VALUES+FIT_TILE)+gi)*4u));
        else [loop] for (uint g = gi / FIT_VALUES; g < groups; g += 3) {
            const float x = asfloat(u_cnt.Load((FIT_HEAD + g * FIT_VALUES + value) * 4));
            part = value == FIT_NEAREST ? max(part, x) : part + x;
        }
    }
    gr[gi] = part;
    // The tiles' weights for the next pass: first the samples' own spread about their tiles' means.
    const bool weigh = !idle && mode == 0u;
    float spread = 0, weight = 0;
    if (weigh) {
        [loop] for (uint g1 = gi; g1 < groups; g1 += 256u) {
            const float sw = asfloat(u_cnt.Load(fit_tile_word(g1, 2)));
            if (sw > 0.0) {
                const float2 mean = float2(asfloat(u_cnt.Load(fit_tile_word(g1, 0))), asfloat(u_cnt.Load(fit_tile_word(g1, 1)))) / sw;
                spread += asfloat(u_cnt.Load(fit_tile_word(g1, 3))) - sw * dot(mean, mean);
                weight += sw;
            }
        }
    }
    gq[gi] = spread;
    gq[256 + gi] = weight;
    GroupMemoryBarrierWithGroupSync();
    if (gi < FIT_VALUES) {
        const float x0 = gr[gi], x1 = gr[gi + FIT_VALUES], x2 = gr[gi + 2 * FIT_VALUES];
        gt[gi] = gi == FIT_NEAREST ? max(x0, max(x1, x2)) : x0 + x1 + x2;
    }
    if (gi == 255u && weigh) { // a lane with nothing else to do here
        float sp = 0, wt = 0;
        [loop] for (uint lane = 0; lane < 256u; ++lane) { sp += gq[lane]; wt += gq[256 + lane]; }
        gvar = wt > 0.0 ? max(sp / wt, 0.0) : 0.0;
    }
    GroupMemoryBarrierWithGroupSync();
    if (weigh) {
        [loop] for (uint g2 = gi; g2 < groups; g2 += 256u) {
            float tw = 1.0;
            const float sw = asfloat(u_cnt.Load(fit_tile_word(g2, 2)));
            if (fit_tile_next > 0.0 && sw > 0.0) {
                const float2 mean = float2(asfloat(u_cnt.Load(fit_tile_word(g2, 0))), asfloat(u_cnt.Load(fit_tile_word(g2, 1)))) / sw;
                const float qt = 1.0 / (1.0 + dot(mean, mean) / (fit_tile_next * fit_tile_next + kFitTileNoise * gvar / sw));
                tw = qt * qt;
            }
            u_cnt.Store(fit_tile_word(g2, 4), asuint(tw));
        }
    }
    // ---- The final evaluation: every tile says what its own samples measured, and whether that contradicts
    // the fit (screen_motion.hpp Regions, Contradiction, JudgeMovement). One more barrier, outside every
    // condition; in a solving step the lanes pass it with nothing to do.
    const bool failed0 = u_cnt.Load(16 * 4) != 0u;
    const bool ask = mode == 1u && !idle && !failed0;
    uint tiles_out = 0u, tiles_speak = 0u, tiles_unconfirmed = 0u;
    if (ask) {
        const uint tiles_across = fit_tiles_across();
        const float n1 = gt[FIT_COUNT];
        const bool valid1 = n1 >= kFitMinSamples && gt[FIT_INLIERS] >= kFitMinAgree * n1;
        [loop] for (uint g3 = gi; g3 < groups; g3 += 256u) {
            const uint tx = g3 % tiles_across, ty = g3 / tiles_across;
            const float un = asfloat(u_cnt.Load(fit_tile_word(g3, 5)));
            const float lo = asfloat(u_cnt.Load(fit_tile_word(g3, 9))), hi = asfloat(u_cnt.Load(fit_tile_word(g3, 10)));
            float2 mean = 0;
            float own2 = 0;
            if (un > 0.0) {
                mean = float2(asfloat(u_cnt.Load(fit_tile_word(g3, 6))), asfloat(u_cnt.Load(fit_tile_word(g3, 7)))) / un;
                own2 = max(asfloat(u_cnt.Load(fit_tile_word(g3, 8))) / un - dot(mean, mean), 0.0);
            }
            const float uall = asfloat(u_cnt.Load(fit_tile_word(g3, 13)));
            const bool speaks = un >= kFitRegionSamples && un >= kFitRegionShare * uall && own2 <= kFitRegionSpread * kFitRegionSpread;
            // The fit explains this tile's samples worse than the tile's own single shift does, by more than
            // kFitConsensus RMS (screen_motion.hpp Contradiction): this pass's weighted mean square distance from
            // the fit over the samples that move together, less their spread about their own mean.
            bool contradicts = false;
            if (speaks && valid1) {
                const float sw = asfloat(u_cnt.Load(fit_tile_word(g3, 11)));
                const float against2 = sw > 0.0 ? asfloat(u_cnt.Load(fit_tile_word(g3, 12))) / sw - own2 : 0.0;
                contradicts = against2 > kFitConsensus * kFitConsensus;
                // VARIANT: motion/region-confirmed-by-pictures. The samples' vectors say so; the pictures must too:
                // kFitRegionSamples samples each, or past the sampling snap's range the samples as a whole.
                if (contradicts && (fit_flags & 2u) != 0u) {
                    const float said = asfloat(u_cnt.Load(fit_tile_word(g3, 17)));
                    const bool whole = said >= kFitWholeMark;
                    const float votes = whole ? said - kFitWholeMark : said;
                    if (votes < kFitRegionSamples && !(whole && against2 > kTotalBound * kTotalBound)) {
                        contradicts = false;
                        tiles_unconfirmed += 1u;
                    }
                }
            }
            u_enc[fit_plane(tx, ty, fit_row, 0u)] = float4(mean, 0, 0);
            u_enc[fit_plane(tx, ty, fit_row, 1u)] = float4(lo, hi, 0, 0);
            u_enc[fit_plane(tx, ty, fit_row, 2u)] = float4(contradicts ? 0.0 : 1.0, speaks ? 1.0 : 0.0, 0, 0);
            u_enc[fit_plane(tx, ty, fit_row, 3u)] = float4(uall, un, 0, 0);
            const float support = asfloat(u_cnt.Load(fit_tile_word(g3, 14)));
            const bool local_fit = valid1 && support >= 4.0 && support >= (2.0 / 3.0) * uall && !contradicts;
            const float2 depths = local_fit ? asfloat(u_cnt.Load2(fit_tile_word(g3, 15))) : float2(1.0, -1.0);
            u_enc[supported_depth_at(tx, ty, fit_row)] = float4(depths, 0, 0);
            tiles_out += contradicts ? 1u : 0u;
            tiles_speak += speaks ? 1u : 0u;
        }
    }
    gout[gi] = tiles_out;
    gout[256 + gi] = tiles_speak;
    gout[512 + gi] = tiles_unconfirmed;
    GroupMemoryBarrierWithGroupSync();
    if (gi != 0) return;
    if(absent) {
        if (mode==1u) { [unroll] for(uint px=0;px<9u;++px) u_enc[uint2(px,1)] = float4(0,0,0,0); }
        u_cnt.Store(16u*4u,1u); return;
    }
    if (idle) {
        if (stop == 1u) u_cnt.Store(FIT_STOP * 4, 2u);
        return;
    }
    const float n = gt[FIT_COUNT];
    bool failed = u_cnt.Load(16 * 4) != 0u;
    if (mode == 0u) {
        if (failed) return;
        u_cnt.Store(13 * 4, asuint(n));
        bool ok = n >= kFitMinSamples;
        // Plain loops, not unrolled: one thread runs this once a step, and the program stays small to
        // compile. Every loop runs over all the terms and tests its own range inside: fxc tries a loop's
        // body once before its condition, and a loop that starts beyond the last term (i = j + 1 at the
        // last j) is refused as an out-of-bounds access (X3504).
        float A[FIT_TERMS][FIT_TERMS], b[FIT_TERMS], sc[FIT_TERMS];
        uint idx = 0;
        [loop] for (uint a = 0; a < FIT_TERMS; ++a) {
            [loop] for (uint c = 0; c < FIT_TERMS; ++c) {
                if (c >= a) { A[a][c] = gt[idx]; A[c][a] = gt[idx]; ++idx; }
            }
        }
        [loop] for (uint a1 = 0; a1 < FIT_TERMS; ++a1) { b[a1] = gt[FIT_PAIRS + a1]; sc[a1] = A[a1][a1] > 1e-20 ? rsqrt(A[a1][a1]) : 0.0; }
        [loop] for (uint a2 = 0; a2 < FIT_TERMS; ++a2) {
            [loop] for (uint c2 = 0; c2 < FIT_TERMS; ++c2) A[a2][c2] *= sc[a2] * sc[c2];
            // A term no sample carries (every depth at the far end, say) keeps its value.
            A[a2][a2] = (sc[a2] > 0 ? A[a2][a2] : 0.0) + kFitDamping + (sc[a2] > 0 ? 0.0 : 1.0);
            b[a2] *= sc[a2];
        }
        float L[FIT_TERMS][FIT_TERMS], yv[FIT_TERMS], xv[FIT_TERMS];
        [loop] for (uint r0 = 0; r0 < FIT_TERMS; ++r0) {
            yv[r0] = 0; xv[r0] = 0;
            [loop] for (uint c3 = 0; c3 < FIT_TERMS; ++c3) L[r0][c3] = 0;
        }
        [loop] for (uint j = 0; j < FIT_TERMS; ++j) {
            float d = A[j][j];
            [loop] for (uint m = 0; m < FIT_TERMS; ++m) { if (m < j) d -= L[j][m] * L[j][m]; }
            if (!(d > 1e-12)) ok = false;
            const float dj = sqrt(max(d, 1e-12));
            L[j][j] = dj;
            [loop] for (uint i5 = 0; i5 < FIT_TERMS; ++i5) {
                if (i5 > j) {
                    float t = A[i5][j];
                    [loop] for (uint m2 = 0; m2 < FIT_TERMS; ++m2) { if (m2 < j) t -= L[i5][m2] * L[j][m2]; }
                    L[i5][j] = t / dj;
                }
            }
        }
        [loop] for (uint i6 = 0; i6 < FIT_TERMS; ++i6) {
            float t = b[i6];
            [loop] for (uint m3 = 0; m3 < FIT_TERMS; ++m3) { if (m3 < i6) t -= L[i6][m3] * yv[m3]; }
            yv[i6] = t / L[i6][i6];
        }
        [loop] for (uint q7 = 0; q7 < FIT_TERMS; ++q7) {
            const uint i7 = FIT_TERMS - 1 - q7;
            float t = yv[i7];
            [loop] for (uint m4 = 0; m4 < FIT_TERMS; ++m4) { if (m4 > i7) t -= L[m4][i7] * xv[m4]; }
            xv[i7] = t / L[i7][i7];
        }
        float th[FIT_TERMS];
        [unroll] for (uint k = 0; k < FIT_TERMS; ++k) {
            const float delta = xv[k] * sc[k];
            if (!fin(delta)) ok = false;
            th[k] = asfloat(u_cnt.Load(k * 4)) + delta;
        }
        if (ok) {
            [unroll] for (uint k2 = 0; k2 < FIT_TERMS; ++k2) u_cnt.Store(k2 * 4, asuint(th[k2]));
            u_cnt.Store(17 * 4, u_cnt.Load(17 * 4) + 1u);
            // How far this correction moved the samples the step trusted (screen_motion.hpp StepSize):
            // delta' H delta over the sum of the weights, which is H's first entry. Once the weight
            // has its final scale, a step that no longer moves them is the last.
            float q = 0;
            uint hi = 0;
            [loop] for (uint qa = 0; qa < FIT_TERMS; ++qa) {
                [loop] for (uint qb = 0; qb < FIT_TERMS; ++qb) {
                    if (qb >= qa) { q += (qa == qb ? 1.0 : 2.0) * (xv[qa] * sc[qa]) * (xv[qb] * sc[qb]) * gt[hi]; ++hi; }
                }
            }
            const float moved = gt[0] > 1e-20 ? sqrt(max(q, 0.0) / gt[0]) : 0.0;
            // (and, with tile weights, once those have their final scale too)
            const bool tiles_final = fit_tile_now == 0.0 || (fit_tile_now > 0.0 && fit_tile_now <= kFitTileFinal);
            if (fit_scale > 0.0 && fit_scale <= kFitRobust && tiles_final && moved < kFitConverged) u_cnt.Store(FIT_STOP * 4, 1u);
        } else {
            u_cnt.Store(16 * 4, 1u);
        }
        return;
    }
    // The fitted terms against the samples once more: how many agree, and how near the nearest of those is.
    const float agree = gt[FIT_INLIERS];
    const bool valid = !failed && n >= kFitMinSamples && agree >= kFitMinAgree * n;
    const float energy = n > 0.0 ? gt[FIT_ENERGY] / n : 0.0, nearness_limit = failed ? 0.0 : gt[FIT_NEAREST];
    u_cnt.Store(11 * 4, asuint(nearness_limit));
    u_cnt.Store(12 * 4, valid ? 1u : 0u);
    u_cnt.Store(13 * 4, asuint(n));
    u_cnt.Store(14 * 4, asuint(failed ? 0.0 : agree));
    u_cnt.Store(15 * 4, asuint(failed ? 0.0 : energy));
    float th2[FIT_TERMS + 1];
    [unroll] for (uint k3 = 0; k3 < FIT_TERMS; ++k3) th2[k3] = valid ? asfloat(u_cnt.Load(k3 * 4)) : 0.0;
    th2[FIT_TERMS] = valid ? nearness_limit : 0.0;
    [unroll] for (uint k4 = 0; k4 < 6; ++k4) u_enc[uint2(k4, fit_row)] = float4(th2[2 * k4], th2[2 * k4 + 1], 0, 0);
    u_enc[uint2(6, fit_row)] = float4(valid ? 1.0 : 0.0, n, 0, 0);
    u_enc[uint2(7, fit_row)] = float4(agree, energy, 0, 0);
    // What `measure` is to do with this group's fit (screen_motion.hpp Given): 0 the fit answers everywhere it is
    // valid, and no tile is looked at; 1 it answers except in the tiles that contradict it; 2 it is not a camera's
    // movement (or the samples agree on none): every place is answered by a tile or not at all.
    uint not_agreed = 0u, speaking = 0u, unconfirmed = 0u;
    [loop] for (uint lane2 = 0; lane2 < 256u; ++lane2) { not_agreed += gout[lane2]; speaking += gout[256 + lane2]; unconfirmed += gout[512 + lane2]; }
    u_cnt.Store(17 * 4, (u_cnt.Load(17 * 4) & 255u) | (min(unconfirmed, 65535u) << 8));
    const bool one_movement = valid && float(not_agreed) <= kFitConsensusShare * float(speaking);
    const uint code = failed ? 0u : !one_movement ? 2u : not_agreed != 0u ? 1u : 0u; // a failed solve asked nobody: nothing is known, as in screen_motion.hpp Fit
    u_enc[uint2(8, fit_row)] = float4(asfloat(u_cnt.Load(FIT_SPLIT * 4)), float(code), 0, 0);
    u_cnt.Store(FIT_STOP * 4, (u_cnt.Load(FIT_STOP * 4) & 255u) | (code == 2u ? 256u : 0u) | (min(not_agreed, 2047u) << 9) | (min(speaking, 4095u) << 20));
}
// The model at a position (screen_motion.hpp Evaluate). t_res is bound as fit_solve's model; with
// nothing bound there every read is 0 and there is no model.
// `row`: which group's fit (screen_row).
float2 screen_at(float2 p, float nearness, int row) {
    float bu[FIT_TERMS], bv[FIT_TERMS];
    fit_terms(p, nearness, bu, bv);
    float2 v = 0;
    [unroll] for (uint k = 0; k < FIT_TERMS; ++k) {
        const float2 pr = t_res[int2(k / 2, row)];
        v += ((k & 1u) != 0u ? pr.y : pr.x) * float2(bu[k], bv[k]);
    }
    float3 place; float follows;
    const float2 a67 = float2(t_res[int2(3, row)].x, t_res[int2(3, row)].y);
    return v * fit_divide(p, nearness, a67.x, a67.y, t_res[int2(5, row)].x, place, follows);
}
// Measured motion by region (screen_motion.hpp Consensus::Region): the pixel's own tile when it speaks for the
// pixel's depth, else the nearest of the eight around it that does. `row`: the group of depths whose tiles are asked.
bool region_speaks(int tx, int ty, int row, float nearness, int down, out float2 v) {
    const float2 depths = t_res[int2(tx, 2 + (row * 4 + 1) * down + ty)];
    v = t_res[int2(tx, 2 + (row * 4 + 0) * down + ty)];
    return t_res[int2(tx, 2 + (row * 4 + 2) * down + ty)].y > 0.5 && nearness >= 0.9 * depths.x && nearness <= 1.1 * depths.y;
}
bool region_at(uint2 px, int row, float nearness, out float2 v) {
    const int across = int(fit_tiles_across()), down = int(fit_tiles_down());
    const float tile_px = float(8u * block);
    const int tx = min(int(px.x / (8u * block)), across - 1), ty = min(int(px.y / (8u * block)), down - 1);
    if (region_speaks(tx, ty, row, nearness, down, v)) return true;
    const float2 at = float2(px) + 0.5;
    float nearest = 3.0e38;
    bool found = false;
    float2 best = 0;
    [unroll] for (int dy = -1; dy <= 1; ++dy) {
        [unroll] for (int dx = -1; dx <= 1; ++dx) {
            const int x = tx + dx, y = ty + dy;
            if ((dx != 0 || dy != 0) && x >= 0 && y >= 0 && x < across && y < down) {
                float2 c;
                if (region_speaks(x, y, row, nearness, down, c)) {
                    const float2 d = (float2(x, y) + 0.5) * tile_px - at;
                    const float dd = dot(d, d);
                    if (dd < nearest) { nearest = dd; best = c; found = true; }
                }
            }
        }
    }
    v = best;
    return found;
}
// An empty tile may share the fitted motion of a continuous surface when
// two neighbouring tiles independently support that fit at the queried depth.
bool locally_supported(int tx, int ty, uint row, float nearness) {
    const int2 extent = int2(fit_tiles_across(), fit_tiles_down());
    uint witnesses = 0;
    [unroll] for (int y = -1; y <= 1; ++y) {
        [unroll] for (int x = -1; x <= 1; ++x) {
            const int2 t = int2(tx + x, ty + y);
            if (all(t >= 0) && all(t < extent)) {
                const float2 depths = t_res[supported_depth_at(t.x, t.y, row)];
                if (nearness >= .9 * depths.x && nearness <= 1.1 * depths.y) {
                    if (x == 0 && y == 0) return true;
                    ++witnesses;
                }
            }
        }
    }
    return witnesses >= 2u;
}
// The fit a pixel of this depth is given (screen_motion.hpp ModelFor): its own group's when that is
// valid, else the other group's; -1: no model at all. A model texture of one row has one fit.
int screen_row(float nearness) {
    const float split = t_res[int2(8, 0)].x;
    const int own = split > 0.0 && nearness >= split ? 1 : 0;
    if (t_res[int2(6, own)].x > 0.5) return own;
    return t_res[int2(6, 1 - own)].x > 0.5 ? 1 - own : -1;
}
)" R"(
// t_raw: the search's vector after the depth-aware expansion; t_valid: that expansion's validity;
// t_res: the screen's own motion (fit_solve's model), or nothing; t_color: the depth, read only
// with a model. u_enc is bound as the RG32F total field here, u_mask as its validity.
// same_view's word (SAME_VIEW) on this very picture, before anything of the pair is measured; frame_reset: the host knows that
// it was asked. t_expansion is bound as the tiles' verdicts of same_sums (core/same_picture.hpp Asked).
#define SAME_VIEW 48     // 1: the view stands still
#define SAME_MOVED 52    // 1: most of what looked the same was seen moving; read by the next pair
#define SAME_DIFFER 56   // tiles whose picture is another one, for the log
#define SAME_GONE 60     // tiles that look the same and were seen moving, for the log
#define view_stands (frame_reset != 0u && u_cnt.Load(SAME_VIEW) != 0u)
[numthreads(8, 8, 1)]
void measure(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    if (gi < 10) gs[gi] = 0;
    GroupMemoryBarrierWithGroupSync();
    // px: the full-size pixel measured. Sampled (a folded DLSS level, core/fold_shading.hpp): only the
    // pixel each block keeps, read and written at its own full-size position, so it is exactly the value
    // the whole-picture pass gives it and every other pixel is left as it was.
    uint2 px = id.xy;
    bool inside = true;
    if (sample_code != 0u) {
        inside = id.x < (sample_size & 0xffffu) && id.y < (sample_size >> 16);
        px = id.xy * uint2(max(sample_code & 255u, 1u), max((sample_code >> 8) & 255u, 1u)) + uint2((sample_code >> 16) & 255u, sample_code >> 24);
    }
    if (inside && px.x < w && px.y < h) {
        // 0 measured, moving by itself; 1 nothing known; 2 not measurable, follows the screen's
        // motion; 7 measured, moving with the screen (exactly still when there is no model).
        // 3 not measurable, follows its own region's measured motion (the picture contradicts the fit);
        // 6 not measurable and told nothing for the same reason, no region speaking.
        // 4 (the search's raw vector handed on) is no longer written. 5 not measurable, the engine's refined vector
        // (motion/engine-answer-where-undecided). Slot 8: a scene cut.
        uint why = 1;
        float2 v = 0;
        float valid = 0;
        float2 aux_hyp = 0;  // VARIANT motion/neighbour-motion: the hypothesis this pixel was asked about
        uint aux_bits = 0u;  // 64: there was one; 16: the engine's vector is valid here (core/neighbour_motion.hpp Flags)
        if (has_cost == 2 && (t_cost[int2(1, 0)] & 15u) != 0) {
            // AMD's whole-frame scene change: no vector of this pair means anything. The picture
            // shown and the DLSS reset are cut_state's and the caller's business, not this field's.
            if (id.x == 0 && id.y == 0) InterlockedAdd(gs[8], 1u);
        } else {
            float ev = t_valid[px];
            float2 raw = t_raw[px];
            bool have_raw = ev > 0.0 && ev <= 1.0 && !any(isnan(raw)) && !any(isinf(raw));
            float2 p = float2(px) + 0.5 - float2(jitter_x, jitter_y);
            float2 q = p + raw;
            bool raw_on = have_raw && q.x >= 0.0 && q.y >= 0.0 && q.x <= float(w) && q.y <= float(h);
            // The hypothesis "nothing moved by itself": the screen's own motion here, never asked
            // about a depth nearer than its nearest agreeing sample; exact stillness with no model.
            const float own_nearness = nearness_of(t_color[px].x);
            const int row = screen_row(own_nearness);
            bool have_screen = row >= 0;
            float2 hyp = 0;
            // The fit answers unless the picture contradicts it; then the pixel's own region does, or nobody
            // (screen_motion.hpp Given). The tiles asked are the fit's own group's; with no fit at all,
            // the group the pixel's depth belongs to.
            const int tiles_row = row >= 0 ? row : (t_res[int2(8, 0)].x > 0.0 && own_nearness >= t_res[int2(8, 0)].x ? 1 : 0);
            const uint parts_code = uint(t_res[int2(8, tiles_row)].y);
            bool by_region = false, withheld = false;
            if (parts_code != 0u) {
                const int tiles_down = int(fit_tiles_down());
                const int ttx = min(int(px.x / (8u * block)), int(fit_tiles_across()) - 1), tty = min(int(px.y / (8u * block)), tiles_down - 1);
                const bool agreed = have_screen && parts_code == 1u && t_res[int2(ttx, 2 + (tiles_row * 4 + 2) * tiles_down + tty)].x > 0.5;
                if (!agreed) {
                    float2 rv;
                    by_region = region_at(px, tiles_row, own_nearness, rv);
                    // A contradicting tile that does not speak for this depth, under a fit that is still a camera's
                    // movement: the fit answers.
                    // A pan or forward step changes speed across a sloping surface.
                    // A constant tile shift can fail there while measured points at
                    // their own depths still verify the local perspective motion.
                    const bool fit_stands = have_screen && !by_region &&
                        (parts_code == 1u || locally_supported(ttx, tty, tiles_row, own_nearness));
                    withheld = !by_region && !fit_stands;
                    have_screen = by_region || fit_stands;
                    if (by_region) hyp = rv;
                }
            }
            if (have_screen && !by_region) hyp = screen_at(p, min(own_nearness, t_res[int2(5, row)].y), row);
            // The view stands still (same_view): what the fit says is the error of its samples. Only in a tile whose picture
            // changed can something move; there the pixel's surroundings say which of the two it is.
            if (view_stands && any(hyp != 0.0)) {
                bool still = true;
                [branch] if (t_expansion.Load(int3(px / 16u, 0)) <= 0.0) {
                    const float2 left = fit_errors(p, 0, hyp);
                    still = left.x < left.y;
                }
                if (still) hyp = 0;
            }
            aux_hyp = hyp;
            aux_bits = (have_screen ? 64u : 0u) | (have_raw ? 16u : 0u);
            float2 best, eng; float e_best, e_with, limit, e_snap, e_eng;
            if (best_vector(p, hyp, raw_on, raw, false, best, e_best, e_with, limit, e_snap, eng, e_eng)) {
                valid = 1.0;
                // The hypothesis stands unless the pixel's own vector explains the picture clearly
                // better. With a model: inside the sampling snap's range the pictures cannot tell
                // motion from sampling, and outside it the own vector must beat the best the model
                // does anywhere inside.
                bool with_screen;
                if (have_screen) {
                    bool outside = any(abs(best - hyp) > kTotalBound);
                    with_screen = !outside || (e_snap <= limit && !(e_best <= kTotalStillRatio * e_snap));
                } else {
                    with_screen = all(best == hyp) || (e_with <= limit && !(e_best <= kTotalStillRatio * e_with));
                }
                if (with_screen) { why = 7; v = hyp; }
                else { why = 0; v = best; }
            } else if (have_screen) {
                v = hyp; valid = kTotalApproximate; why = by_region ? 3 : 2;
                // Undecided: the engine's refined vector answers when it lies outside the sampling snap's range around
                // the screen's (or the region's) motion, explains the picture clearly better than that motion exactly as it
                // is handed on (e_with, not the shifted e_snap) and less than the shifted one, did not stop at its refinement's
                // edge, and still explains it within the slack (total_motion.hpp
                // EngineAnswersUndecided). 5: the engine's vector, not confirmed.
                if (undecided_engine != 0u && e_eng >= 0.0 && any(abs(eng - hyp) > kTotalBound) &&
                    !any(abs(eng - raw) >= kTotalBound - 1e-4) && e_eng <= kTotalStillRatio * e_with && e_eng < e_snap &&
                    e_eng <= kTotalUndecidedSlack * limit) { v = eng; why = 5; }
            }
            else if (withheld) why = 6;
        }
        u_enc[px] = float4(v, 0, 0);
        u_mask[px] = valid;
        if (neighbour_aux > 0.5) u_hist[px] = float4(aux_hyp, float(aux_bits | why), 0);
        InterlockedAdd(gs[why], 1u);
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi < 10 && gs[gi] != 0) u_cnt.InterlockedAdd(cnt_off + gi * 4, gs[gi]);
}
)" R"(
// VARIANT: motion/still-means-still (core/same_picture.hpp is these programs on the CPU and says why; kept in step by hand)
// With no camera, two pictures of a still screen are taken at two jitter samples and the measured shift between
// them is a few hundredths of a pixel off, or for a point smaller than a pixel a few pixels: DLSS is told that a
// still screen drifts, another way each frame, and thin bright detail flickers for it. One pair cannot tell that
// from motion. But when the jitter comes back to a sample it used before, normally one cycle ago, a still scene
// gives the same picture again; what moved in between, however slowly, does not.
// same_sums, before the pair is measured: each 16x16 tile's signature (its sum of brightness, the x- and y-weighted sums, and
// three sums with fixed scattered weights, so that detail moving against other detail does not add up to the same), kept per
// frame (u_cnt: the frames kept, 24 bytes a tile) and held against the frame that had this frame's sample. t_cur: the raw
// raster picture. u_mask: the verdicts, one texel a tile: -1 changed, 0 no such frame, 1 the same but flat (a flat surface
// looks the same wherever it moves), 2 the same and with detail.
// same_tiles, after it: what the pairs measured there since: how far the tile's moving pixels travelled, along what path, in
// how many pairs, and for how many in a row they went one way. Two pictures alike are not enough: a repeating pattern that
// moved by a whole number of its periods in between looks the same too, but the pairs saw it go, all of them one way (verdict
// -2). The false motion of a still thin line comes and goes and changes direction. t_raw, t_valid: the total field and its
// validity.
#define same_now cnt_off    // where this frame's words go, in bytes
#define same_then frame_now // where the words of the frame with the same sample are
#define same_apart have_hist // how many pairs ago that frame was, in an unbroken run of measured pairs; 0: there is none
#define same_last frame_reset // where the words of the frame before this one are
#define same_linked agree_min // 1: there is one, and the run goes on; 0: the run starts here
static const float kSameTravel = 64.0; // steps per pixel of the distance travelled; 12 bits, so it wraps at 64 pixels
static const float kSameLeast = 1.0 / 16.0, kSameWay = 1.5, kSameOneWay = 0.7, kSameDirect = 0.6, kSamePairs = 0.6;
static const int kSameMovers = 32;
static const uint kSameRun = 5u, kSameBytes = 24u;
groupshared int same_sum[7];
groupshared int same_moved[4];
int same_weight(uint2 at, uint which) { // -7, -5 .. 5, 7, scattered over the tile
    uint n = (at.y * 16u + at.x + 1u) * 2654435761u;
    n = (n ^ (n >> 15)) * 2246822519u;
    n ^= n >> 13;
    return int((n >> (which * 3u)) & 7u) * 2 - 7;
}
uint same_pair(int a, int b) { return (uint(a) & 0xffffu) | (uint(b) << 16); }
int2 same_split(uint v) { return int2(int(v << 16) >> 16, int(v) >> 16); }
[numthreads(16, 16, 1)]
void same_sums(uint3 group : SV_GroupID, uint3 id : SV_DispatchThreadID, uint3 at : SV_GroupThreadID, uint lane : SV_GroupIndex) {
    if (lane < 7) same_sum[lane] = 0;
    GroupMemoryBarrierWithGroupSync();
    if (id.x < w && id.y < h) {
        const int value = int(dot(t_cur.Load(int3(id.xy, 0)).rgb, float3(54.213, 182.376, 18.411)) + 0.5);
        InterlockedAdd(same_sum[0], value);
        InterlockedAdd(same_sum[1], value * (int(at.x) * 2 - 15));
        InterlockedAdd(same_sum[2], value * (int(at.y) * 2 - 15));
        InterlockedAdd(same_sum[3], value * value);
        [unroll] for (uint k = 0; k < 3; ++k) InterlockedAdd(same_sum[4 + k], value * same_weight(at.xy, k));
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane != 0) return;
    const uint tile = (group.y * gw + group.x) * kSameBytes;
    const int3 sums = int3(same_sum[0], (same_sum[1] + 8) >> 4, (same_sum[2] + 8) >> 4);
    const int3 more = (int3(same_sum[4], same_sum[5], same_sum[6]) + 8) >> 4;
    float verdict = 0;
    if (same_apart != 0u) {
        const uint3 then = u_cnt.Load3(same_then + tile);
        const int2 y1 = same_split(then.y), p23 = same_split(then.z);
        // Half a level of brightness on average; the weighted sums (in sixteenths) about a bright one-pixel point moved
        // by a third of a pixel.
        const bool same = abs(sums.x - int(then.x & 0xffffu)) <= 128 && abs(sums.y - (int(then.x) >> 16)) <= 12 &&
                          abs(sums.z - y1.x) <= 12 && abs(more.x - y1.y) <= 12 && all(abs(more.yz - p23) <= 12);
        const bool detail = float(same_sum[3]) - float(sums.x) * float(sums.x) / 256.0 >= 256.0; // a deviation of one level
        verdict = !same ? -1.0 : detail ? 2.0 : 1.0;
    }
    u_mask[group.xy] = verdict;
    u_cnt.Store3(same_now + tile, uint3(uint(sums.x) | (uint(sums.y) << 16), same_pair(sums.z, more.x), same_pair(more.y, more.z)));
}
[numthreads(16, 16, 1)]
void same_tiles(uint3 group : SV_GroupID, uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
    if (lane < 4) same_moved[lane] = 0;
    GroupMemoryBarrierWithGroupSync();
    if (id.x < w && id.y < h) {
        const float2 v = clamp(t_raw.Load(int3(id.xy, 0)), -512.0, 512.0);
        const float len = length(v);
        if (t_valid.Load(int3(id.xy, 0)) >= 0.5 && len >= kSameLeast) {
            InterlockedAdd(same_moved[0], int(round(v.x * kSameTravel)));
            InterlockedAdd(same_moved[1], int(round(v.y * kSameTravel)));
            InterlockedAdd(same_moved[2], int(round(len * kSameTravel)));
            InterlockedAdd(same_moved[3], 1);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane != 0) return;
    const uint tile = (group.y * gw + group.x) * kSameBytes + 12u; // behind the sums
    // This pair's motion of the tile: the mean over the pixels that moved, when there are enough of them and they go one way.
    const float2 sum = float2(same_moved[0], same_moved[1]);
    const int movers = same_moved[3];
    int2 one = 0;
    if (movers >= kSameMovers && length(sum) >= kSameOneWay * float(same_moved[2])) one = int2(round(sum / float(movers)));
    const int stride = int(round(length(float2(one))));
    int2 travelled = one;
    uint path = uint(stride), pairs = stride != 0 ? 1u : 0u, running = pairs;
    if (same_linked != 0u) {
        const uint3 before = u_cnt.Load3(same_last + tile);
        travelled += int2(before.x & 4095u, (before.x >> 12) & 4095u);
        path += before.y & 0xffffu;
        pairs += before.y >> 16;
        const float2 earlier = float2(same_split(before.z));
        if (stride != 0 && dot(float2(one), earlier) > 0.5 * float(stride) * length(earlier)) running = min((before.x >> 24) + 1u, 255u);
    }
    const uint3 now = uint3((uint(travelled.x) & 4095u) | ((uint(travelled.y) & 4095u) << 12) | (running << 24),
                            (path & 0xffffu) | (pairs << 16), same_pair(one.x, one.y));
    if (same_apart != 0u && u_mask[group.xy] > 0.0) {
        const uint2 then = u_cnt.Load2(same_then + tile);
        // The way travelled since then, the shorter way round. A pattern has to move two pixels or more to look the same.
        const int2 way = (int2(now.x & 4095u, (now.x >> 12) & 4095u) - int2(then.x & 4095u, (then.x >> 12) & 4095u)) << 20 >> 20;
        const float far_away = length(float2(way));
        if (running >= kSameRun ||
            (far_away >= kSameWay * kSameTravel && far_away >= kSameDirect * float((path - then.y) & 0xffffu) &&
             float((pairs - (then.y >> 16)) & 0xffffu) >= kSamePairs * float(same_apart))) u_mask[group.xy] = -2.0;
    }
    u_cnt.Store3(same_now + tile, now);
}
// same_view: the view as a whole stands still when at least half of the tiles with detail are the same again. One group for
// the whole picture, twice a pair. mode 0, on same_sums' verdicts, for measure: unless the pair before (same_judged: there is
// one that was compared) found that most of what looked the same had moved. mode 1, on same_tiles' verdicts, for same_still and
// the next pair. gw, gh: the tiles.
#define same_judged have_hist
static const uint kSameViewLeast = 32u;
groupshared uint view_same, view_changed, view_moved;
[numthreads(1024, 1, 1)]
void same_view(uint lane : SV_GroupIndex) {
    if (lane == 0) { view_same = 0; view_changed = 0; view_moved = 0; }
    GroupMemoryBarrierWithGroupSync();
    for (uint i = lane; i < gw * gh; i += 1024u) {
        const float verdict = t_valid.Load(int3(i % gw, i / gw, 0));
        if (verdict > 1.5) InterlockedAdd(view_same, 1u);
        else if (verdict < 0.0) InterlockedAdd(view_changed, 1u);
        if (verdict < -1.5) InterlockedAdd(view_moved, 1u);
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane != 0) return;
    bool still = view_same >= kSameViewLeast && view_same >= view_changed;
    if (mode == 0u) {
        if (same_judged != 0u && u_cnt.Load(SAME_MOVED) != 0u) still = false;
        u_cnt.Store(SAME_DIFFER, view_changed);
    } else {
        u_cnt.Store(SAME_MOVED, view_moved > view_same ? 1u : 0u);
        u_cnt.Store(SAME_GONE, view_moved);
    }
    u_cnt.Store(SAME_VIEW, still ? 1u : 0u);
}
// same_still: a tile that is the same, with detail that is the same in it or beside it and few changed tiles
// around it, did not move: its pixels are handed on as measured, no motion. Only where the screen's own motion is
// known and is none. In a view that stands still as a whole every tile that is the same did not move, whatever the fit says
// there, and also without one: what it says is the error of its samples. Everything else stays exactly as measured. t_valid: the
// verdicts; t_color, t_res: the depth and the screen's model, as in measure; u_enc, u_mask: the total field and its
// validity, corrected in place.
groupshared uint still_here;
[numthreads(16, 16, 1)]
void same_still(uint3 group : SV_GroupID, uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
    if (lane == 0) {
        still_here = 0;
        [branch] if (t_valid.Load(int3(group.xy, 0)) > 0.0) {
            int changed = 0, detail = 0;
            [unroll] for (int k = 0; k < 9; ++k) {
                const float verdict = t_valid.Load(int3(int2(group.xy) + int2(k % 3 - 1, k / 3 - 1), 0)); // outside the picture: 0
                changed += verdict < 0.0 ? 1 : 0;
                detail += verdict > 1.5 ? 1 : 0;
            }
            if (u_cnt.Load(SAME_VIEW) != 0u) still_here = 1;
            else if (changed <= 3 && detail > 0) {
                const uint2 px = min(group.xy * 16u + 8u, uint2(w, h) - 1u);
                const float nearness = nearness_of(t_color[px].x);
                const int row = screen_row(nearness);
                if (row >= 0) // no fit: whether the screen moves is not known, so nothing is overruled
                    still_here = length(screen_at(float2(px) + 0.5 - float2(jitter_x, jitter_y), min(nearness, t_res[int2(5, row)].y), row)) <= 0.25 ? 1 : 0;
            }
            if (still_here != 0) u_cnt.InterlockedAdd(40, 1u);
        }
        u_cnt.InterlockedAdd(44, 1u);
    }
    GroupMemoryBarrierWithGroupSync();
    if (still_here != 0 && id.x < w && id.y < h) {
        u_enc[id.xy] = float4(0, 0, 0, 0);
        u_mask[id.xy] = 1.0;
    }
}
)" R"(
// ---- A scene cut with no camera (the correction 2). DLSS is given vectors only, so a pair with
// no usable vector does not drop its history: only a reset does, and the cut is known here on the
// GPU first. Until the CPU has read it back and submitted that reset, the temporal output would
// still blend the old scene in, so those frames show their own current picture instead.
// u_cnt is the context's state buffer here, updated in execution order:
//   word 0  the frame of the newest pair flagged as a scene change     word 2  1 once there is one
//   word 1  1 when this frame shows its current picture instead of the temporal output
// frame_reset is the newest frame submitted with a DLSS reset, this one included when it carries it.
[numthreads(1, 1, 1)]
void cut_state(uint3 id : SV_DispatchThreadID) {
    uint flagged = u_cnt.Load(0), have = u_cnt.Load(8);
    if (has_cost == 2 && (t_cost[int2(1, 0)] & 15u) != 0) { flagged = frame_now; have = 1u; }
    bool pending = have != 0u && int(flagged - frame_reset) > 0;
    u_cnt.Store(0, flagged);
    u_cnt.Store(8, have);
    u_cnt.Store(4, pending ? 1u : 0u);
}
// After DLSS: t_color is the picture DLSS was given, u_enc its output, w x h the output's size
// (the same size under DLAA, where this is an exact copy; a plain enlargement otherwise).
// A group covers a 32x32 tile (compute_flow.cpp kCutTile). On ordinary frames it exits
// before touching either image. On a cut, the 8x8 lanes write sixteen coalesced patches.
[numthreads(8, 8, 1)]
void cut_show(uint3 group : SV_GroupID, uint3 lane : SV_GroupThreadID) {
    if (u_cnt.Load(4) == 0u) return;
    const uint2 first = group.xy * 32 + lane.xy;
    [unroll] for (uint y = 0; y < 4; ++y) {
        [unroll] for (uint x = 0; x < 4; ++x) {
            const uint2 p = first + uint2(x, y) * 8;
            if (p.x < w && p.y < h)
                u_enc[p] = t_color.SampleLevel(s_lin, (float2(p) + 0.5) / float2(w, h), 0);
        }
    }
}
)" R"(
// ---- VARIANT: motion/neighbour-motion. core/neighbour_motion.hpp is these
// programs on the CPU and says why they exist; the two are kept in step by hand: same samples, same order,
// same constants. In short: a place the pictures could not decide (it follows the screen's or its region's
// motion, or was measured as moving with the screen) may borrow the motion its NEIGHBOURHOOD measured on a
// wider, two-scale picture check (anchors every 16 pixels), but only as far as the engine's own vector there
// supports it (+0.5 px), and further only where a small picture check of its own clearly agrees. Every step
// is a smooth ramp, so nothing flips between frames.
// Positions follow the reference: X is a pixel index of the current raster (the pixel's centre), and the
// stabilised pictures are read at X - jitter (both pictures are stabilised, so the pair's jitter delta is 0).
// nb_down: t_cur/t_prev the source level of the current/previous picture, w x h; ew x eh the level made;
//   mode 1: the source is the stabilised colour picture (its luma is taken); u_enc/u_mask the two levels made.
// nb_anchor: t_cur/t_prev the half-size luma, t_color/t_res the 1/8-size luma, t_hist measure's per-pixel
//   hypothesis and decision (nb_aux), t_raw the engine's vector; u_enc the anchors' vectors and hypotheses,
//   u_hist their confidence, observability and coarse witness.
// nb_weight: t_hist the anchors' vectors, t_cur their checks; u_enc each anchor's weight w and w * vector.
// nb_apply: t_hist nb_aux, t_cur/t_prev the half-size luma, t_color the anchors' weights, t_raw the engine's
//   vector; u_enc the total field, changed only where the formula moves it.
static const float kNbStep = 16.0, kNbHalfStep = 8.0;
float nb_ramp(float x, float a, float b) { float t = saturate((x - a) / (b - a)); return t * t * (3.0 - 2.0 * t); }
// Bilinear with texel centres at integer coordinates, clamped as the reference clamps (to size - 1.001).
float nb_bil(Texture2D<float4> t, uint2 sz, float2 c) {
    c = clamp(c, 0.0, float2(sz) - 1.001);
    const int2 i = int2(c); const float2 f = c - float2(i);
    const float a = t.Load(int3(i, 0)).x, b = t.Load(int3(i + int2(1, 0), 0)).x;
    const float d = t.Load(int3(i + int2(0, 1), 0)).x, e = t.Load(int3(i + int2(1, 1), 0)).x;
    return lerp(lerp(a, b, f.x), lerp(d, e, f.x), f.y);
}
float nb_bil2(Texture2D<float2> t, uint2 sz, float2 c) { // the same, for a picture bound where a two-channel one is declared
    c = clamp(c, 0.0, float2(sz) - 1.001);
    const int2 i = int2(c); const float2 f = c - float2(i);
    const float a = t.Load(int3(i, 0)).x, b = t.Load(int3(i + int2(1, 0), 0)).x;
    const float d = t.Load(int3(i + int2(0, 1), 0)).x, e = t.Load(int3(i + int2(1, 1), 0)).x;
    return lerp(lerp(a, b, f.x), lerp(d, e, f.x), f.y);
}
float4 nb_bil4(Texture2D<float4> t, uint2 sz, float2 c) {
    c = clamp(c, 0.0, float2(sz) - 1.001);
    const int2 i = int2(c); const float2 f = c - float2(i);
    return lerp(lerp(t.Load(int3(i, 0)), t.Load(int3(i + int2(1, 0), 0)), f.x),
                lerp(t.Load(int3(i + int2(0, 1), 0)), t.Load(int3(i + int2(1, 1), 0)), f.x), f.y);
}
uint2 nb_half_size() { return uint2(w, h) / 2u; }
uint2 nb_coarse_size() { return uint2(w, h) / 2u / 2u / 2u; }
// nb_anchor and nb_weight: the anchors' spacing, 16 or (VARIANT motion/neighbour-two-grid) 8. nb_apply: 1 when the
// two-grid evidence and the neighbours' competition run, 0 for the single 16-pixel grid. (A field cut_state uses.)
#define nb_grid frame_reset
uint2 nb_anchors_at(uint step) { return (uint2(w, h) + step / 2u - 1u) / step; }
uint2 nb_anchors() { return nb_anchors_at(16u); }
// The reference's at() and coarse reads, at a stabilised position s (pixel index minus the jitter).
float nb_cur(float2 s) { return nb_bil(t_cur, nb_half_size(), (s - 0.5) * 0.5); }
float nb_prev(float2 s) { return nb_bil(t_prev, nb_half_size(), (s - 0.5) * 0.5); }
float nb_coarse_cur(float2 s) { return nb_bil(t_color, nb_coarse_size(), (s - 3.5) / 8.0); }
float nb_coarse_prev(float2 s) { return nb_bil2(t_res, nb_coarse_size(), (s - 3.5) / 8.0); }
// The pixel a sampled (folded) measurement keeps nearest to p; p itself when every pixel is measured.
uint2 nb_kept(uint2 p) {
    if (sample_code == 0u) return p;
    const uint2 block = uint2(max(sample_code & 255u, 1u), max((sample_code >> 8) & 255u, 1u));
    const uint2 pick = uint2((sample_code >> 16) & 255u, sample_code >> 24);
    const uint2 k = (max(p, pick) - pick) / block;
    return min(k, uint2(sample_size & 0xffffu, sample_size >> 16) - 1u) * block + pick;
}
// One level down: the [1,3,3,1]/8 low-pass on both axes, then every second texel (the reference's half()).
[numthreads(8, 8, 1)]
void nb_down(uint3 id : SV_DispatchThreadID) {
    if (id.x >= ew || id.y >= eh) return;
    const float tap[4] = {1.0, 3.0, 3.0, 1.0};
    float a = 0, b = 0;
    [unroll] for (int j = 0; j < 4; ++j) {
        const int sy = clamp(int(2 * id.y) - 1 + j, 0, int(h) - 1);
        [unroll] for (int i = 0; i < 4; ++i) {
            const int sx = clamp(int(2 * id.x) - 1 + i, 0, int(w) - 1);
            const float k = tap[i] * tap[j] / 64.0;
            const float4 c = t_cur.Load(int3(sx, sy, 0)), p = t_prev.Load(int3(sx, sy, 0));
            a += k * (mode == 1u ? luma(c.rgb) : c.x);
            b += k * (mode == 1u ? luma(p.rgb) : p.x);
        }
    }
    u_enc[id.xy] = float4(a, 0, 0, 0);
    u_mask[id.xy] = b;
}
)" R"(
// One anchor (the reference's anchors()): its own vector on a 5 x 5 patch six pixels apart, and three checks.
static const float kNbFit[5] = {-12.0, -6.0, 0.0, 6.0, 12.0};
static const float kNbCheck[4] = {-8.0, -2.0, 2.0, 8.0};
static const float kNbWitness[4] = {-12.0, -4.0, 4.0, 12.0};
// The fit patch's mean squared residual at v (mean-subtracted previous picture against the current one).
float nb_cost(float2 s0, float2 v, float cc[25], out float r[25]) {
    float m = 0;
    [loop] for (int k = 0; k < 25; ++k) { r[k] = nb_prev(s0 + float2(kNbFit[k % 5], kNbFit[k / 5]) + v); m += r[k]; }
    m /= 25.0;
    float e = 0;
    [unroll] for (int q = 0; q < 25; ++q) { r[q] = r[q] - m - cc[q]; e += r[q] * r[q]; }
    return e / 25.0;
}
// The symmetric half-warp check on 16 places: each side mean-subtracted and divided by its own spread.
float nb_check(float2 s0, float2 v) {
    float a[16], b[16], ma = 0, mb = 0;
    [loop] for (int k = 0; k < 16; ++k) {
        const float2 o = float2(kNbCheck[k % 4], kNbCheck[k / 4]);
        a[k] = nb_cur(s0 + o - 0.5 * v); b[k] = nb_prev(s0 + o + 0.5 * v); ma += a[k]; mb += b[k];
    }
    ma /= 16.0; mb /= 16.0;
    float sa = 0, sb = 0;
    [unroll] for (int q = 0; q < 16; ++q) { a[q] -= ma; b[q] -= mb; sa += a[q] * a[q]; sb += b[q] * b[q]; }
    sa = max(sqrt(sa / 16.0), 0.001); sb = max(sqrt(sb / 16.0), 0.001);
    float e = 0;
    [unroll] for (int z = 0; z < 16; ++z) { const float d = a[z] / sa - b[z] / sb; e += d * d; }
    return sqrt(e / 16.0);
}
// The same check on the 1/8-size pictures, 16 places eight pixels apart (the coarse witness).
float nb_witness(float2 s0, float2 v) {
    float a[16], b[16], ma = 0, mb = 0;
    [loop] for (int k = 0; k < 16; ++k) {
        const float2 o = float2(kNbWitness[k % 4], kNbWitness[k / 4]);
        a[k] = nb_coarse_cur(s0 + o - 0.5 * v); b[k] = nb_coarse_prev(s0 + o + 0.5 * v); ma += a[k]; mb += b[k];
    }
    ma /= 16.0; mb /= 16.0;
    float sa = 0, sb = 0;
    [unroll] for (int q = 0; q < 16; ++q) { a[q] -= ma; b[q] -= mb; sa += a[q] * a[q]; sb += b[q] * b[q]; }
    sa = max(sqrt(sa / 16.0), 0.0001); sb = max(sqrt(sb / 16.0), 0.0001);
    float e = 0;
    [unroll] for (int z = 0; z < 16; ++z) { const float d = a[z] / sa - b[z] / sb; e += d * d; }
    return sqrt(e / 16.0);
}
// A repeating pattern along one axis: what of the outer pair (0 + 4) the inner pair (1 + 3) cannot explain,
// once the centre's share is taken out of both (the reference's novelty()). f[row * 5 + col]; rows: by row.
float nb_novelty(float f[25], float scale, bool rows) {
    float g[5], c[5], t[5], mg = 0, mc = 0, mt = 0;
    [unroll] for (int i = 0; i < 5; ++i) {
        const int i0 = rows ? i * 5 : i, step = rows ? 1 : 5;
        g[i] = f[i0 + step] + f[i0 + 3 * step]; c[i] = f[i0 + 2 * step]; t[i] = f[i0] + f[i0 + 4 * step];
        mg += g[i]; mc += c[i]; mt += t[i];
    }
    mg /= 5.0; mc /= 5.0; mt /= 5.0;
    float hh = 0, gh = 0, th = 0;
    [unroll] for (int j = 0; j < 5; ++j) { g[j] -= mg; c[j] -= mc; t[j] -= mt; hh += c[j] * c[j]; gh += g[j] * c[j]; th += t[j] * c[j]; }
    const float den = max(hh / 5.0, 1e-12);
    float gg = 0, gt = 0;
    [unroll] for (int k = 0; k < 5; ++k) { g[k] -= (gh / 5.0) / den * c[k]; t[k] -= (th / 5.0) / den * c[k]; gg += g[k] * g[k]; gt += g[k] * t[k]; }
    const float u = (gt / 5.0) / max(gg / 5.0, 1e-12);
    float rem = 0;
    [unroll] for (int q = 0; q < 5; ++q) { const float r = t[q] - u * g[q]; rem += r * r; }
    return sqrt(rem / 5.0) / (sqrt(scale) + 0.003);
}
[numthreads(8, 8, 1)]
void nb_anchor(uint3 id : SV_DispatchThreadID) {
    const uint2 n = nb_anchors_at(nb_grid);
    if (any(id.xy >= n)) return;
    const uint2 cpx = nb_kept(id.xy * nb_grid + nb_grid / 2u);
    const float4 aux = t_hist.Load(int3(cpx, 0));
    const uint flags = uint(aux.z + 0.5);
    const float2 hyp = aux.xy;
    float2 raw = t_raw[cpx];
    if ((flags & 16u) == 0u || any(isnan(raw)) || any(isinf(raw)) || !(length(raw - hyp) < 64.0)) raw = hyp;
    const float2 s0 = float2(cpx) - float2(jitter_x, jitter_y);
    float cc[25], gx[25], gy[25], mc = 0, mgx = 0, mgy = 0;
    [loop] for (int k = 0; k < 25; ++k) {
        const float2 s = s0 + float2(kNbFit[k % 5], kNbFit[k / 5]);
        cc[k] = nb_cur(s);
        gx[k] = 0.5 * (nb_cur(s + float2(1, 0)) - nb_cur(s - float2(1, 0)));
        gy[k] = 0.5 * (nb_cur(s + float2(0, 1)) - nb_cur(s - float2(0, 1)));
        mc += cc[k]; mgx += gx[k]; mgy += gy[k];
    }
    mc /= 25.0; mgx /= 25.0; mgy /= 25.0;
    float aa = 0, bb = 0, ab = 0;
    [unroll] for (int q = 0; q < 25; ++q) {
        cc[q] -= mc; gx[q] -= mgx; gy[q] -= mgy;
        aa += gx[q] * gx[q]; bb += gy[q] * gy[q]; ab += gx[q] * gy[q];
    }
    aa /= 25.0; bb /= 25.0; ab /= 25.0;
    const float eig = 0.5 * (aa + bb - sqrt((aa - bb) * (aa - bb) + 4.0 * ab * ab));
    aa += 0.000004; bb += 0.000004;
    const float det = aa * bb - ab * ab;
    // The seed: whichever of the hypothesis and the engine's vector leaves the lower residual on the patch.
    float r[25], r1[25];
    const float e_h = nb_cost(s0, hyp, cc, r);
    const float e_r = nb_cost(s0, raw, cc, r1);
    float2 v = hyp;
    float cost = e_h;
    if (e_r < e_h) { v = raw; cost = e_r; [unroll] for (int z = 0; z < 25; ++z) r[z] = r1[z]; }
    float2 best = v;
    [loop] for (int it = 0; it < 2; ++it) { // [loop]: unrolled, the two steps' patch costs made nb_anchor take minutes to compile (CI timeout)
        float bx = 0, by = 0;
        [unroll] for (int k2 = 0; k2 < 25; ++k2) { bx += gx[k2] * r[k2]; by += gy[k2] * r[k2]; }
        bx /= 25.0; by /= 25.0;
        const float2 d = float2(ab * by - bb * bx, ab * bx - aa * by) / det;
        v += d / max(1.0, length(d) / 2.0);
        const float e = nb_cost(s0, v, cc, r);
        if (e < cost) { best = v; cost = e; }
    }
    const float e0 = nb_check(s0, hyp), e1 = nb_check(s0, best);
    const float gain = (e0 - e1) / (e0 + 0.015);
    float conf = nb_ramp(length(best - hyp), 0.45, 0.9) * nb_ramp(gain, 0.15, 0.50) * nb_ramp(sqrt(max(0.0, eig)), 0.0015, 0.005);
    const float2 far_end = float2(cpx) + best;
    const bool inside = all(float2(cpx) >= 24.0) && all(float2(cpx) < float2(w, h) - 24.0) && all(far_end >= 24.0) && all(far_end < float2(w, h) - 24.0);
    if (!inside || (flags & 64u) == 0u) conf = 0;
    const float s_h = nb_witness(s0, hyp), s_v = nb_witness(s0, best);
    // Fine detail the coarse picture does not already carry (with its own exposure and offset fitted out).
    float f[25], l[25], mf = 0, ml = 0;
    [loop] for (int k3 = 0; k3 < 25; ++k3) {
        const float2 s = s0 + float2(-8.0 + 4.0 * float(k3 % 5), -8.0 + 4.0 * float(k3 / 5));
        f[k3] = nb_cur(s); l[k3] = nb_coarse_cur(s); mf += f[k3]; ml += l[k3];
    }
    mf /= 25.0; ml /= 25.0;
    float fl = 0, ll = 0, ff = 0;
    [unroll] for (int q3 = 0; q3 < 25; ++q3) { f[q3] -= mf; l[q3] -= ml; fl += f[q3] * l[q3]; ll += l[q3] * l[q3]; ff += f[q3] * f[q3]; }
    const float beta = (fl / 25.0) / max(ll / 25.0, 1e-8);
    float ind = 0;
    [unroll] for (int z3 = 0; z3 < 25; ++z3) { const float d = f[z3] - beta * l[z3]; ind += d * d; }
    const float scale = ff / 25.0;
    float observable = nb_ramp(sqrt(ind / 25.0) / (sqrt(scale) + 0.003), 0.18, 0.40);
    observable *= nb_ramp(max(nb_novelty(f, scale, true), nb_novelty(f, scale, false)), 0.001, 0.005);
    const float coarse = nb_ramp((s_h - s_v) / (s_h + 0.015), 0.04, 0.28);
    u_enc[id.xy] = float4(best, hyp);
    u_hist[id.xy] = float4(conf, observable, coarse, 0);
}
)" R"(
// Each anchor's weight (the reference's weights()): its confidence and observability, and either a
// neighbour that measured the same own motion or, for a clearly larger one, the coarse witness.
[numthreads(8, 8, 1)]
void nb_weight(uint3 id : SV_DispatchThreadID) {
    const int2 n = int2(nb_anchors_at(nb_grid));
    if (any(int2(id.xy) >= n)) return;
    const float4 a = t_hist.Load(int3(id.xy, 0));
    const float4 checks = t_cur.Load(int3(id.xy, 0));
    const float2 res = a.xy - a.zw;
    float corroborated = 0;
    const int2 nb[4] = {int2(0, -1), int2(0, 1), int2(-1, 0), int2(1, 0)};
    [unroll] for (int k = 0; k < 4; ++k) {
        const int2 q = int2(id.xy) + nb[k];
        const int2 qc = clamp(q, int2(0, 0), n - 1); // the residual is edge-padded, the confidence zero-padded
        const float4 o = t_hist.Load(int3(qc, 0));
        const float cw = all(q == qc) ? t_cur.Load(int3(qc, 0)).x : 0.0;
        const float agree = 1.0 - nb_ramp(length(res - (o.xy - o.zw)), 0.45, 0.9 + 0.15 * length(res));
        corroborated = max(corroborated, agree * cw);
    }
    const float wt = checks.x * checks.y * max(nb_ramp(corroborated, 0.08, 0.40), checks.z * nb_ramp(length(res), 0.9, 1.45));
    u_enc[id.xy] = float4(wt * a.xy, wt, 0);
    u_mask[id.xy] = wt; // the weight alone, for nb_apply to read the 8-pixel grid where only a one-channel picture is free
}
// The small check of one place (the reference's score()): five places four pixels apart, half-warped both ways.
float nb_score(float2 s0, float2 v) {
    const float2 cross_[5] = {float2(0, 0), float2(4, 0), float2(-4, 0), float2(0, 4), float2(0, -4)};
    float a[5], b[5], ma = 0, mb = 0;
    [unroll] for (int k = 0; k < 5; ++k) { a[k] = nb_cur(s0 + cross_[k] - 0.5 * v); b[k] = nb_prev(s0 + cross_[k] + 0.5 * v); ma += a[k]; mb += b[k]; }
    ma /= 5.0; mb /= 5.0;
    float e = 0;
    [unroll] for (int q = 0; q < 5; ++q) { const float d = (a[q] - ma) - (b[q] - mb); e += d * d; }
    return sqrt(e / 5.0);
}
// The reference's guarded(): from base toward proposed only as far as the engine's own vector supports it (+0.5 px),
// further only as far as the small check prefers it.
float2 nb_guarded(float2 s0, float2 base, float2 proposed, bool engine_valid, float2 engine) {
    const float span = length(proposed - base);
    if (!(span > 0.0)) return base;
    const float2 dir = (proposed - base) / max(span, 1e-8);
    const float limit = engine_valid ? max(0.0, dot(engine - base, dir)) + 0.5 : 0.0;
    float admissible = min(span, limit);
    if (span > limit) {
        const float e0 = nb_score(s0, base), e1 = nb_score(s0, proposed);
        admissible += nb_ramp((e0 - e1) / (e0 + 0.003), 0.25, 0.50) * (span - limit);
    }
    return admissible > 0.0 ? base + dir * admissible : base;
}
// ---- VARIANT: motion/neighbour-two-grid (the team revised maths, 2026-12-10 22:31 PT, combined-wwii-dec10
// neighbor_math.py and neighbor_support.py). core/neighbour_motion.hpp TwoGrid is the same on the CPU.
// The reference's patch_score(): 3 x 3 places `scale` pixels apart, each side mean-subtracted, half-warped both ways.
float nb_patch(float2 s0, float2 v, float scale) {
    float a[9], b[9], ma = 0, mb = 0;
    [unroll] for (int k = 0; k < 9; ++k) {
        const float2 o = scale * float2(float(k % 3) - 1.0, float(k / 3) - 1.0);
        a[k] = nb_cur(s0 + o - 0.5 * v); b[k] = nb_prev(s0 + o + 0.5 * v); ma += a[k]; mb += b[k];
    }
    ma /= 9.0; mb /= 9.0;
    float e = 0;
    [unroll] for (int q = 0; q < 9; ++q) { const float d = (a[q] - ma) - (b[q] - mb); e += d * d; }
    return sqrt(e / 9.0);
}
// The 8-pixel grid's weights: w * vector in t_res (two channels), w alone in t_valid.
float2 nb_bil_rg(Texture2D<float2> t, uint2 sz, float2 c) {
    c = clamp(c, 0.0, float2(sz) - 1.001);
    const int2 i = int2(c); const float2 f = c - float2(i);
    return lerp(lerp(t.Load(int3(i, 0)), t.Load(int3(i + int2(1, 0), 0)), f.x), lerp(t.Load(int3(i + int2(0, 1), 0)), t.Load(int3(i + int2(1, 1), 0)), f.x), f.y);
}
float nb_bil_r(Texture2D<float> t, uint2 sz, float2 c) {
    c = clamp(c, 0.0, float2(sz) - 1.001);
    const int2 i = int2(c); const float2 f = c - float2(i);
    return lerp(lerp(t.Load(int3(i, 0)), t.Load(int3(i + int2(1, 0), 0)), f.x), lerp(t.Load(int3(i + int2(0, 1), 0)), t.Load(int3(i + int2(1, 1), 0)), f.x), f.y);
}
// From the single grid's answer o: (1) the 8-pixel grid's answer f competes on two patch sizes and is blended in by
// S(0.08, 0.43, min(g3, g7)); (2) the four surrounding 16-pixel anchors offer their own motion relative to the
// screen's (h(x) + v(a) - h(a)), the best positive gain ranked by (0.88 + 0.12 share) wins, blended in by
// S(0.12, 0.50, rank) after guarded(); (3) all of it applied relative to o only as far as
// S(0.25, 0.65, max(|o - h|, |r - h|)) * S(0.25, 0.65, max(|o|, |r|)), r the engine's vector (o when invalid).
float2 nb_two_grid(uint2 px, float2 s0, float2 base, float2 o, bool engine_valid, float2 engine) {
    const uint2 n8 = nb_anchors_at(8u);
    const float2 c8 = (float2(px) - 4.0) / 8.0;
    const float m8w = nb_bil_r(t_valid, n8, c8);
    const float2 m8v = nb_bil_rg(t_res, n8, c8);
    const float2 f = nb_guarded(s0, base, base + nb_ramp(m8w, 0.055, 0.48) * (m8v / max(m8w, 0.00001) - base), engine_valid, engine);
    float2 e = o;
    if (length(f - o) > 0.07) {
        const float e3 = nb_patch(s0, o, 3.0), e7 = nb_patch(s0, o, 7.0);
        const float g3 = (e3 - nb_patch(s0, f, 3.0)) / (e3 + 0.002), g7 = (e7 - nb_patch(s0, f, 7.0)) / (e7 + 0.002);
        e = o + nb_ramp(min(g3, g7), 0.08, 0.43) * (f - o);
    }
    float2 best = e;
    float top = 0;
    if (all(float2(px) > 20.0) && all(float2(px) < float2(w, h) - 20.0)) {
        const uint2 n = nb_anchors();
        const float2 g = clamp((float2(px) - kNbHalfStep) / kNbStep, 0.0, float2(n) - 1.001);
        const int2 i = int2(g); const float2 fr = g - float2(i);
        const float e3 = nb_patch(s0, e, 3.0), e7 = nb_patch(s0, e, 7.0);
        // [loop]: unrolled, the four anchors' patch checks made nb_apply take minutes to compile (CI timeout).
        [loop] for (int k = 0; k < 4; ++k) {
            const int2 d = int2(k & 1, k >> 1), a = i + d;
            const float share = (d.x != 0 ? fr.x : 1.0 - fr.x) * (d.y != 0 ? fr.y : 1.0 - fr.y);
            const float4 wa = t_color.Load(int3(a, 0));
            if (!(wa.z > 0.10) || !(share > 0.02)) continue;
            const float2 alt = base + (wa.xy / wa.z - t_hist.Load(int3(nb_kept(uint2(a) * 16u + 8u), 0)).xy);
            const float dist = length(alt - e);
            if (!(dist > 0.32 && dist < 32.0)) continue;
            const float gain = min((e3 - nb_patch(s0, alt, 3.0)) / (e3 + 0.002), (e7 - nb_patch(s0, alt, 7.0)) / (e7 + 0.002));
            const float rank = gain * (0.88 + 0.12 * share);
            if (rank > top) { top = rank; best = alt; }
        }
    }
    const float2 nv = e + nb_ramp(top, 0.12, 0.50) * (nb_guarded(s0, base, best, engine_valid, engine) - e);
    const float2 r = engine_valid ? engine : o;
    const float support = nb_ramp(max(length(o - base), length(r - base)), 0.25, 0.65) * nb_ramp(max(length(o), length(r)), 0.25, 0.65);
    return o + support * (nv - o);
}
static const float kWithheldFlat = 0.005; // core/neighbour_motion.hpp kWithheldFlat
// VARIANT: motion/withheld-engine-recovery: the reference's error(): 4 x 4 places at -6, -2, 2, 6 px, each side
// mean-subtracted, half-warped both ways.
float nb_withheld_check(float2 s0, float2 v) {
    float a[16], b[16], ma = 0, mb = 0;
    [unroll] for (int k = 0; k < 16; ++k) {
        const float2 o = float2(-6.0 + 4.0 * float(k % 4), -6.0 + 4.0 * float(k / 4));
        a[k] = nb_cur(s0 + o - 0.5 * v); b[k] = nb_prev(s0 + o + 0.5 * v); ma += a[k]; mb += b[k];
    }
    ma /= 16.0; mb /= 16.0;
    float e = 0;
    [unroll] for (int q = 0; q < 16; ++q) { const float d = (a[q] - ma) - (b[q] - mb); e += d * d; }
    return sqrt(e / 16.0);
}
// One pixel (the reference's predict() and guarded()). Only places that follow the screen's or their
// region's motion, or were measured as moving with it, are eligible; their total vector IS that motion.
[numthreads(8, 8, 1)]
void nb_apply(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    if (gi == 0) gs[0] = 0;
    GroupMemoryBarrierWithGroupSync();
    uint2 px = id.xy;
    bool inside = true;
    if (sample_code != 0u) {
        inside = id.x < (sample_size & 0xffffu) && id.y < (sample_size >> 16);
        px = id.xy * uint2(max(sample_code & 255u, 1u), max((sample_code >> 8) & 255u, 1u)) + uint2((sample_code >> 16) & 255u, sample_code >> 24);
    }
    if (inside && px.x < w && px.y < h) {
        const float4 aux = t_hist.Load(int3(px, 0));
        const uint flags = uint(aux.z + 0.5), why = flags & 15u;
        if ((flags & 64u) != 0u && (why == 2u || why == 3u || why == 7u)) {
            const float2 base = aux.xy;
            const bool engine_valid = (flags & 16u) != 0u;
            float2 engine = t_raw[px];
            if (!engine_valid || any(isnan(engine)) || any(isinf(engine))) engine = base;
            const float2 s0 = float2(px) - float2(jitter_x, jitter_y);
            const float4 m = nb_bil4(t_color, nb_anchors(), (float2(px) - kNbHalfStep) / kNbStep);
            const float2 o = nb_guarded(s0, base, base + nb_ramp(m.z, 0.055, 0.48) * (m.xy / max(m.z, 0.00001) - base), engine_valid, engine);
            float2 v = o;
            if ((nb_grid & 1u) != 0u) v = nb_two_grid(px, s0, base, o, engine_valid, engine);
            if (any(v != base)) {
                u_enc[px] = float4(v, 0, 0);
                InterlockedAdd(gs[0], 1u);
            }
        } else if ((nb_grid & 2u) != 0u && why == 6u && (flags & 16u) != 0u) {
            // VARIANT: motion/withheld-engine-recovery (the team, 2026-12-10, withheld_cost_ablation.py "NVIDIA raw +
            // picture"): a place measure withheld takes the engine's own vector when the two pictures agree with it
            // clearly better than with no motion at all, and its far end stays 12 px inside the picture. A flat place
            // (no motion leaves an error under kWithheldFlat) cannot confirm anything: it stays withheld.
            const float2 engine = t_raw[px];
            const float2 s0 = float2(px) - float2(jitter_x, jitter_y);
            const float2 far_end = float2(px) + engine;
            const float still_error = nb_withheld_check(s0, float2(0, 0));
            if (all(isfinite(engine)) && all(far_end >= 12.0) && all(far_end < float2(w, h) - 12.0) && still_error > kWithheldFlat &&
                nb_withheld_check(s0, engine) <= 0.75 * still_error) {
                u_enc[px] = float4(engine, 0, 0);
                u_mask[px] = kTotalApproximate; // as the engine's unconfirmed answer (code 5)
                InterlockedAdd(gs[0], 1u);
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0 && gs[0] != 0) u_cnt.InterlockedAdd(cnt_off + 9 * 4, gs[0]);
}
)" R"(
// Paired-picture stillness on the raw raster. Two blur scales suppress the Fold
// grid before solving for subpixel translation. Shifts and kernel radii use
// full-size pixels even when the pictures themselves were folded.
float3 still_sample(Texture2D<float4> picture, float2 uv, float2 pixel, float sigma) {
    const float weights[5] = {0.0544887, 0.2442013, 0.4026200, 0.2442013, 0.0544887};
    float3 sum = 0;
    [unroll] for (int y = 0; y < 5; ++y) {
        [unroll] for (int x = 0; x < 5; ++x) {
            const float2 tap = float2(x - 2, y - 2);
            const float value = dot(picture.SampleLevel(s_lin, uv + tap * sigma * pixel, 0).rgb,
                                    float3(54.213, 182.376, 18.411));
            sum += weights[x] * weights[y] * value * float3(1.0, tap);
        }
    }
    return float3(sum.x, sum.yz / (0.924312 * sigma));
}
groupshared float4 still_a[64];
groupshared float4 still_b[64];
float2 still_fit(float2 uv, float2 pixel, float sigma, uint lane, float2 phase) {
    const float3 cur = still_sample(t_cur, uv - phase, pixel, sigma);
    const float3 prev = still_sample(t_prev, uv + phase, pixel, sigma);
    const float2 g = (cur.yz + prev.yz) * 0.5;
    const float error = cur.x - prev.x;
    still_a[lane] = float4(g.x * g.x, g.y * g.y, g.x * g.y, g.x * error);
    still_b[lane] = float4(g.y * error, error * error, 0, 0);
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint n = 32; n > 0; n /= 2) {
        if (lane < n) {
            still_a[lane] += still_a[lane + n];
            still_b[lane] += still_b[lane + n];
        }
        GroupMemoryBarrierWithGroupSync();
    }
    const float4 a = still_a[0] / 64.0;
    const float2 b = still_b[0].xy / 64.0;
    GroupMemoryBarrierWithGroupSync();
    const float det = a.x * a.y - a.z * a.z;
    const float lower = 0.5 * (a.x + a.y - length(float2(a.x - a.y, 2.0 * a.z)));
    const float2 fit = float2(a.y * a.w - a.z * b.x, a.x * b.x - a.z * a.w) / max(det, 1e-6);
    const float residual = b.y - dot(fit, float2(a.w, b.x));
    return lower > 0.10 && residual < 16.0 && all(abs(fit) < 64.0) ? fit : float2(1000, 1000);
}

[numthreads(8, 8, 1)]
void still_tile(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID, uint lane : SV_GroupIndex) {
    const float2 margin = float2(0.03, 0.07);
    const float2 uv = margin + (1.0 - 2.0 * margin) *
        (float2(group.xy) + (float2(thread.xy) + 0.5) / 8.0) / float2(64, 16);
    const float2 phase = 0.5 * float2(dj_x, dj_y) / float2(w, h);
    const float2 pixel = 1.0 / float2(ew, eh);
    const float2 fine = still_fit(uv, pixel, 2.5, lane, phase);
    const float2 coarse = still_fit(uv, pixel, 4.0, lane, phase);
    if (lane == 0)
        u_enc[group.xy] = any(fine >= 1000.0) || any(coarse >= 1000.0)
                       ? float4(1000, 1000, 1000, 1000) : float4(fine, coarse);
}

groupshared float4 still_sorted[128];
groupshared uint still_count;
[numthreads(128, 1, 1)]
void still_regions(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    // VARIANT: camera/scene-pair-ranking
    // Reduce the already measured tiles to 40 independent neighbourhoods.
    // No engine vectors, camera fit or downstream motion enter these votes.
    const bool site = group.x >= 4;
    const uint index = site ? group.x - 4 + 20*group.y : 0;
    const uint2 cell = uint2(index % 8, index / 8);
    if (lane == 0) still_count = 0;
    const uint row = cell.y*16/5;
    const uint rows = (cell.y+1)*16/5 - row;
    const uint2 tile = site ? uint2(cell.x*8, row) + uint2(lane%8, lane/8)
                            : group.xy * uint2(16, 8) + uint2(lane % 16, lane / 16);
    const float4 v = site && lane >= 8*rows ? float4(1000,1000,1000,1000) : t_cur.Load(int3(tile,0));
    still_sorted[lane] = v;
    GroupMemoryBarrierWithGroupSync();
    if (v.x < 1000.0) InterlockedAdd(still_count, 1);
    for (uint size = 2; size <= 128; size *= 2) {
        for (uint step = size / 2; step > 0; step /= 2) {
            const uint peer = lane ^ step;
            const float4 a = still_sorted[lane];
            const float4 b = still_sorted[peer];
            GroupMemoryBarrierWithGroupSync();
            still_sorted[lane] = ((lane & size) == 0) == (lane < peer) ? min(a, b) : max(a, b);
            GroupMemoryBarrierWithGroupSync();
        }
    }
    if (lane == 0) {
        const uint n = max(still_count, 1u);
        const float4 fit = (still_sorted[(n-1)/2]+still_sorted[n/2])*0.5;
        if (!site) {
            u_enc[group.xy] = n >= 28 ? fit : float4(1000,1000,1000,1000);
            return;
        }
        const float2 uv = float2(0.03, 0.07) + float2(0.94, 0.86) * (float2(cell)+0.5) / float2(8,5);
        const int2 p = int2(uv * float2(w,h) + float2(jitter_x,jitter_y));
        const float z = t_color[p].x;
        const float4 near_z = float4(t_color[p+int2(4,0)].x,t_color[p-int2(4,0)].x,
                                     t_color[p+int2(0,4)].x,t_color[p-int2(0,4)].x);
        const float2 slope = (near_z.xz - near_z.yw) / 8.0;
        const float2 bend = abs((near_z.xz + near_z.yw)*0.5 - z);
        const float2 mean = (fit.xy+fit.zw)*0.5;
        const bool valid = n>=5 && length(fit.xy-fit.zw) < .25+.10*length(mean)
                         && (t_cost[int2(1,0)] & 15u)==0;
        u_cnt.Store4(24*index,asuint(float4(mean,valid ? z : -1.0,slope.x)));
        u_cnt.Store2(24*index+16,asuint(float2(slope.y,max(bend.x,bend.y))));
    }
}
)";

// VARIANT: flow/frame-candidates
// The block search's grid reconsidered against the frame's own most common vectors, before the
// expansion, the camera fit and `measure` read it. core/flow_candidates.hpp is this pass on the CPU
// and says why it exists and what it keeps; the two are kept in step by hand: same candidates, same
// samples, same order of decisions, same constants. Same root signature and constants block as
// kFlowShader (a separate source because its registers hold other kinds of resource):
//   t0 the search's grid (R16G16_SINT, one vector per 8x8 block)   t5 / t6 the pair's pictures
//   u0 votes, 256 x 256 R32_UINT, one cell per vector within 127 pixels
//   u1 the grid handed on
//   u2 words 0..7 the candidates, strongest first, as (support << 16) | (y + 128) << 8 | (x + 128);
//      word 8 blocks that took a candidate, word 9 blocks that had one to compare, word 11 blocks cand_settle
//      changed, words 12..19 the blocks each candidate won
//   u3 512 x 512 R32_UINT, one cell per whole-pixel vector within 255 pixels: what the pictures said about each
//      own vector, one up where they refuted it, three down where they confirmed it (cand_apply; cand_settle reads it)
//   cost_max: the support a vector needs to be offered
// cand_clear and cand_pick visit histogram cells; cand_count visits blocks; cand_apply dispatches a group per block.
inline const char kCandidateShader[] = R"(
Texture2D<int2>   t_grid : register(t0);
Texture2D<float4> t_cur  : register(t5);
Texture2D<float4> t_prev : register(t6);
RWTexture2D<uint> u_votes : register(u0);
RWByteAddressBuffer u_asked : register(u0); // cand_ask, cand_settle_ask: the blocks that need the pictures
ByteAddressBuffer t_asked : register(t3);   // the same list, read by cand_apply / cand_settle
RWTexture2D<int2> u_grid  : register(u1);
Texture2D<int2>   t_whole  : register(t1); // cand_engine_out: the other engine's grid in whole pixels (cand_engine_in's answer)
Texture2D<int2>   t_chosen : register(t2); // cand_engine_out: in half pixels if half_steps is set
RWByteAddressBuffer u_top : register(u2);
RWTexture2D<uint> u_evidence : register(u3);
SamplerState s_lin : register(s0);
cbuffer C : register(b0) {
    uint w, h, ew, eh;
    uint half_steps, block, has_cost, cost_max;
    uint cnt_off, gw, gh; float image_ratio;
    float snap_px, image_margin, image_abs, texture_min;
    uint have_hist, agree_min; float dj_x, dj_y;
    float agree_px, agree_cos, jitter_x, jitter_y;
    float history_dx, history_dy; uint frame_now, frame_reset;
};
static const int kWindow = 127, kReach = 8;
static const uint kCount = 8;
static const float kRatio = 0.8, kGain = 0.001;
// A vector is not believed when it was itself refuted (refutations less three times the confirmations) this often ...
static const int kRefutedItself = 3;
static const int kRefuted = 8;          // ... and it and the eight whole-pixel vectors around it together this often
static const uint kSettleWins = 8;      // it gives way only to a candidate that won this many blocks
static const int kEvidence = 255;       // vectors up to this many pixels on each axis have evidence; a longer one is left alone
bool has_evidence(int2 v) { return abs(v.x) <= kEvidence && abs(v.y) <= kEvidence; }
void evidence(int2 v, int amount) { if (has_evidence(v)) InterlockedAdd(u_evidence[uint2(v + 256)], uint(amount)); }
float luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }
bool votes(int2 v) { return any(v != 0) && abs(v.x) <= kWindow && abs(v.y) <= kWindow; }
// Most blocks need no look at the pictures. One thread a block finds the ones that do and answers for the others;
// cand_apply and cand_settle, a group a block, are then started for the listed ones only. The list: words 0..2 the
// groups to start (x up to ASK_ROW, y, 1), word 3 the blocks, then x | y << 16 each.
#define ASK_ROW 1024u
void ask(uint2 b) {
    uint n, before;
    u_asked.InterlockedAdd(12, 1u, n);
    u_asked.Store(16u + 4u * n, b.x | (b.y << 16));
    if (n == 0u) u_asked.Store(8, 1u);
    if (n < ASK_ROW) u_asked.InterlockedMax(0, n + 1u, before);
    if (n % ASK_ROW == 0u) u_asked.InterlockedMax(4, n / ASK_ROW + 1u, before);
}
bool asked(uint2 group, out uint2 b) {
    const uint place = group.y * ASK_ROW + group.x;
    const bool listed = place < t_asked.Load(12);
    const uint word = listed ? t_asked.Load(16u + 4u * place) : 0u;
    b = uint2(word & 0xffffu, word >> 16);
    return listed;
}
int2 vector_of(uint packed) { return int2(int(packed & 255u) - 128, int((packed >> 8) & 255u) - 128); }
// The other engine (NVIDIA's) gives a grid with its own unit: snap_px holds the whole pixels one of its
// steps is worth. cand_engine_in hands the candidates its vectors in whole pixels; cand_engine_out keeps
// the engine's own fine vector wherever the candidates left the block alone, and puts the candidate,
// in the engine's unit, where they changed it (an engine that locked onto a repeat of the texture).
[numthreads(8, 8, 1)]
void cand_engine_in(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gw || id.y >= gh) return;
    uint ww, hh; t_grid.GetDimensions(ww, hh);
    int2 v = (id.x < ww && id.y < hh) ? t_grid.Load(int3(id.xy, 0)) : int2(0, 0);
    u_grid[id.xy] = int2(round(float2(v) * snap_px));
}
[numthreads(8, 8, 1)]
void cand_engine_out(uint3 id : SV_DispatchThreadID) {
    uint ww, hh; t_grid.GetDimensions(ww, hh);
    if (id.x >= ww || id.y >= hh) return;
    int2 v = t_grid.Load(int3(id.xy, 0));
    if (id.x < gw && id.y < gh) {
        int2 whole = t_whole.Load(int3(id.xy, 0)), chosen = t_chosen.Load(int3(id.xy, 0));
        // Compare in the temporary grid's units. Never quantize an unchanged engine vector.
        int units = half_steps != 0 ? 2 : 1;
        if (any(chosen != whole * units)) v = int2(round(float2(chosen) / (units * max(snap_px, 1e-6))));
    }
    u_grid[id.xy] = v;
}
[numthreads(8, 8, 1)]
void cand_clear(uint3 id : SV_DispatchThreadID) {
    if (id.x < 256 && id.y < 256) u_votes[id.xy] = 0u;
    if (id.x < 512 && id.y < 512) u_evidence[id.xy] = 0u;
}
[numthreads(8, 8, 1)]
void cand_count(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gw || id.y >= gh) return;
    int2 v = t_grid.Load(int3(id.xy, 0));
    if (votes(v)) InterlockedAdd(u_votes[uint2(v + 128)], 1u);
}
// Each occupied cell contributes one unique packed key. Each atomic keeps the
// larger key in its slot and passes the smaller on. When all threads finish,
// each slot holds the maximum of everything that reached it, in the same tie
// order as the CPU reference. The host clears all eight slots before dispatch.
[numthreads(8, 8, 1)]
void cand_pick(uint3 id : SV_DispatchThreadID) {
    uint n = u_votes[id.xy];
    if (n < cost_max) return;
    uint key = (min(n, 65535u) << 16) | (id.y << 8) | id.x;
    [unroll] for (uint slot = 0; slot < kCount; ++slot) {
        uint previous;
        u_top.InterlockedMax(slot * 4, key, previous);
        key = min(key, previous);
        if (key == 0) break;
    }
}
// One thread group is one 8x8 block and one thread is one of its pixels, so a block's 64 pixels are
// compared side by side (the first version walked them one after another in a single thread and
// cost about 1.2 ms on a busy 1920x1080 pair on the RTX card; the timing).
// The decisions are flow_candidates.hpp Decide exactly: each pixel writes its own differences, and
// one thread per score adds them in the same order (rows, then columns) as the CPU reference.
//   step 1  per pixel: the block's own vector at whole pixels, and every candidate that may be offered
//   thread 0: the candidate with the least block error; nothing more to do when there is none, or
//           when the own vector's whole-pixel error is already under kGain (no candidate can then
//           be better by kGain) and the candidate's is not clearly worse either (no confirmation to check)
//   step 2  per pixel: the own vector and that candidate at their nine half-pixel places
//   thread 0: the decision, the grid and the two counters
// Dispatched for the blocks cand_ask listed. The only early exit applies to an entire
// group. No per-pixel condition can skip a barrier within a block.
float prev_at(uint2 q, float2 v) { return luma(t_prev.SampleLevel(s_lin, (float2(q) + 0.5 + v) / float2(w, h), 0).rgb); }
// Give concurrent readers different banks. Each score still visits the 64
// pixels in order, including zero padding at a partial block.
#define GC_STRIDE 65
groupshared float gc_sum[18];
groupshared int2 gc_candidates[8];
groupshared uint gc_allowed[8];
groupshared float gc_err[18 * GC_STRIDE]; // step 1: slot 0 the own vector, slots 1..8 the candidates; step 2: slots 0..8 own, 9..17 the candidate
float score_sum(uint slot) {
    float sum = 0;
    [unroll] for (uint i = 0; i < 64; ++i) sum += gc_err[slot * GC_STRIDE + i];
    return sum;
}
groupshared int gc_pick;           // the candidate chosen for step 2 (its index), or -1
groupshared uint gc_step2;         // 1 when step 2 is needed
// May candidate cv be offered to the block at b with the vector `own`?
bool offers(uint2 b, int2 own, uint packed) {
    const int2 cv = vector_of(packed), d = abs(cv - own), lo = int2(b) * 8, hi = min(lo + 8, int2(w, h));
    return packed != 0u && max(d.x, d.y) > kReach && all(lo + cv >= 0) && all(hi + cv <= int2(w, h));
}
[numthreads(8, 8, 1)]
void cand_ask(uint3 id : SV_DispatchThreadID) {
    const uint2 b = id.xy;
    if (b.x >= gw || b.y >= gh) return;
    const int2 own = t_grid.Load(int3(b, 0));
    bool offered = false;
    [branch] if (any(own != 0)) {
        [unroll] for (uint k = 0; k < kCount; ++k) offered = offered || offers(b, own, u_top.Load(k * 4));
    }
    if (offered) ask(b);
    else u_grid[b] = (half_steps != 0 ? 2 : 1) * own;
}
[numthreads(8, 8, 1)]
void cand_apply(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID, uint lane : SV_GroupIndex) {
    uint2 b;
    bool in_grid = asked(group.xy, b);
    uint2 q = b * 8 + thread.xy;
    bool inside = in_grid && q.x < w && q.y < h;
    int2 own = in_grid ? t_grid.Load(int3(b, 0)) : int2(0, 0);
    bool moving = in_grid && any(own != 0);
    int2 lo = int2(b) * 8, hi = min(lo + 8, int2(w, h));
    if (lane < kCount) {
        uint packed = u_top.Load(lane * 4);
        gc_candidates[lane] = vector_of(packed);
        gc_allowed[lane] = moving && offers(b, own, packed) ? 1u << lane : 0u;
    }
    GroupMemoryBarrierWithGroupSync();
    uint offered = 0;
    [unroll] for (uint k = 0; k < kCount; ++k) offered |= gc_allowed[k];
    // All threads read the same eight shared flags after the barrier.
    if (offered == 0) {
        if (lane == 0 && in_grid) u_grid[b] = (half_steps != 0 ? 2 : 1) * own;
        return;
    }
    float c = inside ? luma(t_cur.Load(int3(q, 0)).rgb) : 0.0;
    gc_err[lane] = inside ? abs(c - prev_at(q, float2(own))) : 0.0;
    [loop] for (uint remaining = offered; remaining != 0; remaining &= remaining - 1u) {
        uint slot = firstbitlow(remaining);
        int2 cv = gc_candidates[slot];
        gc_err[(slot + 1) * GC_STRIDE + lane] = inside ? abs(c - prev_at(q, float2(cv))) : 0.0;
    }
    GroupMemoryBarrierWithGroupSync();
    uint active = (offered << 1) | 1u;
    [branch] if (lane <= kCount && ((active >> lane) & 1u))
        gc_sum[lane] = score_sum(lane);
    GroupMemoryBarrierWithGroupSync();
    float pixels = float(max(hi.x - lo.x, 0) * max(hi.y - lo.y, 0));
    if (lane == 0) {
        int pick = -1;
        float least = 1e9;
        [loop] for (uint mask = offered; mask != 0; mask &= mask - 1u) {
            uint k1 = firstbitlow(mask);
            float e = gc_sum[k1 + 1] / max(pixels, 1.0);
            if (e < least) { least = e; pick = int(k1); }
        }
        float e_whole = gc_sum[0] / max(pixels, 1.0);
        // Reuse both centre scores. Save the chosen slot before slot 4
        // is repurposed, since slot 4 can itself be the winner.
        if (pick >= 0) gc_sum[13] = gc_sum[pick + 1];
        gc_sum[4] = gc_sum[0];
        gc_pick = pick;
        // Under kGain only a confirmation is left to find: the candidate's best place is never above its whole-pixel error.
        gc_step2 = pick >= 0 && (!(e_whole < kGain) || least - e_whole >= kGain) ? 1u : 0u;
    }
    GroupMemoryBarrierWithGroupSync();
    int picked = gc_pick;
    bool step2 = gc_step2 != 0u;
    int2 best = picked >= 0 ? gc_candidates[max(picked, 0)] : own;
    [branch] if (step2) { // the slots are read only when step 2 ran
        [unroll] for (int sj = -1; sj <= 1; ++sj) {
            [unroll] for (int si = -1; si <= 1; ++si) {
                uint s = uint((sj + 1) * 3 + (si + 1));
                float2 half_pixel = 0.5 * float2(si, sj);
                if (s == 4u) continue; // Whole-pixel scores were already measured.
                gc_err[s * GC_STRIDE + lane] = inside ? abs(c - prev_at(q, float2(own) + half_pixel)) : 0.0;
                gc_err[(9 + s) * GC_STRIDE + lane] = inside ? abs(c - prev_at(q, float2(best) + half_pixel)) : 0.0;
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    [branch] if (step2 && lane < 18 && lane != 4 && lane != 13) gc_sum[lane] = score_sum(lane);
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0 && in_grid) {
        int units = half_steps != 0 ? 2 : 1;
        int2 chosen = units * own;
        if (picked >= 0) u_top.InterlockedAdd(36, 1u); // the block had a candidate to compare
        if (step2) {
            // each vector at its best of the nine half-pixel places
            float e_own = 1e9, e_best = 1e9;
            uint winner = 4u, priority = 0u;
            [loop] for (uint s2 = 0; s2 < 9; ++s2) {
                float o = gc_sum[s2], a = gc_sum[9 + s2];
                e_own = min(e_own, o / max(pixels, 1.0));
                float e = a / max(pixels, 1.0);
                // On equal scores prefer centre, then an axis, then a corner.
                // A stripe with no detail along its length must not drift sideways.
                uint rank = s2 == 4u ? 2u : (s2 & 1u);
                if (e < e_best || (e == e_best && rank > priority)) {
                    e_best = e; winner = s2; priority = rank;
                }
            }
            if (e_own <= kRatio * e_best && e_best - e_own >= kGain) evidence(own, -3);
            if (e_best <= kRatio * e_own && e_own - e_best >= kGain) {
                // Preserve the winning offset of the existing nine tests on a fine grid.
                // A clamped edge sample must not pull the block outside the picture.
                chosen = units * best;
                int2 delta = int2(winner % 3u, winner / 3u) - 1;
                if (half_steps && all(2 * lo + chosen + delta >= 0) && all(2 * hi + chosen + delta <= 2 * int2(w, h)))
                    chosen += delta;
                u_top.InterlockedAdd(32, 1u);
                u_top.InterlockedAdd(48 + 4 * uint(picked), 1u);
                evidence(own, 1);
            }
        }
        u_grid[b] = chosen;
    }
}
)" R"(
// Where the pictures cannot tell two vectors apart (a plain surface, a pattern that nearly repeats) a block kept
// what the search had said. When that very vector was refuted almost everywhere the pictures COULD tell, it is not
// believed here either: the block takes the candidate that won the most blocks, unless its own vector explains it
// clearly better (a small object really moving that way keeps its motion). A vector cand_apply already accepted on
// the pictures is final, and a replacement the pictures cannot be asked about (its place outside the picture) is
// not taken. t_grid: the search's grid; t_chosen: cand_apply's; u_grid: the grid handed on.
groupshared int2 gs_vector;   // the block's own vector, whole pixels
groupshared int2 gs_winner;
groupshared uint gs_settle;   // 1 when this block is asked
bool refuted(int2 v) {
    if (!has_evidence(v) || asint(u_evidence[uint2(v + 256)]) < kRefutedItself) return false;
    int sum = 0;
    [unroll] for (int k = 0; k < 9; ++k) sum += asint(u_evidence[uint2(clamp(v + int2(k % 3, k / 3) - 1, -kEvidence, kEvidence) + 256)]);
    return sum >= kRefuted;
}
// Is this block asked, and against which winner?
bool settles(int2 own, int2 chosen, out int2 winner) {
    winner = 0;
    [branch] if (!(any(own != 0) && all(chosen == (half_steps != 0 ? 2 : 1) * own) && refuted(own))) return false;
    uint most = 0;
    [unroll] for (uint k = 0; k < kCount; ++k) {
        const uint packed = u_top.Load(k * 4), wins = packed != 0u ? u_top.Load(48 + k * 4) : 0u;
        if (wins >= kSettleWins && wins > most && !refuted(vector_of(packed))) { most = wins; winner = vector_of(packed); }
    }
    const int2 apart = abs(winner - own);
    return most != 0u && max(apart.x, apart.y) > kReach;
}
[numthreads(8, 8, 1)]
void cand_settle_ask(uint3 id : SV_DispatchThreadID) {
    const uint2 b = id.xy;
    if (b.x >= gw || b.y >= gh) return;
    const int2 chosen = t_chosen.Load(int3(b, 0));
    int2 winner;
    if (settles(t_grid.Load(int3(b, 0)), chosen, winner)) ask(b);
    else u_grid[b] = chosen;
}
[numthreads(8, 8, 1)]
void cand_settle(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID, uint lane : SV_GroupIndex) {
    uint2 b;
    const bool in_grid = asked(group.xy, b);
    const int units = half_steps != 0 ? 2 : 1;
    const int2 chosen = in_grid ? t_chosen.Load(int3(b, 0)) : int2(0, 0);
    if (lane == 0) {
        gs_settle = 0;
        gs_vector = in_grid ? t_grid.Load(int3(b, 0)) : int2(0, 0);
        gs_winner = 0;
        int2 winner = 0;
        [branch] if (in_grid) { if (settles(gs_vector, chosen, winner)) gs_settle = 1; }
        gs_winner = winner;
    }
    GroupMemoryBarrierWithGroupSync();
    if (gs_settle == 0) {
        if (lane == 0 && in_grid) u_grid[b] = chosen;
        return;
    }
    // Compared on the pixels whose other place, moved by the winner, is inside the picture.
    const int2 lo = int2(b) * 8, hi = min(lo + 8, int2(w, h));
    const int2 from = max(lo, -gs_winner), to = min(hi, int2(w, h) - gs_winner);
    const int2 q = lo + int2(thread.xy);
    const bool counts = all(q >= from) && all(q < to);
    const float c = counts ? luma(t_cur.Load(int3(q, 0)).rgb) : 0.0;
    [unroll] for (int sj = -1; sj <= 1; ++sj) {
        [unroll] for (int si = -1; si <= 1; ++si) {
            const uint s = uint((sj + 1) * 3 + (si + 1));
            const float2 half_pixel = 0.5 * float2(si, sj);
            gc_err[s * GC_STRIDE + lane] = counts ? abs(c - prev_at(uint2(q), float2(gs_vector) + half_pixel)) : 0.0;
            gc_err[(9 + s) * GC_STRIDE + lane] = counts ? abs(c - prev_at(uint2(q), float2(gs_winner) + half_pixel)) : 0.0;
        }
    }
    GroupMemoryBarrierWithGroupSync();
    [branch] if (lane < 18) gc_sum[lane] = score_sum(lane);
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0) {
        const float pixels = float(max(to.x - from.x, 0) * max(to.y - from.y, 0));
        float e_own = 1e9, e_best = 1e9;
        uint winner = 4u, priority = 0u;
        [loop] for (uint s2 = 0; s2 < 9; ++s2) {
            e_own = min(e_own, gc_sum[s2] / max(pixels, 1.0));
            const float e = gc_sum[9 + s2] / max(pixels, 1.0);
            const uint rank = s2 == 4u ? 2u : (s2 & 1u);
            if (e < e_best || (e == e_best && rank > priority)) { e_best = e; winner = s2; priority = rank; }
        }
        int2 settled = chosen;
        const float whole = float(max(hi.x - lo.x, 0) * max(hi.y - lo.y, 0));
        // At least half the block must be comparable.
        if (2.0 * pixels >= whole && !(e_own <= kRatio * e_best && e_best - e_own >= kGain)) {
            settled = units * gs_winner;
            const int2 delta = int2(winner % 3u, winner / 3u) - 1;
            if (half_steps != 0 && all(2 * lo + settled + delta >= 0) && all(2 * hi + settled + delta <= 2 * int2(w, h)))
                settled += delta;
            u_top.InterlockedAdd(44, 1u);
        }
        u_grid[b] = settled;
    }
}
)";
}
