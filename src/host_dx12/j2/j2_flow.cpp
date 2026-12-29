#include "host_dx12/j2/j2_flow.hpp"
#include "core/stall_watch.hpp"
#include "host_dx12/background/efficiency.hpp"

#include "core/fold_shading.hpp"
#include "core/motion_arbiter_gpu.hpp"

#include "host_dx12/j2/compute_flow.hpp"
#include "host_dx12/j2/pair_light_log.hpp"
#include "host_dx12/nvof/flow_expand.hpp"
#include "host_dx12/nvof/nvof_flow.hpp"
#include "host_dx12/settings.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/motion_origin.hpp"

#include <windows.h>
#include <wrl/client.h>
#include <d3dcompiler.h>
#include "core/shader_cache.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

using Microsoft::WRL::ComPtr;

namespace na::j2::flow {
namespace {

// Room for a graphics card that runs several frames behind the game (Frame Generation on a card at its
// limit, the tester's WWII runs of 2026-12-10: with three images and two outputs the engine had "no pair, the
// previous motion result is still in use" every few frames, and the AMD search filled in between).
constexpr uint32_t kInputs = 5;  // encoded images: current, previous, and those still read by frames in flight
constexpr uint32_t kGrids = 6;   // engine outputs: one written, the others read by frames in flight
constexpr uint32_t kSlots = 8;   // >= J2's ring (6): descriptor blocks and read-back slots
constexpr uint32_t kPre = 8;     // pre-list allocators
constexpr uint32_t kSets = 3;    // working sets: DLAA's whole picture, Quality's and Performance's small pictures
constexpr uint32_t kCounters = 14; // per slot: accepted, invalid, small, cost, offscreen, image, flicker, repeat changes, cost_sum, cost_n, then pair_light's four (an even count: the clock's two values follow in the read-back)
constexpr uint32_t kCostMax = 160;     // engine cost above this rejects the block (tuning target, reported as mean_cost)
// Residuals below 1 px are not trusted. Anno run (d927268, 3440x1440, engine at half
// size): ~70% of the picture carried an accepted residual, i.e. sub-pixel disagreement
// between the engine and camera+jitter on still scenery, not objects. The half-size
// engine cannot resolve the DLAA jitter shift (<= 1 px between frames); moving ships
// and people move several pixels per frame.
// fda517d Anno run: with the 1 px snap AND the temporal test, 88-99 % of the picture was
// "small" and 0.00 % accepted: at ~100 fps most real movement in Anno is under 1 px per frame.
// The temporal direction test now carries the flicker rejection, so the snap drops to 0.5 px
// (above the engine's ~0.5 px flat-area fill, which the texture gate also removes).
constexpr float kSnapPx = 0.5f;
// Image thresholds share the compute-flow tuning below. A match must improve on
// camera-only reprojection, including on thin, jittered edges (bfed885).
// Temporal agreement. Anno capture j2-20261031-182516 (1a43e50, still camera, 30 frames): 0.5-7.7 %
// of the picture carried 1-4 px residuals spread over the whole screen, flipping direction
// between consecutive frames (agreement -0.97..-1.00) in step with the DLAA jitter: the
// half-size engine misreads the sub-pixel jitter shift of thin edges (posts, rigging) as
// block motion, and texture, cost and image checks all pass. A residual is only trusted once
// the same object point has carried an agreeing residual (same direction, within kAgreePx or
// half its size) for kAgreeMin consecutive pairs; the history is looked up at the pixel the
// flow says the point came from. Jitter flicker reverses every frame and never qualifies.
// Middle ground:
// the capture showed the flicker's direction agreement at -0.97..-1.00, so DIRECTION is the
// discriminating test. Slow movers (1-3 px/frame) carry the same +-1-2 px misread on top of
// their true motion, so a tight magnitude match rejected them. Now: one previous agreeing pair
// (accepted from the second pair on), direction within 60 degrees, magnitude loosely bounded.
constexpr uint32_t kAgreeMin = 1; // NVOFA needs a previous agreeing pair at every strength.
// Jitter-stabilised input. J1 renders frame t with its raster
// sample at pixel centre - j_t in the unjittered projection, so the scene point that belongs
// at unjittered position q is found at texel q + j_t. The encode samples there: both images
// of a pair are then in the SAME (unjittered) frame, the engine never sees the shake, and
// its flow F0 is already jitter-free: residual = F0 - V_cam, with NO (j_prev - j_cur) term
// (DeriveResidual is given jitter_prev = jitter_cur). The image check, the expansion and the
// history lookup all work on the stabilised images and F0, so they share that convention.
// The cost is one bilinear half-texel resample, which the half-size encode did anyway.
// Temporal hints (idea A): NVOFA may seed a job from its previous output. That is only a
// valid seed when the previous job was the preceding pair of the same chain, so hints are
// on exactly then and off after a cut, gap, resize, restart, switch-on or abandoned job
// (an abandoned job still runs, on a stale image: its output must never seed the next).

// ------------------------------------------------------------------ shaders
const char kShader[] = R"(
Texture2D<float4> t_color : register(t0);
Texture2D<float2> t_raw   : register(t1);
Texture2D<float2> t_res   : register(t2);
Texture2D<float>  t_valid : register(t3);
Texture2D<uint>   t_cost  : register(t4);
Texture2D<float4> t_cur   : register(t5);
Texture2D<float4> t_prev  : register(t6);
Texture2D<float4> t_hist  : register(t7); // previous pair: xy residual candidate, z agreeing pairs so far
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
    uint have_hist, agree_min, pad1, pad2;
    float agree_px, agree_cos, jitter_x, jitter_y;
    float2 history_offset;
};
float3 srgb_encode(float3 v) { v = saturate(v); return v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1.0 / 2.4) - 0.055; }
// One fixed transform for every image (both images of a pair are encoded alike), sampled
// at the frame's jitter offset so the encoded image is in the unjittered frame: texel
// (id + 0.5) covers full-size position q = (id + 0.5) * w / ew, found at texel q + jitter.
[numthreads(8, 8, 1)]
void encode(uint3 id : SV_DispatchThreadID) {
    if (id.x >= ew || id.y >= eh) return;
    // Respect the folded extent on odd sizes. For the optional small input
    // use the same retained pixel as the colour and depth planes.
    const uint fx = max(pad2 & 255u, 1u), fy = max((pad2 >> 8) & 255u, 1u);
    float2 q = (float2(id.xy) + 0.5) * float2(w / fx, h / fy) / float2(ew, eh);
    if (fx > 1 || fy > 1)
        q = (q - 0.5) * float2(fx, fy) + float2((pad2 >> 16) & 255u, (pad2 >> 24) & 255u) + 0.5;
    float2 uv = (q + float2(jitter_x, jitter_y)) / float2(w, h);
    float3 c = t_color.SampleLevel(s_lin, uv, 0).rgb;
    // pad1 carries the block the picture was shaded in (x | y << 8). A block-shaded picture is
    // averaged over one block, as compute_flow's encode does: its grid stays on the screen while
    // the sample moves, and the engine must not take that grid for a thing standing still.
    float2 half_block = (float2(pad1 & 255u, (pad1 >> 8) & 255u) - 1.0) * 0.5 / float2(w, h);
    if (half_block.x > 0 || half_block.y > 0)
        c = 0.25 * (t_color.SampleLevel(s_lin, uv + half_block * float2(-1, -1), 0).rgb + t_color.SampleLevel(s_lin, uv + half_block * float2(1, -1), 0).rgb +
                    t_color.SampleLevel(s_lin, uv + half_block * float2(-1, 1), 0).rgb + t_color.SampleLevel(s_lin, uv + half_block * float2(1, 1), 0).rgb);
    if (any(isnan(c)) || any(isinf(c))) c = float3(0, 0, 0);
    if (mode == 1) { c = max(c, 0.0); c = srgb_encode(c / (1.0 + c)); }
    else c = saturate(c);
    u_enc[id.xy] = float4(c, 1.0); // UAV format B8G8R8A8_UNORM: the view swizzles
}
float luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }
// Mean luma difference over 3x3 encoded texels between the current image at p
// and the previous image at p + v (v = p_previous - p_current, full-size pixels).
// `light`: by how much this pair's whole picture became lighter (pair_light).
float image_error(float2 p, float2 v, float light) {
    float step_x = float(w) / float(ew), step_y = float(h) / float(eh);
    float e = 0;
    [unroll] for (int j = -1; j <= 1; ++j) {
        [unroll] for (int i = -1; i <= 1; ++i) {
            float2 o = float2(i * step_x, j * step_y);
            float2 uc = (p + o) / float2(w, h);
            float2 up = (p + o + v) / float2(w, h);
            e += abs(luma(t_cur.SampleLevel(s_lin, uc, 0).rgb) - light - luma(t_prev.SampleLevel(s_lin, up, 0).rgb));
        }
    }
    return e / 9.0;
}
// Local contrast of the current image around p (same 3x3 encoded texels).
float texture_at(float2 p) {
    float step_x = float(w) / float(ew), step_y = float(h) / float(eh);
    float lo = 1e9, hi = -1e9;
    [unroll] for (int j = -1; j <= 1; ++j) {
        [unroll] for (int i = -1; i <= 1; ++i) {
            float l = luma(t_cur.SampleLevel(s_lin, (p + float2(i * step_x, j * step_y)) / float2(w, h), 0).rgb);
            lo = min(lo, l); hi = max(hi, l);
        }
    }
    return hi - lo;
}
#define PAIR_WORDS 40u // u_cnt: the words after the ten counters (kCounters)
#define PAIR_STEP (1.0 / 255.0) // the engine's pictures have 8 bits
#define PAIR_DETAIL 2.4 // noise steps a detail needs; from made-up pictures, 8 bits, half size (2026-12-28)
)"
#include "pair_light_shader.inc"
R"(
groupshared uint gs[10];
[numthreads(8, 8, 1)]
void accept(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    if (gi < 10) gs[gi] = 0;
    GroupMemoryBarrierWithGroupSync();
    if (id.x < w && id.y < h) {
        const float light = asfloat(u_cnt.Load(cnt_off + PAIR_WORDS)), detail = asfloat(u_cnt.Load(cnt_off + PAIR_WORDS + 4u));
        uint why = 0; // 0 accepted, 1 invalid, 2 small, 3 cost, 4 offscreen, 5 image (or flat), 6 flicker (no agreement yet)
        float streak = 0;
        uint cost = 0;
        bool costed = false;
        bool strong_match = false;
        bool once = false; // a strong match of this pair, repeated or not
        bool plain = false; // no detail here that a match could hold on to
        bool fits = false; // refused as proof against the camera, but the pictures have nothing against it either
        float v = t_valid[id.xy];
        float2 r = t_res[id.xy];
        float2 raw = t_raw[id.xy];
        if (!(v > 0.0 && v <= 1.0) || any(isnan(r)) || any(isnan(raw)) || any(isinf(r)) || any(isinf(raw))) why = 1;
        else if (length(r) < snap_px) why = 2;
        // The grid and encoded pictures are unjittered. Depth, results and history
        // are indexed by the actual pixel on each respective frame.
        float2 p = float2(id.xy) + 0.5 - float2(jitter_x, jitter_y);
        if (why == 0 && has_cost != 0) {
            uint2 b = min(uint2(max(p, 0.0)) / block, uint2(gw - 1, gh - 1));
            cost = t_cost[b];
            costed = true;
            if (cost > cost_max) why = 3;
        }
        if (why == 0) {
            float2 q = p + raw;
            if (q.x < 0.0 || q.y < 0.0 || q.x > float(w) || q.y > float(h)) why = 4;
            else {
                const float contrast = texture_at(p);
                plain = contrast < texture_min;
                const bool flat = contrast < (have_hist != 0 ? detail : texture_min); // flow_shaders.hpp accept: above this pair's own noise
                float e_flow = image_error(p, raw, light);
                float e_cam = image_error(p, raw - r, light);
                fits = e_flow <= max(0.02, 0.25 * contrast) && e_flow <= e_cam + 0.25 * texture_min;
                // Camera wins an ambiguous match. The old absolute .02 allowance
                // admitted nonzero motion even when camera-only was exact (WWII
                // still timber). Requiring actual improvement preserves real slow
                // motion without imposing a larger displacement cutoff. At the
                // loosest ratio (1), equal matches still cannot invent movement.
                if (!(e_flow <= image_abs && e_flow < e_cam && e_flow <= image_ratio * e_cam)) why = 5;
                // VARIANT: flow/flat-contradiction
                // The same rule as flow_shaders.hpp accept: a flat spot cannot confirm a small residual, but
                // it can refute a camera vector that lands on a clearly different picture.
                else if (flat && !(e_cam > 2.0 * texture_min && e_flow <= 0.25 * e_cam)) why = 5;
                // An individual match without temporal agreement can support another
                // measurement on this surface. It cannot directly supply motion.
                // It votes for a whole surface, so it needs the fixed limit, as the camera's places do (flow_shaders.hpp accept).
                else once = strong_match = !plain && e_cam > texture_min && e_flow <= 0.25 * e_cam;
            }
        }
        // VARIANT: surface/whose-motion, the same question as flow_shaders.hpp accept: how well does the camera's motion
        // fit here against standing still (against four places beside it, where the camera itself stands still)?
        float says = 0, by = 0;
        [branch] if ((why == 2 || ((why == 5 || why == 0) && plain)) && (id.x & 3u) == 0u && (id.y & 3u) == 0u) {
            const float2 there = p + raw - r;
            if (all(there >= 0.0) && there.x <= float(w) && there.y <= float(h)) {
                const float2 c = raw - r, beside = 2.0 * float2(w, h) / float2(ew, eh);
                const float e_cam = image_error(p, c, light);
                float e_still;
                [branch] if (length(c) >= 1.0) e_still = image_error(p, float2(0, 0), light);
                else e_still = min(min(image_error(p, c + float2(beside.x, 0), light), image_error(p, c - float2(beside.x, 0), light)),
                                   min(image_error(p, c + float2(0, beside.y), light), image_error(p, c - float2(0, beside.y), light)));
                const bool confirmed = texture_at(p) >= texture_min && e_cam <= image_abs && e_still > texture_min && 2.0 * e_cam < e_still;
                says = confirmed ? -1.0 : -0.5;
                by = clamp(e_still - e_cam, -0.25, 0.25);
            }
        }
        if (why == 0) {
            // Temporal agreement: the previous pair's candidate where this point came from.
            if (have_hist != 0) {
                float2 from = float2(id.xy) + 0.5 + raw + history_offset;
                float4 hp = t_hist.Load(int3(clamp(int2(floor(from)), int2(0, 0), int2(int(w) - 1, int(h) - 1)), 0));
                float2 hr = hp.xy;
                float lr = length(r), lh = length(hr);
                bool agree = all(isfinite(hr)) && lh >= snap_px && dot(r, hr) > agree_cos * lr * lh &&
                             length(r - hr) <= max(agree_px, lr);
                streak = agree ? hp.z + 1.0 : 0.0;
            }
            if (streak < float(agree_min)) why = 6;
        }
        // VARIANT: flow/own-motion-repeats (flow_shaders.hpp accept): believed after two agreeing pairs here, or after one
        // at two of sixteen places around it.
        [branch] if (have_hist != 0 && ((why == 0 && streak < 2.0) || why == 6)) {
            const int2 origin = int2(floor(float2(id.xy) + 0.5 + raw + history_offset));
            uint around = 0;
            [unroll] for (int ring = 4; ring <= 8; ring += 4) [unroll] for (int oy = -1; oy <= 1; ++oy) [unroll] for (int ox = -1; ox <= 1; ++ox) {
                if (ox == 0 && oy == 0) continue;
                const float4 other = t_hist[origin + ring * int2(ox, oy)];
                if (other.z >= 1.0 && length(other.xy - r) <= 0.5) ++around;
            }
            if (why == 0) { if (around < 2) { why = 6; strong_match = false; } }
            else if (around >= 2) { why = 0; streak = 0; }
        }
        // Z and W as in flow_shaders.hpp accept: 1 a strong match, 0.5 one that has not repeated yet, -1 the camera
        // confirmed, -0.5 a plain part with, in Z, how much better the camera fits there than standing still; 0.375, 0.25 and
        // -0.25 a refused match that fits all the same; within 1/64 of 0 a sixteenth of that Z, for a plain part whose own
        // measurement counts here.
        if (why == 5 && fits) says = !plain ? 0.375 : says == -0.5 ? -0.25 : says == 0 ? 0.25 : says;
        // 0.125 (-0.125 where the plain part also speaks for the camera): this engine itself saw the place move with the
        // camera. It carries motion from where it sees detail into the plain parts beside it, so that is an answer too.
        if (why == 2) says = says == 0 ? 0.125 : says == -0.5 ? -0.125 : says;
        u_hist[id.xy] = why == 0 || why == 6 ? float4(r, streak, strong_match ? 1.0 : once ? 0.5 : !plain || says == 0 ? 0.0 : abs(by) < 0.00001 ? 0.000001 : by / 16.0) : float4(0, 0, by, says);
        u_mask[id.xy] = why == 0 ? 1.0 : 0.0;
        InterlockedAdd(gs[why], 1u);
        if (costed) { InterlockedAdd(gs[8], cost); InterlockedAdd(gs[9], 1u); }
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi < 10 && gs[gi] != 0) u_cnt.InterlockedAdd(cnt_off + gi * 4, gs[gi]);
}
)";

struct Constants {
    uint32_t w, h, ew, eh;
    uint32_t mode, block, has_cost, cost_max;
    uint32_t cnt_off, gw, gh; float image_ratio;
    float snap_px, image_margin, image_abs, texture_min;
    uint32_t have_hist, agree_min, pad1, pad2;
    float agree_px, agree_cos, jitter_x, jitter_y; // current raster offset in render pixels
    float history_offset[2];
};
constexpr UINT kConstantWords = static_cast<UINT>(sizeof(Constants) / 4);
constexpr uint32_t kUav = 8;    // first UAV descriptor in a table (SRVs t0..t7 before it)
constexpr uint32_t kTable = 12; // descriptors per table

// ------------------------------------------------------------------ engine
class NvofEngine final : public Engine {
public:
    bool Available(ID3D12Device* device, char* error, size_t cap) override
    {
        na::nvof::Caps caps;
        const bool ok = na::nvof::QueryCaps(device, &caps, error, cap) && caps.available;
        never_ = !ok && caps.never;
        return ok;
    }
    bool Never() const override { return never_; }
    bool Init(ID3D12Device* device, uint32_t w, uint32_t h, uint32_t grid, uint32_t perf, bool cost) override
    {
        return f_.Init(device, w, h, grid, perf, cost);
    }
    bool CostEnabled() const override { return f_.CostEnabled(); }
    uint32_t OutWidth() const override { return f_.OutWidth(); }
    uint32_t OutHeight() const override { return f_.OutHeight(); }
    bool RegisterInput(ID3D12Resource* r, ID3D12Fence* f, uint64_t wv, uint64_t sv, void** out) override
    {
        return f_.RegisterInput(r, f, wv, sv, out);
    }
    bool RegisterOutput(ID3D12Resource* r, ID3D12Fence* f, uint64_t wv, uint64_t sv, void** out) override
    {
        return f_.RegisterOutput(r, f, wv, sv, out);
    }
    bool RegisterCost(ID3D12Resource* r, ID3D12Fence* f, uint64_t wv, uint64_t sv, void** out) override
    {
        return f_.RegisterCost(r, f, wv, sv, out);
    }
    bool Unregister(void* hb) override { return f_.Unregister(hb); }
    uint32_t Outstanding() const override { return f_.OutstandingRegistrations(); }
    bool Execute(void* cur, void* prev, void* grid, void* cost, ID3D12Fence* wf, uint64_t wv, ID3D12Fence* sf, uint64_t sv, bool hints) override
    {
        return f_.Execute(cur, prev, grid, wf, wv, sf, sv, !hints, cost);
    }
    bool Shutdown() override { return f_.Shutdown(); }
    const char* LastError() const override { return f_.LastError(); }

private:
    na::nvof::Flow f_;
    bool never_ = false; // the last Available() said no for a reason that holds at every start on this PC
};

// ------------------------------------------------------------------ state
struct Image {
    ComPtr<ID3D12Resource> tex; // BGRA8, kCommon at rest
    void* handle = nullptr;
    uint64_t last_of = 0;       // engine job that last read it
    uint64_t last_j2 = 0;       // J2 list that last read it
    bool committed = false;     // holds a submitted frame's image
    uint64_t frame = 0;
    uint32_t generation = 0;
    float jitter[2] = {0, 0};
};
struct Grid {
    ComPtr<ID3D12Resource> tex, cost; // R16G16_SINT / R8_UINT, kCommon at rest
    void* handle = nullptr;
    void* cost_handle = nullptr;
    uint64_t last_of = 0, last_j2 = 0;
};
struct Pre {
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    uint64_t ready = 0; // ready value signalled behind its last submission
};
// An engine job: its input fence value (the pre list finished) and its own value.
// The watchdog's clock starts only once the input is ready on the GPU, so a busy
// game queue (loading, a long frame) never counts against the engine.
struct Outstanding {
    uint64_t value = 0, ready = 0;
    ULONGLONG started = 0; // 0 until `ready` was observed complete
};

// One working set: the engine session and everything sized for one picture (DLAA's whole picture, or a
// level's small picture). A ticket names its set; a set is released only once every use of it retired.
struct Set {
    Engine* engine = nullptr;        // its engine session (made at build)
    uint32_t epoch = 0;
    bool built = false;
    bool building = false;           // being made beside the game (its lock is not held): nobody else touches it
    uint32_t w = 0, h = 0, ew = 0, eh = 0, grid_n = 4, perf = 5, ds = 2; // w, h: the measured picture (a level's small one when folded)
    uint32_t cw = 0, ch = 0;         // the whole picture copied in (w, h unless folded)
    Fold fold;                       // the level this set measures (none: the whole picture)
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    bool cost = false;
    ComPtr<ID3D12Resource> color_copy;                          // COPY_DEST at rest
    // Fusion only (a whole-picture set; a level's set hands its grid to the search and has none of these).
    ComPtr<ID3D12Resource> raw, expand_valid, residual, valid, mask, rechecked; // NON_PIXEL_SHADER_RESOURCE at rest
    ComPtr<ID3D12Resource> hist[2];  // RGBA16F temporal history (ping-pong per consumed pair), NPSR at rest
    uint32_t hist_read = 0;          // index read by the next fusion; the other one is written
    uint64_t hist_frame = 0;         // frame of the last consumed pair's current image (0: no history)
    uint32_t hist_generation = 0;
    Image img[kInputs];
    Grid grids[kGrids];
    uint32_t next_grid = 0;
    int last_committed = -1;
    // Temporal hints: frame/generation of the current image of the last engine job that was
    // committed (0: none). The next pair may use hints only when its previous image is it.
    uint64_t hint_frame = 0;
    uint32_t hint_generation = 0;
    // Registration: the engine takes each image in on its own queue and signals `reg` when it has.
    // Until then the game's queue must not touch the image, and the set must not be released.
    ComPtr<ID3D12Fence> reg;
    uint64_t reg_next = 1, reg_value = 0;
    ULONGLONG reg_started = 0;
    // Tickets handed out by Prepare and not yet Committed or Abandoned. Between Submit and Committed
    // the list that reads the set is already recorded, perhaps not yet run, and no fence value says so
    // yet: the set is in use for as long as a ticket is open.
    uint32_t open_tickets = 0;
    uint64_t used = 0;               // order of its last ticket (the least recently used idle set makes room)
};

struct State {
    std::mutex m;
    std::atomic<bool> held{false}; // the Referee's engine choice holds NVIDIA's engine back (SetHeld)
    std::atomic<bool> enabled{false}, allow_split{true}; // split on: Anno always has a later list reading the scene in the same batch
    Engine* engine = nullptr;
    NvofEngine nvof;
    bool latched = false, available_known = false, available = false;
    bool cannot = false; // latched for a reason that holds at every start on this PC (Stats::cannot)
    char reason[160] = "Off.";
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> ready, done; // ready: pre lists finished; done: engine finished
    uint64_t ready_next = 1, done_next = 1;
    ComPtr<ID3D12Fence> j2_fence;
    // Programs.
    bool programs = false;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso_encode, pso_light, pso_accept;
    ComPtr<ID3D12DescriptorHeap> heap;
    UINT stride = 0;
    ComPtr<ID3D12Resource> dummy_uint; // R8_UINT 1x1 (no cost)
    ComPtr<ID3D12Resource> dummy_rg, dummy_r, dummy_hist, dummy_enc; // 1x1 placeholders for a table's unused views
    na::nvof::FlowExpand expand;
    na::motion::gpu::Arbiter derive; // its own descriptor heap: never shares J2's arbiter slots
    ComPtr<ID3D12Resource> counters, zero, readback; // raw UAV buffer, zero source, read-back (mapped)
    uint8_t* readback_ptr = nullptr;
    ComPtr<ID3D12QueryHeap> timestamps;
    double ts_freq = 0;
    uint64_t slot_j2[kSlots] = {};   // J2 fence value whose completion makes the slot's read-back valid
    bool slot_has_ts[kSlots] = {};
    struct RepeatTrace { uint64_t previous=0, frame=0; uint32_t generation=0; bool recorded=false; };
    RepeatTrace repeat[kSlots]{};
    bool slot_counts[kSlots] = {};   // the slot's read-back holds fusion counters (not on a TakeGrid-only pair)
    // Size-dependent working sets: one for DLAA's whole
    // picture and one for each level's small picture, each with its own engine session, so a change of mode
    // finds its set ready instead of tearing one down and making it again on the game's frames.
    Set sets[kSets];
    NvofEngine nvof_more[kSets - 1]; // the other sets' engine sessions (NVIDIA's engine, one session each)
    Engine* test_more[kSets - 1] = {}; // a test's engine sessions for the other sets
    uint32_t live = 0;               // the set the last ticket came from (its numbers are the ones shown)
    uint32_t epoch_next = 1;         // every set made gets an epoch no other set had
    uint64_t use_next = 1;
    Pre pre[kPre];
    uint32_t pre_next = 0;
    // Watchdog.
    Outstanding jobs[16];
    bool watchdog_started = false;
    std::atomic<uint32_t> watchdog_ms{1000};
    Stats stats;
};
State& g = *new State; // never destroyed (process exit order)

void set_reason(const char* r) { std::snprintf(g.reason, sizeof g.reason, "%s", r); }
void latch(const char* r, bool cannot = false)
{
    set_reason(r);
    g.latched = true;
    g.cannot = cannot;
}
// VARIANT: flow/one-engine-no-cycling
// The tester 2026-12-10: "2 engines were never meant to run together or in tandem. if NVIDIA can't run it falls
// back to AMD and stays there. No cycling". Once the engine has measured a pair, a frame it cannot measure
// because its own earlier work is still in use on the card ends its part in this run: every caller then
// gets no ticket, measures with the AMD search (on the folded picture at a level), and the log says so once.
void stand_down(const char* what)
{
    char b[160];
    std::snprintf(b, sizeof b, "NVIDIA's optical flow could not keep up with the game (%s): AMD's optical flow measures for the rest of this run.", what);
    latch(b);
    g.stats.active = 0;
    ++g.stats.stood_down;
    na::eventlog::Emit("flow_engine", "verdict=amd_from_here_on why=\"%s\" nvidia_pairs=%llu skipped_busy=%llu", b,
                       static_cast<unsigned long long>(g.stats.pairs), static_cast<unsigned long long>(g.stats.skipped_busy));
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b, UINT sub = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
{
    D3D12_RESOURCE_BARRIER x{};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition.pResource = r;
    x.Transition.Subresource = sub;
    x.Transition.StateBefore = a;
    x.Transition.StateAfter = b;
    return x;
}
D3D12_RESOURCE_BARRIER uav(ID3D12Resource* r)
{
    D3D12_RESOURCE_BARRIER x{};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    x.UAV.pResource = r;
    return x;
}
constexpr D3D12_RESOURCE_STATES NPSR = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr D3D12_RESOURCE_STATES UAVS = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
constexpr D3D12_RESOURCE_STATES kCommon = D3D12_RESOURCE_STATE_COMMON;

bool texture(uint32_t w, uint32_t h, DXGI_FORMAT f, bool uav_flag, D3D12_RESOURCE_STATES st, ComPtr<ID3D12Resource>& out)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = f;
    d.SampleDesc.Count = 1;
    d.Flags = uav_flag ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    out.Reset();
    const na::stall::Step making("DX12: making DLAA's working pictures");
    return SUCCEEDED(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&out)));
}
bool buffer(uint64_t bytes, D3D12_HEAP_TYPE type, bool uav_flag, D3D12_RESOURCE_STATES st, ComPtr<ID3D12Resource>& out)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = type;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = uav_flag ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    out.Reset();
    const na::stall::Step making("DX12: making DLAA's working pictures");
    return SUCCEEDED(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&out)));
}
bool typed_uav_store(DXGI_FORMAT f)
{
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{f};
    return SUCCEEDED(g.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, static_cast<UINT>(sizeof fs))) &&
           (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;
}
bool is_float(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT: case DXGI_FORMAT_R9G9B9E5_SHAREDEXP: case DXGI_FORMAT_R16G16_FLOAT:
        return true;
    default:
        return false;
    }
}

void table_defaults(uint32_t slot, uint32_t table);

bool build_programs()
{
    if (g.programs) return true;
    ComPtr<ID3DBlob> cs_encode, cs_light, cs_accept, err;
    if (FAILED(::na::shader_cache::Compile(kShader, sizeof kShader - 1, "j2_flow", nullptr, nullptr, "encode", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs_encode, &err)) ||
        FAILED(::na::shader_cache::Compile(kShader, sizeof kShader - 1, "j2_flow", nullptr, nullptr, "pair_light", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs_light, &err)) ||
        FAILED(::na::shader_cache::Compile(kShader, sizeof kShader - 1, "j2_flow", nullptr, nullptr, "accept", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs_accept, &err))) {
        if (err) std::snprintf(g.reason, sizeof g.reason, "j2_flow shader: %.140s", static_cast<const char*>(err->GetBufferPointer()));
        return false;
    }
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 8;
    ranges[0].OffsetInDescriptorsFromTableStart = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 4;
    ranges[1].OffsetInDescriptorsFromTableStart = 8;
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable.NumDescriptorRanges = 2;
    params[0].DescriptorTable.pDescriptorRanges = ranges;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants.Num32BitValues = kConstantWords;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_STATIC_SAMPLER_DESC smp{};
    smp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    smp.MaxLOD = D3D12_FLOAT32_MAX;
    smp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rd{};
    rd.NumParameters = 2;
    rd.pParameters = params;
    rd.NumStaticSamplers = 1;
    rd.pStaticSamplers = &smp;
    ComPtr<ID3DBlob> blob;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) ||
        FAILED(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g.root))))
        return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g.root.Get();
    pd.CS = {cs_encode->GetBufferPointer(), cs_encode->GetBufferSize()};
    if (FAILED(g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g.pso_encode)))) return false;
    pd.CS = {cs_light->GetBufferPointer(), cs_light->GetBufferSize()};
    if (FAILED(g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g.pso_light)))) return false;
    pd.CS = {cs_accept->GetBufferPointer(), cs_accept->GetBufferSize()};
    if (FAILED(g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g.pso_accept)))) return false;
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kSlots * 2 * kTable; // per slot: encode table, accept table
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.heap)))) return false;
    g.stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (!texture(1, 1, DXGI_FORMAT_R8_UINT, false, NPSR, g.dummy_uint) ||
        !texture(1, 1, DXGI_FORMAT_R32G32_FLOAT, false, NPSR, g.dummy_rg) ||
        !texture(1, 1, DXGI_FORMAT_R32_FLOAT, true, NPSR, g.dummy_r) ||
        !texture(1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, true, NPSR, g.dummy_hist) ||
        !texture(1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, true, kCommon, g.dummy_enc))
        return false;
    if (!g.expand.Init(g.device.Get(), kSlots) || !g.derive.Init(g.device.Get(), kSlots, na::motion::gpu::Arbiter::Passes::DeriveResidual)) return false;
    if (!buffer(kSlots * kCounters * 4, D3D12_HEAP_TYPE_DEFAULT, true, UAVS, g.counters) ||
        !buffer(kCounters * 4, D3D12_HEAP_TYPE_DEFAULT, false, kCommon, g.zero) ||
        !buffer(kSlots * (kCounters * 4 + 16), D3D12_HEAP_TYPE_READBACK, false, D3D12_RESOURCE_STATE_COPY_DEST, g.readback))
        return false;
    void* p = nullptr;
    D3D12_RANGE all{0, kSlots * (kCounters * 4 + 16)};
    if (FAILED(g.readback->Map(0, &all, &p))) return false;
    g.readback_ptr = static_cast<uint8_t*>(p);
    D3D12_QUERY_HEAP_DESC qd{};
    qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qd.Count = kSlots * 2;
    if (FAILED(g.device->CreateQueryHeap(&qd, IID_PPV_ARGS(&g.timestamps)))) g.timestamps.Reset(); // timing is optional
    UINT64 freq = 0;
    if (g.queue && SUCCEEDED(g.queue->GetTimestampFrequency(&freq)) && freq) g.ts_freq = static_cast<double>(freq);
    const D3D12_COMMAND_LIST_TYPE type = g.queue->GetDesc().Type;
    for (auto& p2 : g.pre) {
        if (FAILED(g.device->CreateCommandAllocator(type, IID_PPV_ARGS(&p2.alloc))) ||
            FAILED(g.device->CreateCommandList(0, type, p2.alloc.Get(), nullptr, IID_PPV_ARGS(&p2.list))))
            return false;
        p2.list->Close();
    }
    // Both tables keep the same placeholder views for this heap's lifetime.
    // All live entries (including missing costs) are overwritten before use.
    for (uint32_t slot = 0; slot < kSlots; ++slot) {
        table_defaults(slot, 0);
        table_defaults(slot, 1);
    }
    g.programs = true;
    return true;
}

D3D12_CPU_DESCRIPTOR_HANDLE cpu_desc(uint32_t slot, uint32_t table, uint32_t i)
{
    D3D12_CPU_DESCRIPTOR_HANDLE hnd = g.heap->GetCPUDescriptorHandleForHeapStart();
    hnd.ptr += static_cast<SIZE_T>((slot * 2 + table) * kTable + i) * g.stride;
    return hnd;
}
D3D12_GPU_DESCRIPTOR_HANDLE gpu_table(uint32_t slot, uint32_t table)
{
    D3D12_GPU_DESCRIPTOR_HANDLE hnd = g.heap->GetGPUDescriptorHandleForHeapStart();
    hnd.ptr += static_cast<UINT64>((slot * 2 + table) * kTable) * g.stride;
    return hnd;
}
void srv(uint32_t slot, uint32_t table, uint32_t i, ID3D12Resource* r, DXGI_FORMAT f)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = f;
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Texture2D.MipLevels = 1;
    g.device->CreateShaderResourceView(r, &d, cpu_desc(slot, table, i));
}
void uav_tex(uint32_t slot, uint32_t table, uint32_t i, ID3D12Resource* r, DXGI_FORMAT f)
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    d.Format = f;
    d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g.device->CreateUnorderedAccessView(r, nullptr, &d, cpu_desc(slot, table, i));
}
void uav_raw(uint32_t slot, uint32_t table, uint32_t i)
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    d.Format = DXGI_FORMAT_R32_TYPELESS;
    d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    d.Buffer.NumElements = kSlots * kCounters;
    d.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    g.device->CreateUnorderedAccessView(g.counters.Get(), nullptr, &d, cpu_desc(slot, table, i));
}
// Fills every descriptor of a table with valid placeholder views (the pass then sets the ones it reads).
void table_defaults(uint32_t slot, uint32_t table)
{
    for (uint32_t i = 0; i < 8; ++i) {
        const bool is_uint = i == 4;
        srv(slot, table, i, is_uint ? g.dummy_uint.Get() : i == 7 ? g.dummy_hist.Get() : g.dummy_rg.Get(),
            is_uint ? DXGI_FORMAT_R8_UINT : i == 7 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R32G32_FLOAT);
    }
    uav_tex(slot, table, kUav + 0, g.dummy_enc.Get(), DXGI_FORMAT_B8G8R8A8_UNORM);
    uav_tex(slot, table, kUav + 1, g.dummy_r.Get(), DXGI_FORMAT_R32_FLOAT);
    uav_raw(slot, table, kUav + 2);
    uav_tex(slot, table, kUav + 3, g.dummy_hist.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
}

// The engine session a set uses: the first set uses the engine (a test's when one was given); the others
// each have a session of NVIDIA's engine of their own. A test engine is one session: one set only.
Engine* engine_of(uint32_t i)
{
    if (i == 0) return g.engine;
    if (g.test_more[i - 1]) return g.test_more[i - 1];
    return g.engine == &g.nvof ? &g.nvof_more[i - 1] : nullptr;
}

bool set_matches(const Set& s, uint32_t cw, uint32_t ch, DXGI_FORMAT f, Fold fold)
{
    const na::settings::Settings& st = na::settings::Get();
    return s.built && !s.building && s.cw == cw && s.ch == ch && s.format == f && s.fold == fold &&
           s.grid_n == st.motion_grid.load() && s.perf == st.motion_perf.load() && s.ds == st.motion_downscale.load();
}
int find_set(uint32_t cw, uint32_t ch, DXGI_FORMAT f, Fold fold)
{
    for (uint32_t i = 0; i < kSets; ++i)
        if (set_matches(g.sets[i], cw, ch, f, fold)) return static_cast<int>(i);
    return -1;
}
bool set_building(uint32_t cw, uint32_t ch, DXGI_FORMAT f, Fold fold)
{
    for (const Set& s : g.sets)
        if (s.building && s.cw == cw && s.ch == ch && s.format == f && s.fold == fold) return true;
    return false;
}

// True when every GPU use of the set has finished.
bool set_idle(const Set& s)
{
    const uint64_t of_done = g.done ? g.done->GetCompletedValue() : 0;
    const uint64_t j2_done = g.j2_fence ? g.j2_fence->GetCompletedValue() : UINT64_MAX;
    const uint64_t rd_done = g.ready ? g.ready->GetCompletedValue() : 0;
    if (s.open_tickets) return false;
    if (s.reg && s.reg->GetCompletedValue() < s.reg_value) return false; // the engine is still taking the images in
    for (const Image& im : s.img)
        if (of_done < im.last_of || j2_done < im.last_j2) return false;
    for (const Grid& gr : s.grids)
        if (of_done < gr.last_of || j2_done < gr.last_j2) return false;
    for (const Pre& p : g.pre)
        if (rd_done < p.ready) return false;
    return true;
}
// Unregisters and releases a set; its engine session is destroyed last
// (A36 teardown rule). Only called when set_idle() or the device is gone.
void release_set(Set& s)
{
    if (s.built && s.engine) {
        for (Image& im : s.img) if (im.handle) { s.engine->Unregister(im.handle); im.handle = nullptr; }
        for (Grid& gr : s.grids) {
            if (gr.handle) { s.engine->Unregister(gr.handle); gr.handle = nullptr; }
            if (gr.cost_handle) { s.engine->Unregister(gr.cost_handle); gr.cost_handle = nullptr; }
        }
    }
    for (Image& im : s.img) im = Image{};
    for (Grid& gr : s.grids) gr = Grid{};
    s.color_copy.Reset(); s.raw.Reset(); s.rechecked.Reset(); s.expand_valid.Reset(); s.residual.Reset(); s.valid.Reset(); s.mask.Reset();
    s.hist[0].Reset(); s.hist[1].Reset(); s.hist_frame = 0; s.hist_read = 0;
    if (s.built && s.engine && s.engine->Outstanding() == 0) s.engine->Shutdown();
    s.built = false;
    s.cw = s.ch = s.w = s.h = 0;
    s.last_committed = -1;
    s.hint_frame = 0;
    s.open_tickets = 0;
    s.epoch = g.epoch_next++;
}
// A free slot for a new set: one never made, else the least recently used idle one (released here).
// -1: none (every set is in use; `busy` says a set will be free once its work retired).
int slot_for_new(bool* busy)
{
    int pick = -1;
    for (uint32_t i = 0; i < kSets; ++i) {
        const Set& s = g.sets[i];
        if (!engine_of(i) || s.building) continue;
        if (!s.built) return static_cast<int>(i);
        if (!set_idle(s)) { if (busy) *busy = true; continue; }
        if (pick < 0 || s.used < g.sets[pick].used) pick = static_cast<int>(i);
    }
    if (pick >= 0) release_set(g.sets[pick]);
    return pick;
}
// The live set's numbers are the ones shown.
void show_set(uint32_t i)
{
    const Set& s = g.sets[i];
    g.live = i;
    g.stats.cost = s.cost && s.engine && s.engine->CostEnabled() ? 1u : 0u;
    g.stats.width = s.w; g.stats.height = s.h; g.stats.engine_w = s.ew; g.stats.engine_h = s.eh;
    g.stats.grid = s.grid_n; g.stats.perf = s.perf; g.stats.downscale = s.ds;
}

// Makes a set in slot `s` (its engine already chosen). Touches nothing but the set, so it runs beside the
// game without the module's lock while the set is marked `building`. False: `err` says why (the caller
// latches and releases under the lock).
bool build_set(Set& s, uint32_t cw, uint32_t ch, DXGI_FORMAT f, Fold fold, char* err, size_t cap)
{
    // The measured picture: a level's small one when folded, else the whole one.
    const uint32_t w = na::fold::Folded(cw, fold.x), h = na::fold::Folded(ch, fold.y);
    if (!w || !h) {
        std::snprintf(err, cap, "Motion needs at least one complete shading block.");
        return false;
    }
    const na::settings::Settings& st = na::settings::Get();
    uint32_t grid = st.motion_grid.load(), perf = st.motion_perf.load(), ds = st.motion_downscale.load();
    if (grid != 1 && grid != 2 && grid != 4) grid = 4;
    if (perf != 5 && perf != 10 && perf != 20) perf = 10;
    if (ds != 1 && ds != 2 && ds != 4) ds = 2;
    const uint32_t ew = (w + ds - 1) / ds, eh = (h + ds - 1) / ds;
    Engine* e = s.engine;
    bool cost = true;
    if (!e->Init(g.device.Get(), ew, eh, grid, perf, true)) {
        cost = false;
        if (!e->Init(g.device.Get(), ew, eh, grid, perf, false)) {
            std::snprintf(err, cap, "Moving-object motion could not start the optical-flow engine: %.90s", e->LastError());
            return false;
        }
    }
    s.built = true;
    if (!s.reg && FAILED(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s.reg)))) {
        std::snprintf(err, cap, "Moving-object motion could not create its fences.");
        return false;
    }
    bool ok = texture(cw, ch, f, false, D3D12_RESOURCE_STATE_COPY_DEST, s.color_copy);
    if (!fold.On()) // fusion is whole-picture: a level's set only hands its grid on
        ok = ok && texture(w, h, DXGI_FORMAT_R32G32_FLOAT, true, NPSR, s.raw) &&
             texture(w, h, DXGI_FORMAT_R32_FLOAT, true, NPSR, s.expand_valid) &&
             texture(w, h, DXGI_FORMAT_R32G32_FLOAT, true, NPSR, s.residual) &&
             texture(w, h, DXGI_FORMAT_R32_FLOAT, true, NPSR, s.valid) &&
             texture(w, h, DXGI_FORMAT_R32_FLOAT, true, NPSR, s.mask) &&
             texture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, true, NPSR, s.hist[0]) &&
             texture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, true, NPSR, s.hist[1]);
    for (Image& im : s.img) ok = ok && texture(ew, eh, DXGI_FORMAT_B8G8R8A8_UNORM, true, kCommon, im.tex);
    for (Grid& gr : s.grids) {
        ok = ok && texture(e->OutWidth(), e->OutHeight(), DXGI_FORMAT_R16G16_SINT, false, kCommon, gr.tex);
        if (cost) ok = ok && texture(e->OutWidth(), e->OutHeight(), DXGI_FORMAT_R8_UINT, false, kCommon, gr.cost);
    }
    if (!ok) { std::snprintf(err, cap, "Moving-object motion could not allocate its textures."); return false; }
    // Registration on the set's own fence. The engine waits on a value that has passed already and
    // signals a new, rising value for each image once it has taken it in; Prepare uses the set only
    // after the last of them. (Until 2026-12-02 both values were one value of `ready`: nothing told
    // when the engine had finished, the first frames could change an image the engine was still
    // taking in, and a late signal could set `ready` back.)
    const uint64_t hv = s.reg_next++;
    s.reg->Signal(hv);
    uint64_t last = hv;
    const auto took = [&](bool registered, uint64_t value) { if (registered) last = value; return registered; };
    for (Image& im : s.img) { const uint64_t v = s.reg_next++; ok = ok && took(e->RegisterInput(im.tex.Get(), s.reg.Get(), hv, v, &im.handle), v); }
    for (Grid& gr : s.grids) {
        { const uint64_t v = s.reg_next++; ok = ok && took(e->RegisterOutput(gr.tex.Get(), s.reg.Get(), hv, v, &gr.handle), v); }
        if (ok && cost) {
            const uint64_t v = s.reg_next++;
            if (!took(e->RegisterCost(gr.cost.Get(), s.reg.Get(), hv, v, &gr.cost_handle), v)) {
                gr.cost_handle = nullptr; // the engine refused the cost buffer: run without it
                cost = false;
            }
        }
    }
    s.reg_value = last;
    s.reg_started = GetTickCount64();
    if (!ok) {
        std::snprintf(err, cap, "Moving-object motion could not register its images: %.90s", e->LastError());
        return false;
    }
    if (!cost) for (Grid& gr : s.grids) if (gr.cost_handle) { e->Unregister(gr.cost_handle); gr.cost_handle = nullptr; }
    // Optional scratch comes after required allocations. Without it use
    // the engine grid unchanged, including on devices lacking typed stores.
    if (!fold.On() && grid*ds == 8)
        texture(e->OutWidth(),e->OutHeight(),DXGI_FORMAT_R16G16_SINT,true,NPSR,s.rechecked);
    s.w = w; s.h = h; s.cw = cw; s.ch = ch; s.fold = fold; s.ew = ew; s.eh = eh; s.grid_n = grid; s.perf = perf; s.ds = ds; s.format = f;
    s.cost = cost;
    s.last_committed = -1;
    s.hint_frame = 0;
    s.next_grid = 0;
    return true;
}

void watchdog_loop()
{
    na::background::PreferEfficiencyCores(); // our own background thread: efficiency cores preferred (background/efficiency.hpp)
    for (;;) {
        const uint32_t ms = g.watchdog_ms.load();
        Sleep((std::max)(10u, ms / 10));
        std::lock_guard<std::mutex> lock(g.m);
        if (!g.done) continue;
        const uint64_t completed = g.done->GetCompletedValue();
        const uint64_t ready = g.ready->GetCompletedValue();
        const ULONGLONG now = GetTickCount64();
        for (Outstanding& o : g.jobs) {
            if (!o.value) continue;
            if (completed >= o.value) { o = Outstanding{}; continue; }
            if (ready < o.ready) continue;              // input not ready yet: not the engine's time
            if (!o.started) { o.started = now; continue; }
            if (now - o.started < ms) continue;
            // The engine stopped answering: release whatever waits on it, stop flow.
            g.done->Signal((std::max)(o.value, g.done_next - 1));
            ++g.stats.watchdog_trips;
            latch("Moving-object motion stopped: the optical-flow engine stopped answering (motion is camera-only).");
            for (Outstanding& o2 : g.jobs) o2 = Outstanding{};
            break;
        }
    }
}

bool ensure_engine(ID3D12Device* device, ID3D12CommandQueue* queue)
{
    if (g.device && g.device.Get() != device) { set_reason("Moving-object motion follows one device."); return false; }
    if (g.queue && g.queue.Get() != queue) { set_reason("Moving-object motion follows one queue."); return false; }
    if (!g.device) {
        g.device = device;
        g.queue = queue;
        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.ready))) ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.done)))) {
            latch("Moving-object motion could not create its fences.");
            return false;
        }
    }
    if (!g.engine) g.engine = &g.nvof;
    if (!g.available_known) {
        char err[160] = {};
        g.available = g.engine->Available(device, err, sizeof err);
        g.available_known = true;
        g.stats.available = g.available ? 1u : 0u;
        if (!g.available) {
            char b[160];
            std::snprintf(b, sizeof b, "Moving-object motion needs NVIDIA hardware optical flow: %.100s", err[0] ? err : "not offered here");
            latch(b, g.engine->Never());
            return false;
        }
    }
    if (!g.available) return false;
    if (!g.programs && !typed_uav_store(DXGI_FORMAT_B8G8R8A8_UNORM)) { latch("Moving-object motion cannot write its engine input format here.", true); return false; }
    if (!build_programs()) {
        if (std::strncmp(g.reason, "j2_flow shader", 14) != 0) set_reason("Moving-object motion could not build its GPU programs.");
        g.latched = true; // a shader compile error keeps its own text (the test recap shows it)
        return false;
    }
    if (!g.watchdog_started) {
        g.watchdog_started = true;
        std::thread(watchdog_loop).detach();
    }
    return true;
}

PairLightLog g_pair_light; // under g.m

void read_back()
{
    if (!g.j2_fence || !g.readback_ptr) return;
    const uint64_t done = g.j2_fence->GetCompletedValue();
    for (uint32_t s = 0; s < kSlots; ++s) {
        if (!g.slot_j2[s] || done < g.slot_j2[s]) continue;
        if (g.slot_counts[s]) {
            uint32_t c[kCounters];
            std::memcpy(c, g.readback_ptr + s * (kCounters * 4 + 16), sizeof c);
            const auto& r=g.repeat[s];
            if (r.frame) {
                na::eventlog::Emit("motion_repeat",
                    "v=1 session=%llu pid=%lu api=dx12 path=direct generation=%u pair=%llu/%llu repeat_run=%u repeat_changed=%d",
                    na::diag::MotionSession(), GetCurrentProcessId(), r.generation,
                    r.previous, r.frame, unsigned(r.recorded), r.recorded ? int(c[7]) : -1);
            }
            g.stats.px_accepted = c[0]; g.stats.px_invalid = c[1]; g.stats.px_small = c[2];
            g.stats.px_cost = c[3]; g.stats.px_offscreen = c[4]; g.stats.px_image = c[5]; g.stats.px_flicker = c[6];
            {
                float f[2];
                std::memcpy(f, c + 10, sizeof f);
                g_pair_light.Note("nvidia", f[0], f[1], c[12], compute_flow::GatesFor(settings::kObjectFlowLoosen).texture_min);
            }
            g.stats.mean_cost = c[9] ? static_cast<float>(c[8]) / static_cast<float>(c[9]) : 0.f;
        }
        if (g.slot_has_ts[s] && g.ts_freq > 0) {
            uint64_t ts[2];
            std::memcpy(ts, g.readback_ptr + s * (kCounters * 4 + 16) + kCounters * 4, sizeof ts);
            if (ts[1] > ts[0]) {
                const float ms = static_cast<float>(static_cast<double>(ts[1] - ts[0]) * 1000.0 / g.ts_freq);
                g.stats.ms_last = ms;
                g.stats.ms_avg = g.stats.ms_avg > 0 ? g.stats.ms_avg * 0.9f + ms * 0.1f : ms;
            }
        }
        g.slot_j2[s] = 0;
        g.slot_has_ts[s] = false;
        g.slot_counts[s] = false;
    }
}

void track_job(uint64_t value, uint64_t ready)
{
    for (Outstanding& o : g.jobs) {
        if (o.value) continue;
        o.value = value;
        o.ready = ready;
        o.started = 0;
        return;
    }
    // Full (16 jobs outstanding): the oldest slot is reused.
    g.jobs[0] = Outstanding{value, ready, 0};
}

} // namespace

void SetEngineForTests(Engine* engine)
{
    std::lock_guard<std::mutex> lock(g.m);
    g.engine = engine;
    for (Engine*& e : g.test_more) e = nullptr;
    g.available_known = false;
    g.latched = g.cannot = false;
}
void SetMoreEnginesForTests(Engine* const* engines, uint32_t count)
{
    std::lock_guard<std::mutex> lock(g.m);
    for (uint32_t i = 0; i < kSets - 1; ++i) g.test_more[i] = engines && i < count ? engines[i] : nullptr;
}
void SetWatchdogMsForTests(uint32_t ms) { g.watchdog_ms.store(ms ? ms : 1000); }
void SetEnabled(bool on)
{
    g.enabled.store(on);
    std::lock_guard<std::mutex> lock(g.m);
    g.stats.enabled = on ? 1u : 0u;
    if (!on) { g.stats.active = 0; if (!g.latched) set_reason("Off."); }
    else if (!g.latched) set_reason("Waiting for the first frame.");
    for (Set& st : g.sets) { st.last_committed = -1; st.hint_frame = 0; } // a pair never spans an off period
}
bool Enabled() { return g.enabled.load(); }
void SetHeld(bool held, const char* why)
{
    g.held.store(held);
    std::lock_guard<std::mutex> lock(g.m);
    for (Set& st : g.sets) { st.last_committed = -1; st.hint_frame = 0; } // a pair never spans a held stretch
    if (held) { g.stats.active = 0; set_reason(why && why[0] ? why : "Held back: AMD's search measures."); }
    else if (!g.latched) set_reason("Released: NVIDIA's engine measures from the next pair.");
}
bool Held() { return g.held.load(); }
void SetAllowSplit(bool on) { g.allow_split.store(on); }
bool AllowSplit() { return g.allow_split.load(); }

namespace {
std::atomic<bool> g_warming{false};   // a set is being made beside the game (one at a time)
std::atomic<bool> g_lock_long{false}; // the module's lock is held for longer than a frame (the engine's first start)
} // namespace

bool Warm(ID3D12Device* device, ID3D12CommandQueue* queue, uint32_t width, uint32_t height, DXGI_FORMAT format, Fold fold)
{
    if (!g.enabled.load() || g.held.load() || !device || !queue || !width || !height) return true;
    if (g_lock_long.load(std::memory_order_acquire)) return false;
    {
        std::lock_guard<std::mutex> lock(g.m);
        if (g.latched || (g.available_known && !g.available)) return true; // Prepare says why
        if (g.device && (g.device.Get() != device || g.queue.Get() != queue)) return true;
        if (find_set(width, height, format, fold) >= 0) return true;
    }
    if (g_warming.exchange(true, std::memory_order_acq_rel)) return false; // another set is being made: asked again next frame
    Microsoft::WRL::ComPtr<ID3D12Device> dev = device;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> q = queue;
    std::thread([dev, q, width, height, format, fold] {
        const ULONGLONG began = GetTickCount64();
        const char* did = "nothing";
        Set* target = nullptr;
        {
            // The engine's first start (driver query, programs) holds the lock; making a set does not.
            g_lock_long.store(true, std::memory_order_release);
            std::lock_guard<std::mutex> lock(g.m);
            read_back();
            if (!g.latched && ensure_engine(dev.Get(), q.Get()) && find_set(width, height, format, fold) < 0) {
                bool busy = false;
                const int i = slot_for_new(&busy);
                if (i < 0) did = busy ? "waited for a working set to retire" : "found no room";
                else {
                    target = &g.sets[i];
                    target->engine = engine_of(static_cast<uint32_t>(i));
                    target->building = true;
                    target->cw = width; target->ch = height; target->format = format; target->fold = fold;
                }
            }
            g_lock_long.store(false, std::memory_order_release);
        }
        if (target) {
            char err[160] = {};
            const bool ok = build_set(*target, width, height, format, fold, err, sizeof err); // beside the game: the live set keeps measuring
            std::lock_guard<std::mutex> lock(g.m);
            target->building = false;
            if (ok) did = "made";
            else { did = "FAILED to make"; latch(err); release_set(*target); }
        }
        static std::atomic<uint32_t> waits{0}; // a set still in use is asked for again each frame: said once
        const bool waited = did[0] == 'w';
        if (!waited || waits.fetch_add(1, std::memory_order_relaxed) == 0)
            na::eventlog::Emit("first_setup", "NVIDIA optical flow working set %ux%u%s: %s beside the game in %llu ms (sets kept: DLAA's and each level's)",
                               width, height, fold.On() ? " (measuring a level's small picture)" : "", did,
                               static_cast<unsigned long long>(GetTickCount64() - began));
        if (!waited) waits.store(0, std::memory_order_relaxed);
        g_warming.store(false, std::memory_order_release);
    }).detach();
    return false;
}

bool Usable(uint32_t width, uint32_t height, DXGI_FORMAT format, Fold fold)
{
    if (!g.enabled.load() || g.held.load() || g_lock_long.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lock(g.m);
    return g.available_known && g.available && !g.latched && find_set(width, height, format, fold) >= 0;
}

Ticket Prepare(ID3D12Device* device, ID3D12CommandQueue* queue, const Source& src)
{
    Ticket t;
    if (!g.enabled.load() || !device || !queue || !src.color) return t;
    if (g_lock_long.load(std::memory_order_acquire)) return t; // the engine's first start holds the lock
    std::lock_guard<std::mutex> lock(g.m);
    read_back();
    if (g.latched) { g.stats.active = 0; return t; }
    if (g.held.load()) { g.stats.active = 0; for (Set& st : g.sets) st.last_committed = -1; return t; } // the reason was set by SetHeld
    if (!ensure_engine(device, queue)) { g.stats.active = 0; return t; }
    D3D12_RESOURCE_DESC cd = src.color->GetDesc();
    if (cd.SampleDesc.Count > 1) {
        ++g.stats.skipped_msaa;
        set_reason("Camera-only: the scene colour is multisampled (moving-object motion supports single-sample scenes).");
        for (Set& st : g.sets) st.last_committed = -1;
        return t;
    }
    // The set for this picture: kept from before (DLAA's and each level's stay), or made now in a free slot
    // (normally Warm made it beside the game during the waiting period).
    int si = find_set(src.width, src.height, src.format, src.fold);
    if (si < 0) {
        bool busy = false;
        const int ni = set_building(src.width, src.height, src.format, src.fold) ? -1 : slot_for_new(&busy);
        if (ni < 0) { ++g.stats.skipped_resize; set_reason("Moving-object motion is preparing its working set for this picture size."); return t; }
        Set& ns = g.sets[ni];
        ns.engine = engine_of(static_cast<uint32_t>(ni));
        char err[160] = {};
        if (!build_set(ns, src.width, src.height, src.format, src.fold, err, sizeof err)) {
            latch(err);
            release_set(ns);
            g.stats.active = 0;
            return t;
        }
        si = ni;
    }
    show_set(static_cast<uint32_t>(si)); // every ticket: a set made in the slot already shown must show its numbers too
    Set& S = g.sets[si];
    S.used = g.use_next++;
    if (S.reg->GetCompletedValue() < S.reg_value) {
        if (GetTickCount64() - S.reg_started > (std::max)(2000u, g.watchdog_ms.load())) {
            latch("Moving-object motion stopped: the optical-flow engine did not confirm taking in its images (motion is measured without it).");
            g.stats.active = 0;
            return t;
        }
        ++g.stats.skipped_busy;
        set_reason("Camera-only this frame: the optical-flow engine is taking in its images.");
        S.last_committed = -1;
        return t;
    }
    const uint64_t of_done = g.done->GetCompletedValue();
    const uint64_t j2_done = g.j2_fence ? g.j2_fence->GetCompletedValue() : 0;
    // The image slot to write: never the previous image, never one still read.
    const int prev = S.last_committed;
    int cur = -1;
    for (uint32_t k = 1; k <= kInputs; ++k) {
        const int c = static_cast<int>((static_cast<uint32_t>(prev < 0 ? 0 : prev) + k) % kInputs);
        if (c == prev) continue;
        const Image& im = S.img[c];
        if (of_done >= im.last_of && j2_done >= im.last_j2) { cur = c; break; }
    }
    Pre& pre = g.pre[g.pre_next];
    if (cur < 0 || g.ready->GetCompletedValue() < pre.ready) {
        ++g.stats.skipped_busy;
        S.last_committed = -1; // the next frame cannot pair with a skipped one
        if (g.stats.pairs) stand_down("its earlier pictures were still in use on the graphics card");
        else set_reason("Camera-only this frame: the previous motion images are still in use.");
        return t;
    }
    // Pair only with the frame J2's camera history pairs with.
    bool pair = prev >= 0 && !src.reset && src.previous_frame && S.img[prev].committed &&
                S.img[prev].frame == src.previous_frame && S.img[prev].generation == src.generation;
    const char* why_not = prev < 0 ? "Collecting the first image of a pair." : nullptr;
    if (!pair && prev >= 0) { ++g.stats.skipped_reset; why_not = "Camera-only this frame: a cut, resize, restart or skipped frame."; }
    if (pair && !src.allow_pair) {
        pair = false;
        ++g.stats.skipped_split;
        why_not = "Camera-only: the game sends more of its own work right after the scene in the same batch (batch split is switched off).";
    }
    Grid* gr = nullptr;
    uint32_t gi = 0;
    if (pair) {
        for (uint32_t offset = 0; offset < kGrids; ++offset) {
            gi = (S.next_grid + offset) % kGrids;
            Grid& candidate = S.grids[gi];
            if (of_done >= candidate.last_of && j2_done >= candidate.last_j2) {
                gr = &candidate;
                break;
            }
        }
        if (!gr) {
            ++g.stats.skipped_busy;
            S.last_committed = -1;
            stand_down("its earlier results were still in use on the graphics card");
            return t;
        }
    }
    // Pre list: copy the scene subresource, encode it into img[cur].
    if (FAILED(pre.alloc->Reset()) || FAILED(pre.list->Reset(pre.alloc.Get(), nullptr))) {
        latch("Moving-object motion could not reset its command list.");
        return t;
    }
    ID3D12GraphicsCommandList* l = pre.list.Get();
    const uint32_t slot = src.slot % kSlots;
    if (pair && g.timestamps) l->EndQuery(g.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);
    Image& im = S.img[cur];
    const D3D12_RESOURCE_STATES sc = static_cast<D3D12_RESOURCE_STATES>(src.state);
    {
        D3D12_RESOURCE_BARRIER b[1];
        UINT n = 0;
        if (sc != D3D12_RESOURCE_STATE_COPY_SOURCE) b[n++] = transition(src.color, sc, D3D12_RESOURCE_STATE_COPY_SOURCE, src.subresource);
        if (n) l->ResourceBarrier(n, b);
    }
    D3D12_TEXTURE_COPY_LOCATION from{}, to{};
    from.Type = to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    from.pResource = src.color;
    from.SubresourceIndex = src.subresource;
    to.pResource = S.color_copy.Get();
    to.SubresourceIndex = 0;
    l->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    {
        D3D12_RESOURCE_BARRIER b[3];
        UINT n = 0;
        if (sc != D3D12_RESOURCE_STATE_COPY_SOURCE) b[n++] = transition(src.color, D3D12_RESOURCE_STATE_COPY_SOURCE, sc, src.subresource);
        b[n++] = transition(S.color_copy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, NPSR);
        b[n++] = transition(im.tex.Get(), kCommon, UAVS);
        l->ResourceBarrier(n, b);
    }
    srv(slot, 0, 0, S.color_copy.Get(), src.format);
    uav_tex(slot, 0, kUav + 0, im.tex.Get(), DXGI_FORMAT_B8G8R8A8_UNORM);
    Constants c{};
    c.w = src.width; c.h = src.height; c.ew = S.ew; c.eh = S.eh;
    c.mode = is_float(src.format) ? 1u : 0u;
    c.jitter_x = src.jitter_px[0]; // stabilised encode: sample at q + this frame's jitter
    c.jitter_y = src.jitter_px[1];
    c.pad1 = src.fold.On() ? (1u | (1u << 8)) // the small picture: one kept pixel a block, nothing to average
                           : (src.block_x > 1 ? 2u : 1u) | ((src.block_y > 1 ? 2u : 1u) << 8); // encode only: the block the picture was shaded in
    c.pad2 = uint32_t(src.fold.x) | (uint32_t(src.fold.y) << 8) |
             (uint32_t(src.fold.pick_x) << 16) | (uint32_t(src.fold.pick_y) << 24);
    ID3D12DescriptorHeap* heaps[] = {g.heap.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(g.root.Get());
    l->SetPipelineState(g.pso_encode.Get());
    l->SetComputeRootDescriptorTable(0, gpu_table(slot, 0));
    l->SetComputeRoot32BitConstants(1, kConstantWords, &c, 0);
    l->Dispatch((S.ew + 7) / 8, (S.eh + 7) / 8, 1);
    {
        D3D12_RESOURCE_BARRIER b[3] = {uav(im.tex.Get()), transition(im.tex.Get(), UAVS, kCommon),
                                       transition(S.color_copy.Get(), NPSR, D3D12_RESOURCE_STATE_COPY_DEST)};
        l->ResourceBarrier(3, b);
    }
    if (FAILED(l->Close())) { latch("Moving-object motion's command list was rejected."); return t; }
    im.committed = false; // being overwritten; becomes a previous image only once submitted
    t.valid = true;
    ++S.open_tickets;
    t.pre = l;
    t.pre_slot = g.pre_next;
    g.pre_next = (g.pre_next + 1) % kPre;
    t.ready_value = g.ready_next++;
    pre.ready = t.ready_value;
    t.cur = static_cast<uint32_t>(cur);
    t.slot = slot;
    t.epoch = S.epoch;
    t.set = static_cast<uint32_t>(si);
    t.frame = src.frame;
    t.generation = src.generation;
    t.jitter_cur[0] = src.jitter_px[0];
    t.jitter_cur[1] = src.jitter_px[1];
    if (pair) {
        const Image& pv = S.img[prev];
        const uint64_t fv = g.done_next++;
        // Hints only when the engine's last committed job ended on this pair's previous image.
        const bool hints = S.hint_frame != 0 && pv.frame == S.hint_frame && pv.generation == S.hint_generation;
        if (!S.engine->Execute(im.handle, pv.handle, gr->handle, gr->cost_handle, g.ready.Get(), t.ready_value, g.done.Get(), fv, hints)) {
            ++g.stats.engine_failed;
            char b[160];
            std::snprintf(b, sizeof b, "Moving-object motion stopped: %.120s", S.engine->LastError());
            latch(b); // this frame still encodes and runs camera-only; no queue wait is enqueued
            pair = false;
        } else {
            t.pair = true;
            t.flow_value = fv;
            t.prev = static_cast<uint32_t>(prev);
            t.grid = gi;
            t.jitter_prev[0] = pv.jitter[0];
            t.jitter_prev[1] = pv.jitter[1];
            im.last_of = fv;
            S.img[prev].last_of = fv;
            gr->last_of = fv;
            S.next_grid = (gi + 1) % kGrids;
            track_job(fv, t.ready_value);
            ++g.stats.pairs;
            if (hints) ++g.stats.hinted;
        }
    }
    if (!t.pair) ++g.stats.encode_only;
    g.stats.active = 1;
    if (!g.latched) set_reason(t.pair ? "Running." : (why_not ? why_not : "Camera-only this frame.")); // a latch keeps its own reason
    return t;
}

bool RecordFusion(ID3D12GraphicsCommandList* l, Ticket& t, ID3D12Resource* depth32, const na::motion::gpu::Inputs& camera, Tier3* out)
{
    if (!l || !t.valid || !t.pair || !depth32 || !out) return false;
    std::lock_guard<std::mutex> lock(g.m);
    Set& S = g.sets[t.set % kSets];
    if (t.epoch != S.epoch || !S.built) return false;
    if (S.fold.On()) return false; // a level's small picture: its vectors are read through TakeGrid only (fusion is whole-picture)
    Grid& gr = S.grids[t.grid];
    Image& cur = S.img[t.cur];
    Image& prev = S.img[t.prev];
    const uint32_t slot = t.slot;
    const bool cost = gr.cost_handle != nullptr;
    // 1. Engine outputs and both images readable; expansion targets writable.
    {
        D3D12_RESOURCE_BARRIER b[7];
        UINT n = 0;
        b[n++] = transition(gr.tex.Get(), kCommon, NPSR);
        if (cost) b[n++] = transition(gr.cost.Get(), kCommon, NPSR);
        b[n++] = transition(cur.tex.Get(), kCommon, NPSR);
        b[n++] = transition(prev.tex.Get(), kCommon, NPSR);
        b[n++] = transition(S.raw.Get(), NPSR, UAVS);
        b[n++] = transition(S.expand_valid.Get(), NPSR, UAVS);
        l->ResourceBarrier(n, b);
    }
    // Clear once before both passes. Word 7 is reserved for the optional
    // grid check. The regular acceptance counters still use the other words.
    const uint32_t off = slot * kCounters * 4;
    {
        D3D12_RESOURCE_BARRIER b = transition(g.counters.Get(), UAVS, D3D12_RESOURCE_STATE_COPY_DEST);
        l->ResourceBarrier(1, &b);
        l->CopyBufferRegion(g.counters.Get(), off, g.zero.Get(), 0, kCounters * 4);
        b = transition(g.counters.Get(), D3D12_RESOURCE_STATE_COPY_DEST, UAVS);
        l->ResourceBarrier(1, &b);
    }
    // 2. Grid -> full-size raw flow (pixels, p_previous - p_current), depth-aware with
    //    validity. Engine pixels are scaled by the downscale both in position (block) and value.
    g.expand.SetVectorScale(static_cast<float>(S.ds));
    na::nvof::ExpandParams ep;
    ep.depth = depth32;
    auto& trace=g.repeat[slot];
    trace={};
    const bool tracing=na::settings::Get().motion_trace.load(std::memory_order_relaxed);
    if (tracing) trace={prev.frame,t.frame,t.generation,false};
    if (t.frame==prev.frame+1 && prev.generation==t.generation &&
        na::settings::Get().motion_repeat.load(std::memory_order_relaxed)) {
        ep.current=cur.tex.Get(); ep.previous=prev.tex.Get(); ep.rechecked=S.rechecked.Get();
        if (tracing) {
            ep.repeat_recorded=&trace.recorded;
            ep.trace_counters=g.counters.Get(); ep.trace_offset=off+7*4;
        }
    }
    ep.validity_out = S.expand_valid.Get();
    ep.depth_clear = camera.depth_clear;
    ep.image_to_raster_px[0] = t.jitter_cur[0];
    ep.image_to_raster_px[1] = t.jitter_cur[1];
    bool ok = g.expand.DispatchDepthAware(l, gr.tex.Get(), S.grid_n * S.ds, ep, S.raw.Get(), S.w, S.h, slot);
    {
        D3D12_RESOURCE_BARRIER b[6] = {uav(S.raw.Get()), uav(S.expand_valid.Get()),
                                       transition(S.raw.Get(), UAVS, NPSR), transition(S.expand_valid.Get(), UAVS, NPSR),
                                       transition(S.residual.Get(), NPSR, UAVS), transition(S.valid.Get(), NPSR, UAVS)};
        l->ResourceBarrier(6, b);
    }
    // 3. Residual = raw - camera motion, this exact pair, once. Both images were encoded in
    //    the unjittered frame (stabilised encode), so the raw flow carries no jitter shift and
    //    DeriveResidual's (jitter_prev - jitter_cur) term must be zero: it is given the
    //    current jitter as the previous one. (t.jitter_prev stays recorded for diagnosis.)
    ok = ok && g.derive.DispatchDeriveResidual(l, S.raw.Get(), depth32, camera, camera.jitter_current_px, S.residual.Get(), S.valid.Get(),
                                               S.w, S.h, slot, S.expand_valid.Get());
    {
        D3D12_RESOURCE_BARRIER b[5] = {uav(S.residual.Get()), uav(S.valid.Get()),
                                       transition(S.residual.Get(), UAVS, NPSR), transition(S.valid.Get(), UAVS, NPSR),
                                       transition(S.mask.Get(), NPSR, UAVS)};
        l->ResourceBarrier(5, b);
    }
    // 4. Acceptance: engine cost + image check against camera-only; counters per slot.
    srv(slot, 1, 1, S.raw.Get(), DXGI_FORMAT_R32G32_FLOAT);
    srv(slot, 1, 2, S.residual.Get(), DXGI_FORMAT_R32G32_FLOAT);
    srv(slot, 1, 3, S.valid.Get(), DXGI_FORMAT_R32_FLOAT);
    srv(slot, 1, 4, cost ? gr.cost.Get() : g.dummy_uint.Get(), DXGI_FORMAT_R8_UINT);
    srv(slot, 1, 5, cur.tex.Get(), DXGI_FORMAT_B8G8R8A8_UNORM);
    srv(slot, 1, 6, prev.tex.Get(), DXGI_FORMAT_B8G8R8A8_UNORM);
    uav_tex(slot, 1, kUav + 1, S.mask.Get(), DXGI_FORMAT_R32_FLOAT);
    // Temporal history: read the last consumed pair's candidates when this pair continues it
    // (its previous image is that pair's current image); write this pair's into the other one.
    ID3D12Resource* hist_in = S.hist[S.hist_read].Get();
    ID3D12Resource* hist_out = S.hist[S.hist_read ^ 1].Get();
    const bool have_hist = S.hist_frame != 0 && prev.frame == S.hist_frame && prev.generation == S.hist_generation;
    srv(slot, 1, 7, hist_in, DXGI_FORMAT_R16G16B16A16_FLOAT);
    uav_tex(slot, 1, kUav + 3, hist_out, DXGI_FORMAT_R16G16B16A16_FLOAT);
    {
        D3D12_RESOURCE_BARRIER b = transition(hist_out, NPSR, UAVS);
        l->ResourceBarrier(1, &b);
    }
    Constants c{};
    c.w = S.w; c.h = S.h; c.ew = S.ew; c.eh = S.eh;
    c.block = S.grid_n * S.ds;
    c.has_cost = cost ? 1u : 0u;
    c.cost_max = kCostMax;
    c.cnt_off = off;
    c.gw = S.engine->OutWidth(); c.gh = S.engine->OutHeight();
    const auto gates = compute_flow::GatesFor(settings::kObjectFlowLoosen);
    c.snap_px = kSnapPx;
    c.image_abs = gates.image_abs;
    c.texture_min = gates.texture_min;
    c.image_ratio = gates.image_ratio;
    c.have_hist = have_hist ? 1u : 0u;
    c.agree_min = kAgreeMin;
    c.agree_px = gates.agree_px;
    c.agree_cos = gates.agree_cos;
    c.jitter_x = t.jitter_cur[0];
    c.jitter_y = t.jitter_cur[1];
    c.history_offset[0] = t.jitter_prev[0] - t.jitter_cur[0];
    c.history_offset[1] = t.jitter_prev[1] - t.jitter_cur[1];
    ID3D12DescriptorHeap* heaps[] = {g.heap.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(g.root.Get());
    l->SetComputeRootDescriptorTable(0, gpu_table(slot, 1));
    l->SetComputeRoot32BitConstants(1, kConstantWords, &c, 0);
    // This pair's light change and noise first (pair_light_shader.inc): accept reads them.
    l->SetPipelineState(g.pso_light.Get());
    if (ok) l->Dispatch(1, 1, 1);
    {
        D3D12_RESOURCE_BARRIER b = uav(g.counters.Get());
        l->ResourceBarrier(1, &b);
    }
    l->SetPipelineState(g.pso_accept.Get());
    if (ok) l->Dispatch((S.w + 7) / 8, (S.h + 7) / 8, 1);
    {
        D3D12_RESOURCE_BARRIER b[10];
        UINT n = 0;
        b[n++] = uav(S.mask.Get());
        b[n++] = uav(g.counters.Get());
        b[n++] = uav(hist_out);
        b[n++] = transition(hist_out, UAVS, NPSR);
        b[n++] = transition(S.mask.Get(), UAVS, NPSR);
        b[n++] = transition(g.counters.Get(), UAVS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        b[n++] = transition(gr.tex.Get(), NPSR, kCommon);
        if (cost) b[n++] = transition(gr.cost.Get(), NPSR, kCommon);
        b[n++] = transition(cur.tex.Get(), NPSR, kCommon);
        b[n++] = transition(prev.tex.Get(), NPSR, kCommon);
        l->ResourceBarrier(n, b);
    }
    const uint64_t rb = static_cast<uint64_t>(slot) * (kCounters * 4 + 16);
    l->CopyBufferRegion(g.readback.Get(), rb, g.counters.Get(), off, kCounters * 4);
    {
        D3D12_RESOURCE_BARRIER b = transition(g.counters.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, UAVS);
        l->ResourceBarrier(1, &b);
    }
    if (g.timestamps) {
        l->EndQuery(g.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
        l->ResolveQueryData(g.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, g.readback.Get(), rb + kCounters * 4);
    }
    if (!ok) return false;
    t.consumed = true;
    S.hist_read ^= 1;
    S.hist_frame = t.frame; // cur.frame is only assigned at Committed, after this
    S.hist_generation = t.generation;
    out->residual = S.residual.Get();
    out->mask = S.mask.Get();
    out->pair_observations = hist_out;
    out->valid = S.valid.Get();
    return true;
}

bool TakeGrid(Ticket& t, GridView* out, ID3D12GraphicsCommandList* timed_on)
{
    if (!t.valid || !t.pair || !out) return false;
    std::lock_guard<std::mutex> lock(g.m);
    Set& S = g.sets[t.set % kSets];
    if (t.epoch != S.epoch || !S.built || !S.grids[t.grid].tex) return false;
    out->grid = S.grids[t.grid].tex.Get();
    out->block = S.grid_n * S.ds;
    out->scale = static_cast<float>(S.ds);
    if (timed_on && g.timestamps && g.readback) { // the pre list wrote this slot's start (a pair)
        const uint32_t slot = t.slot % kSlots;
        timed_on->EndQuery(g.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
        timed_on->ResolveQueryData(g.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, g.readback.Get(),
                                   static_cast<uint64_t>(slot) * (kCounters * 4 + 16) + kCounters * 4);
        t.timed = true;
    }
    t.consumed = t.taken = true;
    ++g.stats.taken;
    return true;
}

void Submit(ID3D12CommandQueue* queue, Ticket& t, ID3D12CommandList* const* batch, UINT count, UINT ours, ExecuteFn forward)
{
    if (!t.valid) { forward(queue, count, batch); return; }
    if (t.pair && t.consumed && ours > 0 && ours < count) {
        forward(queue, ours, batch);                 // game lists up to the scene + our pre list
        queue->Signal(g.ready.Get(), t.ready_value); // the engine may start
        queue->Wait(g.done.Get(), t.flow_value);     // GPU wait: J2's list reads the flow
        {
            std::lock_guard<std::mutex> lock(g.m);
            ++g.stats.consumed;
        }
        forward(queue, count - ours, batch + ours);  // J2's list + the rest of the game's batch
        return;
    }
    forward(queue, count, batch);
    queue->Signal(g.ready.Get(), t.ready_value);
}

void SubmitPre(ID3D12CommandQueue* queue, Ticket& t)
{
    if (!t.valid || !queue) return;
    ID3D12CommandList* lists[] = {t.pre};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(g.ready.Get(), t.ready_value);
    if (t.pair && t.consumed) {
        queue->Wait(g.done.Get(), t.flow_value);
        std::lock_guard<std::mutex> lock(g.m);
        ++g.stats.consumed;
    }
}

void Committed(Ticket& t, ID3D12Fence* j2_fence, uint64_t value)
{
    if (!t.valid) return;
    std::lock_guard<std::mutex> lock(g.m);
    Set& S = g.sets[t.set % kSets];
    if (S.open_tickets) --S.open_tickets;
    if (!g.j2_fence && j2_fence) g.j2_fence = j2_fence;
    if (t.epoch != S.epoch) return;
    Image& im = S.img[t.cur];
    im.committed = true;
    im.frame = t.frame;
    im.generation = t.generation;
    im.jitter[0] = t.jitter_cur[0];
    im.jitter[1] = t.jitter_cur[1];
    S.last_committed = static_cast<int>(t.cur);
    // The engine's last job (if this frame had one) ended on this image; an encode-only
    // frame breaks the chain, so the next pair starts without hints.
    S.hint_frame = t.pair ? t.frame : 0;
    S.hint_generation = t.generation;
    if (t.consumed) {
        // TakeGrid reads only the grid on the effects list. Its encoded inputs
        // are reusable as soon as the optical-flow engine signals last_of.
        S.grids[t.grid].last_j2 = value;
        if (!t.taken) {
            im.last_j2 = value;
            S.img[t.prev].last_j2 = value;
            g.slot_j2[t.slot] = value;
            g.slot_has_ts[t.slot] = g.timestamps != nullptr;
            g.slot_counts[t.slot] = true;
        } else if (t.timed) {
            g.slot_j2[t.slot] = value; // its timing is read back once the reading list has finished
            g.slot_has_ts[t.slot] = true;
            g.slot_counts[t.slot] = false;
        }
    }
    t = Ticket{};
}

void Abandon(ID3D12CommandQueue* queue, Ticket& t)
{
    if (!t.valid) return;
    std::lock_guard<std::mutex> lock(g.m);
    Set& S = g.sets[t.set % kSets];
    if (S.open_tickets) --S.open_tickets;
    // Never leave the engine waiting: release its input fence (the image it reads
    // is stale, its output is never read), and never pair with this image.
    if (queue && g.ready) queue->Signal(g.ready.Get(), t.ready_value);
    if (t.epoch == S.epoch) S.img[t.cur].committed = false;
    S.last_committed = -1;
    S.hint_frame = 0; // the released job ran on a stale image: never a seed for the next
    ++g.stats.abandoned;
    t = Ticket{};
}

void Shutdown()
{
    // A set being made beside the game is finished first (its thread does not hold the lock while it works).
    for (int i = 0; i < 5000 && g_warming.load(std::memory_order_acquire); ++i) Sleep(1);
    std::lock_guard<std::mutex> lock(g.m);
    for (Set& st : g.sets) { if (st.built || st.engine) release_set(st); st.reg.Reset(); st.reg_next = 1; st.reg_value = 0; st.engine = nullptr; st.used = 0; }
    g.live = 0;
    for (auto& p : g.pre) { p.list.Reset(); p.alloc.Reset(); p.ready = 0; }
    if (g.readback && g.readback_ptr) { g.readback->Unmap(0, nullptr); g.readback_ptr = nullptr; }
    g.expand = na::nvof::FlowExpand{};
    g.derive = na::motion::gpu::Arbiter{};
    g.counters.Reset(); g.zero.Reset(); g.readback.Reset(); g.timestamps.Reset(); g.dummy_uint.Reset();
    g.dummy_rg.Reset(); g.dummy_r.Reset(); g.dummy_hist.Reset(); g.dummy_enc.Reset();
    g.root.Reset(); g.pso_encode.Reset(); g.pso_light.Reset(); g.pso_accept.Reset(); g.heap.Reset();
    g.programs = false;
    for (Outstanding& o : g.jobs) o = Outstanding{};
    for (auto& v : g.slot_j2) v = 0;
    g.j2_fence.Reset();
    g.ready.Reset(); g.done.Reset();
    g.ready_next = g.done_next = 1;
    g.queue.Reset(); g.device.Reset();
    g.available_known = false;
    g.latched = g.cannot = false;
    g.stats = Stats{};
    g.stats.enabled = g.enabled.load() ? 1u : 0u;
    set_reason(g.enabled.load() ? "Waiting for the first frame." : "Off.");
}

bool LeaveOthers(ID3D12Device* device, ID3D12CommandQueue* queue)
{
    if (g_lock_long.load(std::memory_order_acquire) || g_warming.load(std::memory_order_acquire)) return false;
    {
        std::unique_lock<std::mutex> lock(g.m, std::try_to_lock);
        if (!lock.owns_lock()) return false;
        if (!g.device || (g.device.Get() == device && g.queue.Get() == queue)) return true;
    }
    Shutdown();
    return true;
}

Stats GetStats()
{
    // While the working set is being made beside the game its lock is held for the whole set-up: a
    // reader on the game's thread (the menu, a log line) gets the last numbers instead of waiting.
    static std::mutex last_m;
    static Stats last;
    if (g_lock_long.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lk(last_m);
        Stats s = last;
        std::snprintf(s.reason, sizeof s.reason, "NVIDIA optical flow is being prepared beside the game.");
        return s;
    }
    std::lock_guard<std::mutex> lock(g.m);
    Stats s = g.stats;
    s.enabled = g.enabled.load() ? 1u : 0u;
    s.latched = g.latched ? 1u : 0u;
    s.cannot = g.latched && g.cannot ? 1u : 0u;
    std::snprintf(s.reason, sizeof s.reason, "%s", g.reason);
    { std::lock_guard<std::mutex> lk(last_m); last = s; }
    return s;
}

} // namespace na::j2::flow
