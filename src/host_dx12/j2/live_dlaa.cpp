#include "core/asked_for.hpp"
#include "host_dx12/j2/live_dlaa_parts.hpp"
#include "core/stall_watch.hpp"
#include "host_dx12/j2/late_overlays12.hpp"

namespace na::j2 {

namespace dlaa12 {
// Quality stability gate: consecutive deliverable frames required before DLSS is written.
// 0: DLSS is written whenever the route can; the gate then
// only counts misses (gate{drops}) so a drop-out is visible in the log.
uint32_t g_quality_warmup = 0;

LateInputCopy g_late_input_copy;

// Never destroyed: at process exit the observation hooks' own state may already
// be gone, and releasing D3D12 objects then would call into them.
State& g = *new State;

std::atomic<bool> g_render_small{false};

// I1.4: clears of the selected scene depth recorded since the last present (record time, any thread).
std::atomic<uint64_t> g_clear_watch{0};

std::atomic<uint32_t> g_depth_clears{0};
std::atomic<bool> g_early_open{false};

// Render-small: presents in a row shown stretched (no DLSS). A stretched frame shows the
// jittered picture as it is, so jitter stops after a few of them and resumes with DLSS.
std::atomic<uint32_t> g_small_stretch_streak{0};

std::atomic<ExecuteFn> g_forward{nullptr}; // the host's original ExecuteCommandLists (for PresentUpscale)

// P4-4 upscale target: set by Stage P / tests from any thread, read at recording.
std::mutex g_up_m;

UpscaleTarget g_up;
std::atomic<bool> g_native_bridge{false},g_native_reduced{false},g_native_discovery{false};
std::atomic<bool> g_screen_discovery_installed{false};

// A capture's frame record in a route without screen discovery (the inline route, a folded level):
// while set, the operation hook records the armed frame's ops and nothing else changes.
std::atomic<bool> g_capture_frame_record{false};

std::atomic<uint64_t> g_taa12_pass{0};      // the temporal pass's pipeline while there is something to do at it (0: nothing)
std::atomic<bool> g_taa12_met{false};       // there has been such a pass in this run: until then no draw asks about one (the marks
std::atomic<bool> g_taa12_early{false};     // DLAA may be asked for in a list recorded after the scene's: the scene's own recording is kept at its close
std::atomic<uint32_t> g_taa12_share{0};     // what taa12_ask answers from: the way | the game's shift is known << 8 | the picture is the pass's own << 9 | its cycle << 16
std::atomic<bool> g_taa12_foretold{false};  // the game's shift on the coming frame is known (core ShiftForecast)
std::atomic<bool> g_taa12_quiet{false};     // our own sample stays out of this frame: the game's is being measured
std::atomic<uint64_t> g_taa12_frame{0};     // g.frame, for the recording threads
NativeExtent g_native_extent; // under g_up_m
NativeBridgeCounters& g_nb=*new NativeBridgeCounters;
uint64_t g_full_scan_frame = ~uint64_t{0}; // under g.m: the frame whose camera needed a full search (find_camera_scan)
uint64_t g_camera_ticks = 0;                 // under g.m: time spent looking for the camera so far (QueryPerformanceCounter)

// ---- Debug view (the motion-vector audit) ---------------------------------
// Replaces the DLAA result with a picture of what DLAA was given, so it can be
// judged in the game: 1 motion (hue = direction, brightness = speed, 4 px = full;
// black = no motion), 2 fine motion (0.2 px = full: reveals sub-pixel false
// motion on a still camera), 3 depth (banded). White = non-finite motion (no direction
// hue is ever white; magenta is the right-and-up hue, which misled the first Anno read).
std::atomic<int> g_debug_view{0};

// Both DX12 routes keep disjoint descriptor slots on their shared device.
sharpen::Pass g_sharpen;

sharpen::Picture g_sharpen_stretched; // the finished picture of a frame DLSS did not upscale
FoldPass g_fold;
SceneBallot g_ballot;

// A failure that can pass by itself (motion vectors that could not be built once, a list that was
// rejected once) used to stop DLAA or upscaling until the game was restarted. Those stops are tried
// again after a wait that grows (core/door.hpp); after five it stays stopped until the player's switch or another size. Stops
// where the game's own drawing state could not be put back are NOT tried again: staying off is the
// safe answer there.
std::mutex g_latch_retry_m;

na::door::Door g_latch_retry;
bool g_latch_retryable = false;
std::atomic<uint64_t> g_ic_ticks[kIcCount]{}, g_ic_calls{0}, g_ic_deep{0}, g_ic_max{0};
} // namespace dlaa12

namespace {
// Projection window, read by the scissor hook on game recording threads (no g.m there).
std::atomic<bool> g_window_enabled{false};

std::atomic<bool> g_window_scissor{false};
std::atomic<bool> g_window_scissor_wanted{true}; // [j2] window_scissor (default on)
std::atomic<uint64_t> g_window_depth{0};
std::atomic<uint32_t> g_window_ew{0}, g_window_eh{0};
constexpr uint32_t kNativeHintOps=24;
void depth_feed_locked(UINT upto); // below, with the rest of the depth direction evidence

struct DebugPass {
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> heap;
    UINT inc = 0;
    bool tried = false, ok = false;
} g_dbg;

constexpr char kDebugHlsl[] = R"(
Texture2D<float2> t_mv : register(t0);
Texture2D<float> t_depth : register(t1);
RWTexture2D<float4> u_out : register(u0);
cbuffer C : register(b0) { uint mode; float scale; uint w; uint h; uint iw; uint ih; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= w || id.y >= h) return;
    uint2 p = id.xy * uint2(iw, ih) / uint2(w, h); // output pixel -> render pixel (P4-4)
    float3 c;
    if (mode == 3) {
        float d = t_depth[p];
        c = frac(d * float3(1.0, 16.0, 256.0));
    } else {
        float2 v = t_mv[p];
        if (any(isnan(v)) || any(isinf(v))) { c = float3(1, 1, 1); }
        else {
            float a = atan2(v.y, v.x) / 6.2831853;
            float3 hue = saturate(abs(frac(a + float3(0.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0) - 1.0);
            c = hue * saturate(length(v) * scale);
        }
    }
    u_out[id.xy] = float4(c, 1.0);
})";

bool debug_init()
{
    if (g_dbg.tried) return g_dbg.ok;
    g_dbg.tried = true;
    D3D12_DESCRIPTOR_RANGE r[2]{};
    r[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    r[0].NumDescriptors = 2;
    r[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    r[1].NumDescriptors = 1;
    r[1].OffsetInDescriptorsFromTableStart = 2;
    D3D12_ROOT_PARAMETER p[2]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[0].DescriptorTable.NumDescriptorRanges = 2;
    p[0].DescriptorTable.pDescriptorRanges = r;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants.Num32BitValues = 6;
    D3D12_ROOT_SIGNATURE_DESC rd{2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> sig, err, code;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
        FAILED(g.device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_dbg.root))))
        return false;
    if (FAILED(::na::shader_cache::Compile(kDebugHlsl, sizeof(kDebugHlsl) - 1, "j2_debug.hlsl", nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err)))
        return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g_dbg.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (FAILED(g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_dbg.pso)))) return false;
    // Slots 0..kRing-1: the in-frame DLAA evaluation; kRing..2*kRing-1: render-small's DLSS at Present.
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kRing * 2 * 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_dbg.heap)))) return false;
    g_dbg.inc = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g_dbg.ok = true;
    return true;
}

// ---- Jitter shift ----------
// DLSS is told a jitter the game's colour does not carry (our raster write never reaches the
// picture), so it moves the picture by the declared offset every frame: the shake. The colour
// DLSS gets is therefore resampled by that offset first (Catmull-Rom, 16 taps, render size), so
// the declared jitter and the colour agree and the output stands still. Depth and motion are
// unchanged (a sub-pixel shift of depth would invent values at silhouettes). [j2] jitter_shift:
// 1 on, -1 the opposite sign (if a run shows the sign is wrong), 0 off.
struct JitterShift {
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> heap; // kRing * 2 slots x (t0, u0)
    UINT inc = 0;
    na::door::Door door; // a set-up that failed is tried again (core/door.hpp)
    bool ok = false;
} g_jshift;

constexpr char kJitterShiftHlsl[] = R"(
Texture2D<float4> t_in : register(t0);
RWTexture2D<float4> u_out : register(u0);
SamplerState s_lin : register(s0);
cbuffer C : register(b0) { uint w; uint h; float jx; float jy; };
float4 tap(float2 uv) { return t_in.SampleLevel(s_lin, uv, 0); }
// Catmull-Rom with 9 bilinear fetches (the usual 16-tap reduction).
float4 catmull(float2 pos) {
    float2 c = floor(pos - 0.5) + 0.5, f = pos - c;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2, off12 = w2 / w12;
    float2 t0 = c - 1.0, t3 = c + 2.0, t12 = c + off12;
    float2 sz = float2(w, h);
    float4 r = 0;
    r += tap(float2(t0.x, t0.y) / sz) * w0.x * w0.y;  r += tap(float2(t12.x, t0.y) / sz) * w12.x * w0.y;  r += tap(float2(t3.x, t0.y) / sz) * w3.x * w0.y;
    r += tap(float2(t0.x, t12.y) / sz) * w0.x * w12.y; r += tap(float2(t12.x, t12.y) / sz) * w12.x * w12.y; r += tap(float2(t3.x, t12.y) / sz) * w3.x * w12.y;
    r += tap(float2(t0.x, t3.y) / sz) * w0.x * w3.y;  r += tap(float2(t12.x, t3.y) / sz) * w12.x * w3.y;  r += tap(float2(t3.x, t3.y) / sz) * w3.x * w3.y;
    return r;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= w || id.y >= h) return;
    const float2 pos = float2(id.xy) + 0.5 - float2(jx, jy); // DLSS: sample taken at centre - jitter
    float4 v = catmull(pos);
    const float4 n = t_in[id.xy];
    // Catmull-Rom can ring slightly: keep each channel inside the 3x3 range of the source.
    float4 mn = n, mx = n;
    [unroll] for (int j = -1; j <= 1; ++j) [unroll] for (int i = -1; i <= 1; ++i) {
        const float4 s = t_in[clamp(int2(id.xy) + int2(i, j), int2(0, 0), int2(w - 1, h - 1))];
        mn = min(mn, s); mx = max(mx, s);
    }
    u_out[id.xy] = clamp(v, mn, mx);
})";

bool jshift_init()
{
    if (g_jshift.ok) return true;
    if (!g_jshift.door.Try(GetTickCount64())) return false;
    D3D12_DESCRIPTOR_RANGE r[2]{};
    r[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    r[0].NumDescriptors = 1;
    r[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    r[1].NumDescriptors = 1;
    r[1].OffsetInDescriptorsFromTableStart = 1;
    D3D12_ROOT_PARAMETER p[2]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[0].DescriptorTable.NumDescriptorRanges = 2;
    p[0].DescriptorTable.pDescriptorRanges = r;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants.Num32BitValues = 4;
    D3D12_STATIC_SAMPLER_DESC ss{};
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.MaxLOD = D3D12_FLOAT32_MAX;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rd{2, p, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> sig, err, code;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
        FAILED(g.device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_jshift.root))))
        return false;
    if (FAILED(::na::shader_cache::Compile(kJitterShiftHlsl, sizeof(kJitterShiftHlsl) - 1, "j2_jitter_shift.hlsl", nullptr, nullptr, "main", "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err)))
        return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g_jshift.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (FAILED(g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_jshift.pso)))) return false;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kRing * 2 * 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_jshift.heap)))) return false;
    g_jshift.inc = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g_jshift.ok = true;
    g_jshift.door.Open();
    return true;
}

// Frame start: the mode this frame's scene draws are drawn for. Coarse shading, the larger jitter
// and the sharper texture bias are asked for only while folded frames are really being delivered,
// so a stopped or switched-off DLAA never leaves the game's own picture drawn in blocks.
void fold_advance(bool running)
{
    if (!g_fold.vrs_checked && g.device) {
        g_fold.vrs_checked = true;
        D3D12_FEATURE_DATA_D3D12_OPTIONS6 o6{};
        g_fold.vrs_ok = SUCCEEDED(g.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &o6, sizeof o6)) &&
                        o6.VariableShadingRateTier != D3D12_VARIABLE_SHADING_RATE_TIER_NOT_SUPPORTED;
        g_fold.st.shading.store(g_fold.vrs_ok ? 1u : 0u);
        na::eventlog::Emit("fold", "coarse shading %s on this graphics card (tier %d)", g_fold.vrs_ok ? "is available" : "is NOT available: Quality and Performance are refused (not faster than DLAA without it)",
                           static_cast<int>(o6.VariableShadingRateTier));
    }
    // Going back to DLAA is immediate at the evaluate (Handover::Begin), so the frame that carries it is
    // already drawn as a DLAA frame: build fb0d69cd drew it with the folded jitter and told DLAA 0.875.
    const bool back_to_dlaa = na::settings::Get().j2_fold_mode.load(std::memory_order_relaxed) == 0;
    const na::fold::Mode m = running && !Paused() && !back_to_dlaa ? g_fold.pass.hand.shown : na::fold::Mode::Off;
    g_fold.frame_mode = m;
    g_fold.spacing = na::fold::JitterSpacing(m, na::fold::ModeFrom(na::settings::Get().j2_fold_mode.load(std::memory_order_relaxed)));
    const uint32_t rate = g_fold.vrs_ok ? na::fold::ShadingRateFor(m) : 0u;
    if (rate != g_fold.rate_set) {
        na::observe::SetSceneCoarseShading(rate);
        g_fold.rate_set = rate;
        g_fold.rate_frame = g.frame;
        na::eventlog::Emit("fold", "block shading asked: rate=%u (0 none, 4 = 2x1, 5 = 2x2) from frame %llu", rate, static_cast<unsigned long long>(g.frame));
    }
    {   // The tester's jitter changes were not in the f98ae48c log: say every change here.
        static int last_on = -1; static int last_pattern = -1;
        const int on = g.jitter_on ? 1 : 0;
        const int pattern = static_cast<int>(na::settings::Get().j2_jitter_r2.load(std::memory_order_relaxed));
        if (on != last_on || pattern != last_pattern) {
            last_on = on; last_pattern = pattern;
            na::eventlog::Emit("fold", "jitter setting: on=%d pattern=%s level=%s", on, pattern ? "R2" : "Halton", na::fold::Name(m));
        }
    }
    // The LOD bias follows the level that is on screen (settings::LodBias: Quality -1.58, Performance -2.25
    // as totals, DLAA -1.00).
    const uint32_t small_level = SmallWindowLevel(); // DLSS runs at Present there: `running` says nothing about it
    const int extra = small_level ? int(small_level)
        : m == na::fold::Mode::Quality ? 1 : m == na::fold::Mode::Performance ? 2 : 0; // the level's number
    if (extra != g_fold.mip_extra) {
        g_fold.mip_extra = extra;
        na::settings::Get().j2_level_shown.store(static_cast<uint32_t>(extra), std::memory_order_relaxed);
        if (!Paused() && na::observe::GetMipLiveStats().enabled)
            na::observe::SetSamplerMipBiasLive(na::settings::LodBias(na::settings::Get()));
    }
}

na::door::Door& StartRetry() { static na::door::Door door; return door; } // DLSS's start; every caller holds g.m

bool ensure_device(ID3D12CommandQueue* q)
{
    if (g.device && g.queue.Get() == q) return true;
    if (g.device) { reason("The game draws its scene on another queue: DLAA follows when it stays there."); return false; }
    ComPtr<ID3D12Device> dev;
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&dev)))) return false;
    g.device = dev;
    g.queue = q;
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence)))) return false;
    const D3D12_COMMAND_LIST_TYPE type = q->GetDesc().Type;
    for (auto& s : g.slots) {
        if (FAILED(dev->CreateCommandAllocator(type, IID_PPV_ARGS(&s.alloc))) ||
            FAILED(dev->CreateCommandList(0, type, s.alloc.Get(), nullptr, IID_PPV_ARGS(&s.list))))
            return false;
        s.list->Close();
    }
    return true; // the motion passes are made together with DLSS: dlss_on
}

// The motion, game-motion and replay passes: shader compiles, 563 ms in the same first start.
struct MotionPasses {
    na::motion::gpu::Arbiter arbiter;
    na::j2::game_motion::Feed game_motion;
    na::j2::replay_motion::Pass replay;
    bool arbiter_ok = false, game_motion_ok = false, replay_ok = false;
    void Make(ID3D12Device* device, const char* where)
    {
        const uint64_t began = GetTickCount64();
        arbiter_ok = arbiter.Init(device, kRing);
        game_motion_ok = game_motion.Init(device, kRing);
        replay_ok = replay.Init(device);
        na::eventlog::Emit("first_setup", "api=dx12 the motion, game-motion and replay passes were made on %s in %llu ms (arbiter=%d game_motion=%d replay=%d)",
                           where, static_cast<unsigned long long>(GetTickCount64() - began), arbiter_ok ? 1 : 0, game_motion_ok ? 1 : 0, replay_ok ? 1 : 0);
    }
};

// NVIDIA's runtime takes over two seconds to start (2234 ms in a DirectX 12 game, Dec 22). As on DX11 (native_d3d11's
// first set-up) that happens on a thread of its own: the game goes on drawing, and until DLSS is there its frames are
// left as it drew them. `device` is only compared; everything but `state` is under g.m, except `passes`, which belongs
// to the start's own thread until `state` says Finished.
struct DlssStart {
    enum : int { Idle, Running, Finished, Abandoned }; // Abandoned: still running for a device the game let go of
    std::atomic<int> state{Idle};
    ID3D12Device* device = nullptr;
    bool retried = false; // this start is one the Referee still waits to hear about
    std::unique_ptr<MotionPasses> passes;
};

DlssStart& TheDlssStart() { static auto* s = new DlssStart; return *s; } // outlives a start still running at exit

// DLSS on J2's device (our own NGX instance, data in %TEMP%\NeuralAlias-ngx).
bool dlss_on()
{
    DlssStart& start = TheDlssStart();
    if (const int now = start.state.load(std::memory_order_acquire); now == DlssStart::Running || now == DlssStart::Abandoned) {
        reason("DLSS is starting beside the game; its frames are left as it drew them meanwhile.");
        return false;
    }
    wchar_t path[MAX_PATH] = {};
    const DWORD n = GetTempPathW(MAX_PATH, path);
    if (!n || n >= MAX_PATH - 20) { reason("No folder for DLSS data."); return false; }
    wcscat_s(path, L"NeuralAlias-ngx");
    CreateDirectoryW(path, nullptr);
    const uint64_t began = GetTickCount64();
    na::dlss::SetUpscalerWanted(na::upscaler::FromStored(na::settings::Get().j2_upscaler.load())); // DLSS | FSR 3.1, this game's stored choice
    // The same rule as on DX11 (core/door.hpp): a start that failed is made again after 5, 15 and
    // 60 seconds, 5 and 15 minutes, then it stays off. Before this the device was remembered as failed and never tried again.
    na::door::Door& start_retry = StartRetry();
    if (start.state.load(std::memory_order_acquire) == DlssStart::Finished && start.device != g.device.Get()) {
        start.passes.reset();
        start.state.store(DlssStart::Idle, std::memory_order_release); // it was for a device the game no longer uses
    }
    const uint64_t now_ms = GetTickCount64();
    bool retried = start.retried;
    if (start_retry.Shut() && start.state.load(std::memory_order_acquire) == DlssStart::Idle) {
        auto retry = start_retry;
        if (!retry.MayRun(now_ms, 0, &retried) ||
            !na::referee_ledger::BeginChange(na::referee::Control::StartRetry, 1, 1,
                "the failed start finished its wait and can be tried again")) return false;
        start_retry = retry;
        na::dlss::ForgetFailedStart();
        na::eventlog::Emit("first_setup", "api=dx12 DLSS did not start earlier; the start is made again (try %u)", start_retry.Tries());
    }
    const bool inline_start = na::first_setup::InlineForTests().load(std::memory_order_relaxed) || na::dlss::InlineForTests();
    if (!g.dlss_ready && !inline_start && start.state.load(std::memory_order_acquire) == DlssStart::Idle) {
        start.device = g.device.Get();
        start.retried = retried;
        start.passes.reset();
        start.state.store(DlssStart::Running, std::memory_order_release);
        try {
            if (!g.passes_made) start.passes = std::make_unique<MotionPasses>();
            std::thread([device = g.device, folder = std::wstring(path), passes = start.passes.get(),
                         working = std::make_shared<na::first_setup::Working>()] {
                na::dlss::BackgroundThreadInit(); // our own D3D12 work, never the game's
                if (passes) passes->Make(device.Get(), "a thread of their own");
                na::fg::HudPaste::Prepared(device.Get());
                auto& own = TheDlssStart();
                bool ok = false;
                if (own.state.load(std::memory_order_acquire) == DlssStart::Running) { // else the game let go of the device meanwhile
                    const uint64_t from = GetTickCount64();
                    ok = na::dlss::EnsureOn(device.Get(), folder.c_str());
                    na::eventlog::Emit("first_setup", "api=dx12 DLSS %s on its own thread in %llu ms; the game went on drawing", ok ? "started" : "did NOT start",
                                       static_cast<unsigned long long>(GetTickCount64() - from));
                }
                int running = DlssStart::Running;
                if (!own.state.compare_exchange_strong(running, DlssStart::Finished)) {
                    na::fg::HudPaste::Forget();
                    own.passes.reset(); // nothing of ours keeps a lost device alive, or stands in the way of the next one
                    if (ok) na::dlss::LetGoUnused(device.Get());
                    own.state.store(DlssStart::Idle, std::memory_order_release);
                }
            }).detach();
            reason("DLSS is starting beside the game; its frames are left as it drew them meanwhile.");
            return false;
        } catch (...) { /* no thread: started here, as before */ }
    }
    if (!g.passes_made) {
        // Not made beside the game (a test, or no thread to be had): made here.
        if (start.state.load(std::memory_order_acquire) != DlssStart::Finished || !start.passes) {
            start.passes = std::make_unique<MotionPasses>();
            start.passes->Make(g.device.Get(), "the game's thread");
        }
        g.arbiter = std::move(start.passes->arbiter); g.arbiter_ok = start.passes->arbiter_ok;
        g.game_motion = std::move(start.passes->game_motion); g.game_motion_ok = start.passes->game_motion_ok;
        g.replay = std::move(start.passes->replay); g.replay_ok = start.passes->replay_ok;
        g.passes_made = true;
    }
    start.passes.reset();
    // Started beside the game: this only takes the answer. Its device is already the bound one, or remembered as failed.
    const bool on = na::dlss::EnsureOn(g.device.Get(), path);
    start.state.store(DlssStart::Idle, std::memory_order_release);
    start.retried = false;
    if (on) start_retry.Open();
    else if (!start_retry.Shut()) start_retry.Fail(now_ms);
    {
        static int told = -1; // the Referee's ledger: DLSS start running or down
        if (retried || told != int(on)) {
            told = int(on);
            na::referee_ledger::Judge(na::referee::Control::StartRetry, true, on ? 0u : 1u, false, false);
        }
    }
    {
        static unsigned said = 0;
        const uint64_t ms = GetTickCount64() - began;
        if (said < 4 && (ms >= 20 || !on)) {
            ++said;
            na::eventlog::Emit("first_setup", "api=dx12 the game's thread waited %llu ms for DLSS to start (%s)", static_cast<unsigned long long>(ms), on ? "started" : "did NOT start");
        }
    }
    if (!on) { reason("DLSS did not start on this device (see DLSS details)."); return false; }
    g.dlss_ready = true;
    return true;
}

// Carry out the route selector's decision (under g.m): inline mode for the inline
// trigger, device + DLSS ready for it, and a history reset when the route changes.
void apply_route_locked(ID3D12CommandQueue* queue)
{
    const auto& d = g.router.Current();
    // Inline is armed only after at least one scene frame was observed under this
    // decision: the trigger matches the boundary learned from a completed frame, and
    // a list recorded before any frame closed has nothing to match (legacy timing).
    const bool native_recording = g.inl.valid && g.inl.history.native_delivery;
    g.inline_mode = native_recording || verified_native_reader() || g_native_reduced.load(std::memory_order_relaxed) ||
                    (d.route == na::j2::Route::Inline && d.scene_frames > 0);
    g.stats.inline_mode = g.inline_mode ? 1u : 0u;
    if (d.history_generation != g.route_gen_applied) {
        g.route_gen_applied = d.history_generation;
        if (d.history_generation > 1) ++g.stats.history_resets; // the first route is not a reset
        g.resume_reset = true;   // output of the old route must not feed the new one
        if (!native_recording && !g_native_reduced.load(std::memory_order_relaxed)) {
            if (g.inl.valid) na::capture::j2::Discard(g.inl.history.capture, true);
            g.inl.valid = false; g.inl_redirected = false; // an inline recording from the old route is not committed
        }
        g.waiting_scene = {};
        g.scene_batches_target = 0;
    }
    // Ready before the game RECORDS the next scene list (the inline trigger runs then).
    // Only from Execute (queue given): it runs inside a host-work scope, so NGX's own
    // submissions are not routed back into J2. From Present they would re-enter
    // Execute while g.m is held.
    if (queue && (d.route == na::j2::Route::Inline || g_native_discovery.load(std::memory_order_relaxed)) && !g.dlss_ready) {
        if (!g.device) ensure_device(queue);
        if (g.device) dlss_on();
    }
}

// Lists [fed, upto) of the batch being submitted become part of this frame's evidence. g.m held.
void depth_feed_locked(UINT upto)
{
    auto& b = g.depth_batch;
    if (upto > b.sums.size()) upto = static_cast<UINT>(b.sums.size());
    for (; b.fed < upto; ++b.fed) g.depth_dir.NoteSummed(b.sums[b.fed]);
}

// The batch has gone to the queue whole. What no hand-over cut off belongs to the frame as well,
// unless the frame's scene is already handed over. g.m held.
void depth_batch_close_locked()
{
    if (!g.depth_post_scene) depth_feed_locked(UINT_MAX);
    g.depth_batch = State::DepthBatch{};
}

// Execute, before anything is forwarded: read the depth facts of exactly the recordings in this
// batch. An inline hand-over recorded in one of them is being submitted with it: that list counts
// up to the hand-over only, and closes the frame's evidence. g.m held.
void depth_batch_open_locked(ID3D12CommandList* const* lists, UINT count, uint64_t selected_depth)
{
    depth_batch_close_locked();
    if (!g.depth_evidence || !selected_depth) return;
    if (g.depth_fed_id != selected_depth) { // another depth: what was gathered is not about it
        g.depth_dir.EndFrame();
        g.depth_fed_id = selected_depth;
    }
    auto& b = g.depth_batch;
    b.lists = lists;
    b.submission = g.stats.submissions;
    b.sums.reserve(count);
    UINT handed = 0; // one past the list that carries a submitted inline hand-over
    for (UINT i = 0; i < count; ++i) {
        na::native11::DepthEvidence e{};
        if (lists[i]) {
            if (!handed && g.inl.valid && g.inl.history.depth_inline && g.inl.history.depth_id == selected_depth &&
                lists[i] == g.inl.list && na::observe::ListRecording(lists[i]) == g.inl.rec) {
                e = g.inl.history.depth_prefix;
                handed = i + 1;
            } else e = depth_facts(na::observe::ListDepthWriteEvidence(lists[i], selected_depth));
        }
        b.sums.push_back(e);
    }
    if (handed && !g.depth_post_scene) {
        depth_feed_locked(handed);
        g.depth_post_scene = true;
    }
}

// Present: the frame's submitted evidence is complete. The rule advances once, on that. g.m held.
void depth_frame_end_locked()
{
    if (g.depth_evidence) {
        depth_batch_close_locked();
        if (g.depth_fed_id) g.depth_dir.Decide(g.depth_fed_id);
        g.depth_dir.EndFrame();
        g.stats.depth_flips = g.depth_dir.Flips();
    }
    g.depth_post_scene = false;
}

struct ReplayUse final : na::observe::ReplayUse {
    na::recordings::RecordingLease lease;
    bool Ready(ID3D12CommandQueue* queue) const override { return lease.Ready(queue); }
    bool Retired() const override { return lease.Retired(); }
    bool Completed() const override { return lease.Completed(); }
};

std::shared_ptr<na::observe::ReplayUse> retain_replay(ID3D12GraphicsCommandList* list)
{
    static const auto marker = std::make_shared<int>();
    auto lease = na::recordings::RetainRecording(list, marker);
    if (!lease) return {};
    auto use = std::make_shared<ReplayUse>();
    use->lease = std::move(lease);
    return use;
}

// Depth reads ([j2] depth_reads): only while viewport jitter is supplying the samples (with the game's own
// jitter, or none, the game's depth is what its lighting expects). Raster tracking lets the game's targets,
// viewports and scissors be handed back after the twin's one draw.
void update_depth_reads()
{
    const bool running = g.submitted_frame && g.frame <= g.submitted_frame + 2;
    const bool want = running && vpj_mode() && g.jitter_on && taa12_ours();
    static bool on = false;
    if (want && !on) na::observe::SetRasterStateTracking(true);

    on = want;
    uint64_t depth = 0, color = 0;
    na::observe::GetLiveSelection(&depth, &color);
    na::observe::HostWorkScope own;
    na::j2::depth_reads::Tick(g.queue.Get(), depth, want,
        na::referee_ledger::Permission(na::referee::Control::DepthCopy, 1));
    static uint64_t next_log = 0, logs = 0;
    if (want && g.frame >= next_log) {
        next_log = g.frame + (logs ? 600 : 120);
        ++logs;
        char line[640];
        na::j2::depth_reads::Format(line, sizeof line);
        na::eventlog::Emit("depth_reads", "%s", line);
    }
}

bool g_replay_on = false; // under g.m

// The next picture has begun before a Present: its draws are kept under its own number from here on.
void replay_picture() { if (g_replay_on) na::observe::SetDrawReplay(g.frame, retain_replay); }

void update_draw_replay()
{
    // Every route feeds it: DLAA inside the game's own list, and in our list put between the game's.
    // Matrix jitter would sit inside the clip positions (not removed yet), so it takes viewport jitter.
    const bool able = g.submitted_frame && g.frame <= g.submitted_frame + 2 && g.replay_ok && vpj_mode();
    // Replay decides for itself whether it runs (flow enough, nothing moving, frame rate at the floor).
    na::replay_auto::Frame(false, able, [] {
        na::observe::DrawReplayStats d{};
        na::observe::GetDrawReplayStats(&d);
        return na::replay_auto::Known{d.movers_on ? int64_t(d.movers) : -1, d.reports};
    });

    const bool replay = able && na::settings::Get().j2_draw_replay.load(std::memory_order_relaxed) != 0;
    static bool replay_on = false;
    if (replay_on != replay) {
        replay_on = replay;
        if (replay) na::observe::SetRasterStateTracking(true);
    }
    na::observe::SetDrawReplayBudget(na::settings::Get().j2_replay_budget.load(std::memory_order_relaxed));
    na::observe::SetDrawReplayMovers(na::settings::Get().j2_replay_movers.load(std::memory_order_relaxed) != 0);
    na::observe::SetDrawReplay(replay ? g.frame : 0, retain_replay);
    g_replay_on = replay;
    {   // Off for a few seconds: its buffers are given back (made again when replay is next on).
        static ULONGLONG off_since = 0;
        static bool released = true; // nothing is made before replay is first on
        if (replay) { off_since = 0; released = false; }
        else if (!released) {
            if (!off_since) off_since = GetTickCount64();
            else if (GetTickCount64() - off_since > 3000) released = na::observe::ReleaseDrawReplayBuffers();
        }
    }
    {
        static uint64_t next_log = 0, logs = 0;
        if (replay && g.frame >= next_log) {
            next_log = g.frame + (logs ? 600 : 120);
            ++logs;
            na::observe::DrawReplayStats d{};
            na::observe::GetDrawReplayStats(&d);
            const auto p = g.replay.GetStats();
            na::eventlog::Emit("draw_replay", "noted=%llu built=%llu build_failed=%llu replayed=%llu verts=%llu not_ready=%llu twin_queued=%llu building=%llu twin_failed=%llu no_recipe=%llu hash_mismatch=%llu untwinned=%llu topology=%llu stages=%llu overflow=%llu other_list=%llu taken=%llu take_unclaimed=%llu take_other_list=%llu take_sealed=%llu segments=%llu pending_segments=%llu pending_stamped=%llu stamps=%llu reuse_unretired=%llu slots=%llu gates{%s} | frames=%llu fed=%llu draws=%llu prev_draws=%llu exact=%llu by_shape=%llu unmatched=%llu raster_verts=%llu checked=%llu gpu_read=%llu gpu_nonzero=%llu gpu_samples=%llu gpu_last=%u last_draws=%u last_pairs=%u fed_now=%d",
                (unsigned long long)d.noted, (unsigned long long)d.built, (unsigned long long)d.build_failed, (unsigned long long)d.replayed,
                (unsigned long long)d.vertices, (unsigned long long)d.not_ready, (unsigned long long)d.twin_queued, (unsigned long long)d.twin_building,
                (unsigned long long)d.twin_failed, (unsigned long long)d.no_recipe, (unsigned long long)d.hash_mismatch, (unsigned long long)d.untwinned,
                (unsigned long long)d.topology, (unsigned long long)d.stages, (unsigned long long)d.overflow,
                (unsigned long long)d.other_list, (unsigned long long)d.taken, (unsigned long long)d.take_unclaimed,
                (unsigned long long)d.take_other_list, (unsigned long long)d.take_sealed,
                (unsigned long long)d.segments, (unsigned long long)d.pending_segments,
                (unsigned long long)d.pending_stamped, (unsigned long long)d.stamps, (unsigned long long)d.reuse_unretired, (unsigned long long)d.slots, d.gates,
                (unsigned long long)p.frames, (unsigned long long)p.fed, (unsigned long long)p.draws, (unsigned long long)p.prev_draws,
                (unsigned long long)p.matched_exact, (unsigned long long)p.matched_shape, (unsigned long long)p.unmatched, (unsigned long long)p.verts, (unsigned long long)p.checked,
                (unsigned long long)p.gpu_read, (unsigned long long)p.gpu_nonzero, (unsigned long long)p.gpu_samples, p.gpu_last,
                p.last_draws, p.last_pairs, g.replay_fed_frame && g.replay_fed_frame + 2 >= g.frame ? 1 : 0);
            g.replay.SayUnmatched("dx12");
            // The vertex budget: how many draws the sample left out, and why the rest were not replayed.
            na::eventlog::Emit("draw_replay_budget", "budget=%llu threshold=%u of 65536 not_sampled=%llu draw_too_large=%llu frame_full=%llu copies=%llu replayed=%llu verts=%llu",
                (unsigned long long)d.budget, d.budget_threshold, (unsigned long long)d.not_sampled, (unsigned long long)d.draw_too_large,
                (unsigned long long)d.frame_full, (unsigned long long)d.copies, (unsigned long long)d.replayed, (unsigned long long)d.vertices);
            // VARIANT: replay/movers-first (core/replay_movers.hpp). What a frame replays now (since the
            // last line), who it is spent on, and what the pass could compare its draws with.
            {
                static uint64_t last_frames = 0, last_verts = 0, last_mover = 0, last_probe = 0;
                const uint64_t frames = p.frames > last_frames ? p.frames - last_frames : 0;
                const auto per = [&](uint64_t now, uint64_t before) { return frames && now > before ? (now - before) / frames : 0ull; };
                na::eventlog::Emit("draw_replay_movers", "variant=replay/movers-first on=%d movers=%llu suspects=%llu promoted=%llu let_go=%llu "
                    "a_frame_now{verts=%llu mover_verts=%llu rotating_share_verts=%llu over %llu frames} mover_draws=%llu movers_left_out=%llu reports=%llu "
                    "compared_with{camera=%llu screen_fit=%llu nothing=%llu} read=%llu samples{seen=%llu apart=%llu}",
                    d.movers_on ? 1 : 0, (unsigned long long)d.movers, (unsigned long long)d.suspects, (unsigned long long)d.promoted, (unsigned long long)d.let_go,
                    (unsigned long long)per(d.vertices, last_verts), (unsigned long long)per(d.mover_verts, last_mover),
                    (unsigned long long)per(d.probe_verts, last_probe), (unsigned long long)frames,
                    (unsigned long long)d.mover_draws, (unsigned long long)d.movers_left_out, (unsigned long long)d.reports,
                    (unsigned long long)p.learn_camera, (unsigned long long)p.learn_screen, (unsigned long long)p.learn_none,
                    (unsigned long long)p.learn_read, (unsigned long long)p.learn_visible, (unsigned long long)p.learn_apart);
                last_frames = p.frames; last_verts = d.vertices; last_mover = d.mover_verts; last_probe = d.probe_verts;
            }
        }
    }
}

// Frame start: the sample this frame's scene draws get, only while DLAA (or upscaling) is
// producing frames, so a stopped DLAA never leaves the game's picture moving.
void vpj_advance()
{
    const bool running = !settings::ComparisonBaseline() && g.submitted_frame && g.frame <= g.submitted_frame + 2;
    fold_advance(running && g.w);
    if (!vpj_mode() || !g.jitter_on || !running || !g.w) {
        na::observe::SetStillMeshJitter(false);
        na::observe::SetSceneViewportJitter(0, 0.f, 0.f);
        return;
    }
    bool still_meshes = false;
    const neural_alias::JitterSample js = jitter_sample(++g.vpj_phase, jitter_phases());
    uint8_t amount = referee::normal_jitter;
    if (g.recovery_swapchain && !settings::Get().j2_debug_jitter.load(std::memory_order_relaxed) &&
        settings::Get().j2_viewport_jitter.load(std::memory_order_relaxed) >= 0 &&
        g.recovery.ToolInUse() == referee::RecoveryTool::None &&
        !g.placement_trial.Comparison().Active() && g.frame == g.submitted_frame + 1 &&
        taa12_ours()) { // no sample of ours: no amount of it to try
        const auto& route = g.router.Current();
        using Path = referee::shadow::Path;
        const auto path = route.route == Route::Inline ? Path::Inline :
                          route.route == Route::Between ? Path::Between : Path::None;
        uint64_t depth = 0, color = 0;
        na::observe::GetLiveSelection(&depth, &color);
        amount = referee::gpu::SceneJitterAmount(g.recovery_swapchain, path, color, depth,
                                                 route.history_generation, g.submitted_frame);
        // VARIANT: referee/sample-locked-dropout
        // The Referee's reaction to pixels that drop out on some samples: the meshes the fixed rule
        // left on the game's grid take the sample too, and the sample stays at full strength while
        // it tries or keeps that (a weaker sample would hide the dropouts it is checking for).
        still_meshes = referee::gpu::SceneStillMeshes(g.recovery_swapchain, path, color, depth,
            route.history_generation, g.submitted_frame);
        if (still_meshes) amount = referee::normal_jitter;
    }
    na::observe::SetStillMeshJitter(still_meshes);
    {   // VARIANT: jitter/scene-overlays | jitter/depth-tested-only: the Referee's overlay watch decides (on unless
        // dropouts followed the move); it reads the last frame's counts.
        static uint64_t moved_before = 0, left_before = 0;
        const auto vps = na::observe::GetViewportJitterStats();
        const uint64_t left = na::observe::UnjitteredSceneMeshes();
        referee::gpu::NoteSceneMeshes(referee::shadow::Path::Inline, g.frame - 1, vps.overlay_moved - moved_before, left - left_before);
        moved_before = vps.overlay_moved;
        left_before = left;
        const char* why = nullptr;
        const bool overlays = !g.recovery_swapchain || referee::gpu::SceneOverlays(g.recovery_swapchain, referee::shadow::Path::Inline, &why);
        na::observe::SetSceneOverlayJitter(overlays, why);
        // VARIANT: referee/coverage-trial: the draws left off the jitter since the last frame, by class, to the
        // Referee; its classes back to the producers.
        uint64_t left_by[na::referee::kLeftClasses];
        na::observe::LeftByClass(left_by);
        referee::gpu::NoteLeftByClass(referee::shadow::Path::Inline, left_by);
        const auto decision = referee::gpu::LastCoverageDecision(referee::shadow::Path::Inline);
        na::observe::SetCoverage(referee::gpu::CoverageMoveMask(referee::shadow::Path::Inline), decision.trial, decision.decisions,
                                 decision.cls, decision.kept, decision.harm);
    }
    auto& e = g.vpj[g.frame % 8];
    // A folded scene's sample covers a whole block, not one pixel (core/fold_shading.hpp).
    const auto fold_block = g_fold.spacing.block;
    const auto fold_pick = g_fold.spacing.pick;
    // VARIANT: jitter/ramp-after-restart: no offset on the first frame after a history restart, then back in steps.
    const float ramp = neural_alias::RestartJitterScale(g.since_restart + 1, settings::Get().j2_restart_ramp.load(std::memory_order_relaxed));
    if (ramp < 1.f) ++g.stats.restart_ramped;
    // No offset either while DLSS loads beside the game: those frames are shown as the game drew them, and would shake.
    const float strength = na::dlss::Loading() ? 0.f : (amount * .01f) * ramp;
    const auto own = taa12_own(g.frame, js.x_pixels * strength, js.y_pixels * strength); // beside the game's own
    e = {g.frame, static_cast<float>(own.px[0]) + na::fold::KeptPixelCentring(fold_block.x, fold_pick.x),
                  static_cast<float>(own.px[1]) + na::fold::KeptPixelCentring(fold_block.y, fold_pick.y), amount,
                  own.fills, {static_cast<float>(own.game[0]), static_cast<float>(own.game[1])}};
    // Exactly what the draws will carry, so the request and the drawn sample compare equal.
    e.x = std::round(e.x * na::observe::kSceneViewportJitterUnits) / na::observe::kSceneViewportJitterUnits;
    e.y = std::round(e.y * na::observe::kSceneViewportJitterUnits) / na::observe::kSceneViewportJitterUnits;
    // The viewport is widened by the largest offset this spacing can give (the first column and row stay drawn).
    na::observe::SetSceneViewportJitter(g.frame, e.x, e.y, na::fold::RasterBorder(g_fold.spacing) + static_cast<float>(na::taa::FillBorder(taa12_ask())));
    ++g.stats.vpj_frames;
}

// True when a retryable stop's wait is over (the caller clears the stop).
bool retryable_latch_due()
{
    std::lock_guard<std::mutex> lock(g_latch_retry_m);
    if (!g_latch_retryable) return false;
    bool retried = false;
    if (!g_latch_retry.MayRun(GetTickCount64(), 0, &retried)) return false;
    g_latch_retryable = false;
    na::eventlog::Emit("j2_session", "trying again after a stop (try %u)", g_latch_retry.Tries());
    return true;
}

void note_late_frame()
{
    static const char* const kMode[] = {"none", "class", "pair", "barrier", "boundary", "between", "between_entry", "known_ending"};
    static const char* const kWhere[] = {"?", "same_list", "later_list", "later_batch"};
    char one[200];
    const bool have = g.late_frame == g.frame;
    std::snprintf(one, sizeof one, "%llu:%s%s/op=%u/prod=%llu/ctx=%llu->late{%s pso=%llu depth=%u writes=%u} ",
        static_cast<unsigned long long>(GetTickCount64() / 100 % 100000000), kMode[g.fired_mode < 8 ? g.fired_mode : 0],
        g.fired_barrier_event ? "@barrier" : "", static_cast<unsigned>(g.fired_class.op),
        (unsigned long long)g.fired_producer, (unsigned long long)g.fired_context,
        have ? kWhere[g.late_where < 4 ? g.late_where : 0] : "?", have ? (unsigned long long)g.late_pso : 0ull,
        have && g.late_depth ? 1u : 0u, have ? g.late_writes : 0u);
    char merged[sizeof g.stats.late_detail];
    std::snprintf(merged, sizeof merged, "%s%s", one, g.stats.late_detail); // newest first, keep what fits
    std::memcpy(g.stats.late_detail, merged, sizeof merged);
    ++g.stats.late_frames;
}

// ---- A game that records its next picture before it shows this one (State::before) ----
// What belongs to one picture and is written while its lists are recorded. Everything learned from SUBMITTED work
// (frame_seq, frame_agg, insertion_frame, ...) is not here: until its Present, what is submitted is the picture's still to be shown.
template <class F> void each_of_picture(F&& f)
{
    auto& b = g.before;
    f(g.frame, b.frame); f(g.submitted_frame, b.submitted_frame); f(g.inl_frame, b.inl_frame);
    f(g.jit, b.jit);
    f(g.inline_sample_locked, b.inline_sample_locked); f(g.inline_camera_submitted, b.inline_camera_submitted);
    f(g.frame_handed_early, b.frame_handed_early);
    f(g.class_fired, b.class_fired); f(g.fired_barrier_event, b.fired_barrier_event); f(g.fired_mode, b.fired_mode);
    f(g.fired_class, b.fired_class); f(g.fired_producer, b.fired_producer); f(g.fired_context, b.fired_context);
    f(g.frame_rejects, b.frame_rejects); f(g.frame_handoff, b.frame_handoff);
    f(g.frame_owned_entries, b.frame_owned_entries); f(g.frame_trace_used, b.frame_trace_used);
    f(g.frame_reject_text, b.frame_reject_text); f(g.handoff_reader, b.handoff_reader); f(g.frame_trace, b.frame_trace);
}

// The picture still to be shown in the place of the one being drawn, or back. g.m held; never left swapped when it is let go.
void swap_picture()
{
    each_of_picture([](auto& now, auto& kept) { std::swap(now, kept); });
    g.before.depth_clears = g_depth_clears.exchange(g.before.depth_clears, std::memory_order_relaxed);
}

// The next picture takes its number: nothing of the one before is left in what its recording writes.
void begin_picture()
{
    ++g.frame;
    g_taa12_frame.store(g.frame, std::memory_order_relaxed);
    vpj_advance();
    g.jit.valid = false; // J1: the next camera block starts a new jitter sample
    g.inline_sample_locked = false;
    g.inline_camera_submitted = false;
    g.stats.inline_frame_rejects = g.frame_rejects;
    g.frame_rejects = 0;
    g.frame_reject_text[0] = 0;
    g.frame_handed_early = false;
    g.prev_owned_entries = g.frame_owned_entries;
    g.frame_owned_entries = 0;
    g.frame_handoff = 0;
    g.handoff_reader[0] = 0;
    g.frame_trace[0] = 0;
    g.frame_trace_used = 0;
}

// The current picture's DLSS is with the graphics card and its scene is drawn from the beginning again: that is the next
// picture. Left alone where a part still counts by Presents only (the corner window, the native upscale step, the place of
// the game's own TAA, a running comparison of two hand-over points). g.m held.
bool begin_early()
{
    if (!g.early.Open() || g.before.waiting || !g.inline_mode || g.submitted_frame != g.frame || g.inl.valid || g.latched ||
        !g.device || Paused() || !g.enabled.load(std::memory_order_relaxed) || settings::ComparisonBaseline() ||
        g_window_enabled.load(std::memory_order_relaxed) || g.win.engaged || g_native_reduced.load(std::memory_order_relaxed) ||
        verified_native_reader() || taa12_way() != na::taa::Way::None || g.placement_trial.OwnsComparison() ||
        !g.clock.SceneStarts())
        return false;
    each_of_picture([](auto& now, auto& kept) {
        if constexpr (std::is_array_v<std::remove_reference_t<decltype(now)>>) std::copy(std::begin(now), std::end(now), std::begin(kept));
        else kept = now;
    });
    const uint32_t clears = g_depth_clears.exchange(1, std::memory_order_relaxed); // the last one was the next picture's
    g.before.depth_clears = clears ? clears - 1 : 0;
    g.before.waiting = true;
    g.class_fired = g.fired_barrier_event = false;
    g.fired_mode = 0;
    begin_picture();
    replay_picture();
    return true;
}

// g.m for one submission of the game's. While the next picture is only being recorded, what is submitted belongs to the
// one still to be shown, and is worked on under its number; the recording threads never see that (swapped back at each unlock).
class SubmissionLock {
public:
    SubmissionLock(std::mutex& m, UINT count, ID3D12CommandList* const* lists) : lock_(m)
    {
        if (!g.before.waiting) return;
        bool next = false; // the list that holds the next picture's DLSS
        for (UINT i = 0; i < count && !next; ++i)
            next = lists[i] && g.inl.valid && g.inl.frame == g.frame && lists[i] == g.inl.list && na::observe::ListRecording(lists[i]) == g.inl.rec;
        if (next) { ++g.early_given; g.early.Mistake(); return; }
        picture_ = g.before.frame;
        in();
    }
    ~SubmissionLock() { if (lock_.owns_lock()) out(); }
    SubmissionLock(const SubmissionLock&) = delete;
    SubmissionLock& operator=(const SubmissionLock&) = delete;
    void lock() { lock_.lock(); in(); }
    void unlock() { out(); lock_.unlock(); }

private:
    void in() { if (picture_ && g.before.waiting && g.before.frame == picture_) { swap_picture(); swapped_ = true; } }
    void out() { if (swapped_ && g.before.waiting) swap_picture(); swapped_ = false; }
    std::unique_lock<std::mutex> lock_;
    uint64_t picture_ = 0; // 0: the picture being drawn
    bool swapped_ = false;
};

struct InlineCostBind { InlineCost* prev; explicit InlineCostBind(InlineCost* c) : prev(t_ic) { t_ic = c; } ~InlineCostBind() { t_ic = prev; } };

// Inline insertion runs before the actual operation. Completed submitted frames
// teach a terminal post-entry PSO/root even when its colour SRV is unresolved.
// The original boundary matcher remains the warm-up path. Host commands restore
// the game's state before forwarding the real operation; nothing runs at Close.
void on_table_bind_impl(ID3D12GraphicsCommandList* l, const na_object_id* srvs, uint32_t n, bool compute,
                        const na::j2::InsertionEvent* entry=nullptr)
{
    InlineCost ic;
    const InlineCostBind bind_ic(&ic);
    if (!na::settings::EffectsReady() || !g.enabled.load(std::memory_order_relaxed) || Paused()) return;
    uint64_t depth_id = 0, color_id = 0;
    bool requires_screen = false;
    na::observe::GetLiveSelection(&depth_id, &color_id, &requires_screen);
    if (requires_screen || !color_id || !depth_id) return;
    bool hit = false;
    for (uint32_t i = 0; i < n && !hit; ++i) hit = srvs[i] == color_id;
    if (!hit) return;
    if(g_native_reduced.load(std::memory_order_relaxed)) {
        // The observer already proved this actual operation reads the selected
        // scene. The reconstruction lane will inspect its exact destination.
        t_native_hint=l;t_native_color=color_id;t_native_depth=depth_id;
        t_native_recording=na::observe::ListRecording(l);t_native_budget=kNativeHintOps;

        g_nb.hints.fetch_add(1,std::memory_order_relaxed);return;
    }
    const na::observe::HostWorkScope host; // our commands in the game's list are not the game's
    ic.mark(kIcLock);
    std::lock_guard<std::mutex> lock(g.m);
    ic.mark(kIcQuery);
    if (!g.inline_mode || g.latched || !g.device || verified_native_reader()) return;
    if (g.placement_trial.UsesCandidate() && g.router.Mode() == RouteMode::Auto &&
        !window_now() && !window_frame_now() &&
        settings::Get().referee_enabled.load(std::memory_order_relaxed) &&
        g.placement_trial.Matches({color_id, depth_id, g.router.Current().history_generation,
                                   na::observe::LiveSelectionVersion(), g.placement_lighting}))
        return; // the candidate records only an independent host command list
    // The existing MSAA-depth path changes raster state which this restore does
    // not replay. Keep it at its original boundary, as for resolved consumers.
    if(entry && g.depth_samples>1)return;

    const auto live = entry ? na::j2::LiveConsumer{} : na::observe::ListLiveConsumer(l, color_id);
    const bool entry_ready = !entry && g.depth_samples <= 1 && g.entries.Ready() && live.op != na::j2::Op::CopyRead;
    // Keep barriers and later reads on the cheap return path. Only a first
    // actual reader needs the boundary and qualification work below.
    if (entry_ready && (!live.valid || !live.after_write || live.since_write != 1)) return;
    if (!na::observe::ListRendersTo(l, color_id, depth_id)) return; // the scene was not drawn in this recording
    const uint64_t rec = na::observe::ListRecording(l);
    if (!rec) return;
    uint32_t csub = 0, dsub = 0, cst = 0;
    if (!na::observe::ListSceneSubresource(l, color_id, depth_id, &csub, &dsub)) return;
    na_object_id cur_rt = 0, cur_ds = 0;
    na::observe::ListCurrentTargets(l, &cur_rt, &cur_ds);
    const bool reading = compute || cur_rt != color_id ||
                         (na::observe::ListLastStateSub(l, color_id, csub, &cst) && !(cst & D3D12_RESOURCE_STATE_RENDER_TARGET));
    if (!reading) { if (entry) ft(" i%llu:notread", (unsigned long long)na::observe::IdOf(l)); return; }
    ++g.stats.inline_candidates;
    // The next picture's scene began while this one's DLSS was still on its way to the graphics card. It is there now.
    if (g.next_cleared == g.frame && begin_early()) ++g.early_at_reader;
    if (g.inl_frame == g.frame || g.submitted_frame == g.frame) { // either placement path already owns this frame
        if (entry && g.submitted_frame == g.frame) ++g.frame_owned_entries; // recorded after that DLSS reached the queue
        if (entry) ft(" i%llu:own%c", (unsigned long long)na::observe::IdOf(l), g.submitted_frame == g.frame ? 's' : 'i');
        bool known = false;
        for (const auto& r : g.refused_readers) known = known || (r.list == l && r.rec == rec);
        if (!known) g.refused_readers[g.refused_next++ % 4] = {l, rec, g.frame, g.submitted_frame == g.frame};
        return;
    }
    ic.mark(kIcMatch);
    const auto current = na::observe::ListInsertionDecision(l, color_id);
    const auto& learned = g.insertion_learned;
    const auto* selected_boundary = &learned;
    // Role-class trigger (placement design): at the ACTUAL consumer (draw/dispatch/copy),
    // fire when its class is accepted by the profile. A class known to be a temporary
    // reader blocks the boundary matcher too (a fact from earlier frames). Otherwise the
    // boundary matcher below decides exactly as before, so coverage never drops below it.
    enum : uint32_t { kByClass = 1, kByPair = 2, kByBarrier = 3, kByLegacy = 4, kByEntry=6 };
    uint32_t matched_mode = kByLegacy;
    bool by_class = false;
    na::j2::ClassKey live_class;
    uint64_t live_producer = 0, live_context = 0;
    bool fired_at_barrier = false; // the event being judged is a barrier (whichever trigger fires)
    if(entry) {
        using V=na::j2::PostEntryProfile::Verdict;
        const auto verdict=g.entries.Judge(*entry);
        ft(" i%llu:%c%u", (unsigned long long)na::observe::IdOf(l),
           verdict==V::Accepted?'A':verdict==V::Middle?'M':verdict==V::Learning?'L':'U', unsigned(entry->context));
        if(verdict==V::Accepted){by_class=true;matched_mode=kByEntry;if(g.entries.AcceptedByContext(*entry))++g.stats.entry_ctx_matched;}
        else {
            const char* why=verdict==V::Unknown?"new_or_unidentified":verdict==V::Learning?"learning":"seen_mid_scene";
            if(verdict==V::Unknown)++g.stats.entry_unknown;
            else if(verdict==V::Learning)++g.stats.entry_learning;
            else ++g.stats.entry_middle;
            // Prefer a new/learning key over ordinary intermediate entries in
            // the bounded last-miss packet. No change to admission or learning.
            if(!g.frame_rejects || verdict!=V::Middle)
                std::snprintf(g.frame_reject_text,sizeof g.frame_reject_text,
                    "entry=%s pso=%llu root=%llu dst=%llu kind=%u recording=%llu op=%llu barrier=%u",
                    why,(unsigned long long)entry->pipeline,(unsigned long long)entry->root,
                    (unsigned long long)entry->destination,static_cast<unsigned>(entry->op),
                    (unsigned long long)entry->recording,(unsigned long long)entry->operation,entry->barrier);
            ++g.frame_rejects;
            // A consumer may be intermediate in one recording and terminal
            // in another. Use the exact boundary that matched, including a
            // previously delivered shape when the preceding frame differed.
            const auto* matched = na::j2::FindBoundary(learned, g.delivered_shapes,
                g.delivered_shape_count, color_id, depth_id, current);
            if (!matched || g.inl.valid) {
                // Name the first failing check (same order as the boundary matcher below).
                uint32_t f=8;
                if(!learned.decision.final_candidate||!learned.color)f=0;
                else if(learned.color!=color_id||learned.depth!=depth_id)f=1;
                else if(learned.decision.final_transition&&learned.decision.boundary_writer){
                    if(current.boundary_writer!=learned.decision.boundary_writer)f=2;
                    else if(current.writer_occurrence!=learned.decision.writer_occurrence)f=3;}
                else if(learned.decision.final_transition){if(current.final_transition!=learned.decision.final_transition)f=4;}
                else if(current.candidates!=learned.decision.final_candidate)f=5;
                if(f==8&&current.destination!=learned.decision.destination)f=6;
                if(f==8&&current.pipeline!=learned.decision.pipeline)f=7;
                ++g.stats.rescue_fail[f];
                std::snprintf(g.stats.rescue_note,sizeof g.stats.rescue_note,
                    "fail=%u learned{writer=%llu occ=%u tr=%u cand=%u dst=%llu pso=%llu} actual{writer=%llu occ=%u tr=%u cand=%u writes=%u dst=%llu pso=%llu} entry{pso=%llu op=%u}",
                    f,(unsigned long long)learned.decision.boundary_writer,learned.decision.writer_occurrence,learned.decision.final_transition,
                    learned.decision.final_candidate,(unsigned long long)learned.decision.destination,(unsigned long long)learned.decision.pipeline,
                    (unsigned long long)current.boundary_writer,current.writer_occurrence,current.final_transition,current.candidates,current.writes,
                    (unsigned long long)current.destination,(unsigned long long)current.pipeline,(unsigned long long)entry->pipeline,static_cast<unsigned>(entry->op));
                return;
            }
            selected_boundary = matched;
            ++g.stats.entry_rescued;
            if (matched != &learned) {
                ++g.stats.entry_rescued_memory;
                if (matched->decision.boundary_writer != learned.decision.boundary_writer)
                    ++g.stats.entry_rescued_writer;
            }
        }
    } else {
        // Once the entry profile is ready, keep barriers out. A later real
        // shader read can still recover the frame when a preceding operation
        // claimed the entry, provided the actual reader was qualified.
        // An MSAA depth resolve draws (render target, viewport, topology), which the state
        // restore does not cover: graphics consumers with MSAA depth stay on the boundary matcher.
        const bool raster_safe = live.op != na::j2::Op::GraphicsRead || g.depth_samples <= 1;
        if (live.barrier && live.after_write) {
            // Qualified scene-ending pattern: the drawing pipeline of the last write before
            // this barrier, plus (when that pipeline also appears mid-scene) the class of
            // the latest consumer earlier in this recording. Accepted -> fire here (boundary
            // matcher timing); known mid-scene -> veto; seen in both roles and not separated
            // by the context -> the boundary matcher is NOT allowed to fire here either; a
            // qualified consumer later in this recording may still take the frame.
            live_class.op = na::j2::Op::Barrier;
            live_producer = live.producer_pso;
            live_context = live.has_prior && g.scene_w ? na::j2::ClassHash(na::j2::MakeClass(live.prior, g.scene_w, g.scene_h)) : 0;
            fired_at_barrier = true;
            using V = na::j2::ConsumerProfile::Verdict;
            const V v = g.profile.Judge(live_class, live_producer, live_context);
            if (v == V::Rejected) { ++g.stats.barrier_vetoes; return; }
            // Ambiguous (the pattern was seen both mid-scene and at completion, and the
            // context does not separate them): the boundary matcher below is the
            // distinguishing check: it fires only when the writer pipeline, its
            // occurrence, destination and pipeline all equal the learned boundary. A
            // wrong fire is still a contradiction that demotes this pattern
            // (fired_at_barrier). An ambiguous pattern is not completion proof;
            // the between-list consumer path can also recover a missed boundary.
            if (v == V::Ambiguous) ++g.stats.barrier_ambiguous_skips;
            if (v == V::AcceptedWithProducer || v == V::AcceptedQualified) { by_class = true; matched_mode = kByBarrier; }
        } else if (live.valid && live.after_write && raster_safe && g.scene_w) {
            live_class = na::j2::MakeClass(live.raw, g.scene_w, g.scene_h);
            live_producer = live.producer_pso;
            using V = na::j2::ConsumerProfile::Verdict;
            const V v = g.profile.Judge(live_class, live_producer);
            if (v == V::Rejected) { ++g.stats.class_rejected_skips; return; }
            if (entry_ready && v != V::Accepted && v != V::AcceptedWithProducer) return;
            if (v == V::Accepted || v == V::AcceptedWithProducer) {
                by_class = true;
                matched_mode = v == V::Accepted ? kByClass : kByPair;
            } else {
                std::snprintf(g.stats.class_note, sizeof g.stats.class_note,
                    "%s class{op=%u root=%llu size=%u/%u fmt=%u srvs=%u/%u} producer=%llu",
                    v == V::Ambiguous ? "ambiguous" : "unknown", static_cast<unsigned>(live_class.op),
                    (unsigned long long)live_class.root, live_class.w_class, live_class.h_class, live_class.fmt,
                    live_class.color_srvs, live_class.view_srvs, (unsigned long long)live_producer);
            }
        }
    }
    if (by_class) {
        if (g.inl.valid) {
            ++g.stats.inline_waited;
            ++g.stats.inline_rejects[Stats::kRejPending];
            if (!g.frame_rejects++)
                std::snprintf(g.frame_reject_text, sizeof g.frame_reject_text, "class trigger: previous recording not submitted");
            return;
        }
        g.stats.inline_target = learned.decision.final_candidate;
    } else {
    const auto& boundary = *selected_boundary;
    // Optional passes change the absolute transition ordinal. Match the producer
    // of the learned final scene boundary, retaining an occurrence only among
    // boundaries from that same producer (not unrelated intermediate reads).
    // Same predicates as before, evaluated one by one so a rejection names its cause.
    using S = Stats;
    uint32_t rej = S::kRejCount;
    if (!boundary.decision.final_candidate || !boundary.color) rej = S::kRejNoLearned;
    else if (boundary.color != color_id || boundary.depth != depth_id) rej = S::kRejResource;
    else if (boundary.decision.final_transition && boundary.decision.boundary_writer) {
        if (current.boundary_writer != boundary.decision.boundary_writer) rej = S::kRejWriter;
        else if (current.writer_occurrence != boundary.decision.writer_occurrence) rej = S::kRejOccurrence;
    } else if (boundary.decision.final_transition) {
        if (current.final_transition != boundary.decision.final_transition) rej = S::kRejTransition;
    } else if (current.candidates != boundary.decision.final_candidate) rej = S::kRejCandidate;
    if (rej == S::kRejCount && current.destination != boundary.decision.destination) rej = S::kRejDestination;
    if (rej == S::kRejCount && current.pipeline != boundary.decision.pipeline) rej = S::kRejPipeline;
    if (rej == S::kRejCount) g.stats.inline_target = boundary.decision.final_candidate;
    if (rej == S::kRejCount && (g.inl_frame == g.frame || g.inl.valid)) {
        // Already inserted this frame (normal for later candidates) or the previous
        // recording was never submitted (a real stall): only the latter is a rejection.
        if (g.inl.valid && g.inl_frame != g.frame) rej = S::kRejPending;
        else return;
    }
    if (rej != S::kRejCount) {
        ++g.stats.inline_waited;
        ++g.stats.inline_rejects[rej];
        if (!g.frame_rejects++) {
            static const char* kWhy[] = {"no learned boundary", "different scene colour/depth", "different boundary writer",
                                         "different writer occurrence", "different transition ordinal", "different candidate ordinal",
                                         "different consumer destination", "different consumer pipeline", "previous recording not submitted"};
            std::snprintf(g.frame_reject_text, sizeof g.frame_reject_text,
                "reject=%s learned{writer=%llu occ=%u tr=%u cand=%u dst=%llu pso=%llu} actual{writer=%llu occ=%u tr=%u cand=%u dst=%llu pso=%llu}",
                kWhy[rej], (unsigned long long)boundary.decision.boundary_writer, boundary.decision.writer_occurrence,
                boundary.decision.final_transition, boundary.decision.final_candidate, (unsigned long long)boundary.decision.destination,
                (unsigned long long)boundary.decision.pipeline, (unsigned long long)current.boundary_writer, current.writer_occurrence,
                current.final_transition, current.candidates, (unsigned long long)current.destination, (unsigned long long)current.pipeline);
        }
        return;
    }
    } // legacy boundary matcher
    ic.mark(kIcRecord);
    if (!na::observe::ListStateRestorable(l)) {
        // The reader is inside a render pass (no copies or dispatches there): from the next frame, the scene goes to DLAA
        // right before that pass begins (handover_before_pass), while the pass keeps reading the scene first.
        na_object_id pass_rt = 0, pass_ds = 0;
        if (!na::observe::ListHostCopyAllowed(l) && na::observe::ListCurrentTargets(l, &pass_rt, &pass_ds) && pass_rt) {
            auto& pr = g.pass_readers;
            if (pr.color != color_id || pr.depth != depth_id) pr = {color_id, depth_id, {}, 0};
            bool known = false;
            for (uint32_t i = 0; i < pr.n; ++i) known = known || pr.rt[i] == uint64_t(pass_rt);
            if (!known) {
                pr.rt[pr.n < 4 ? pr.n : 0] = uint64_t(pass_rt);
                if (pr.n < 4) ++pr.n;
                na::eventlog::Emit("j2_pass_handover", "frame=%llu learned pass_rt=%llu: the scene's first reader is inside a render pass",
                                   static_cast<unsigned long long>(g.frame), static_cast<unsigned long long>(pass_rt));
            }
        }
        ++g.stats.inline_refused;
        reason("The scene list's state cannot be restored after DLAA here (a bundle ran, or inside a render pass); left untouched.");
        return;
    }
    ID3D12CommandList* one[1] = {l};
    // The depth/earlier scene batches must already have established this frame's
    // raster sample. Apply that SAME sample to camera copies in this recording
    // before reading its camera and recording motion/NGX parameters.
    // Recording can precede ALL camera submissions. In that order establish the
    // sample here; Execute patches the earlier recorded pre-pass to this same
    // sample before forwarding it. Do not start late after an unpatched camera
    // batch has already been forwarded to the GPU.
    if ((g.jit.valid && g.jit.applied) || !g.inline_camera_submitted) jitter_batch(one, 1);
    else g.jit.valid = false;
    g.inline_sample_locked = true;
    PendingHistory pending;
    ID3D12GraphicsCommandList* out = nullptr;
    bool touched = false;
    const uint32_t slot = g.slot;
    g.capture_entry=entry?*entry:na::j2::InsertionEvent{};
    pending.referee_boundary = na::j2::BoundarySignature(current);
    bool ok = record(one, 0, depth_id, color_id, &out, pending, l, &touched);
    if (!ok && window_frame_now()) { // projection window: never leave the clipped corner on screen
        na::capture::j2::Discard(pending.capture, true);
        pending = PendingHistory{};
        ok = record(one, 0, depth_id, color_id, &out, pending, l, &touched, nullptr, 0, nullptr, false, true);
        if (ok) ++g.stats.window_repeat_fallbacks;
    }
    g.capture_entry={};
    ic.mark(kIcAfter);
    if (touched && !na::observe::RestoreListState(l)) {
        // Checked as restorable above; this cannot normally happen. Stop for the session.
        g.latched = true;
        na::capture::j2::Discard(pending.capture, true);
        reason("Stopped: the game's list state could not be restored after inline DLAA.");
        return;
    }
    if (!ok) { ++g.stats.inline_record_failed; na::capture::j2::Discard(pending.capture, true); return; } // the game's list still runs our copies
    g.slot = (g.slot + 1) % kRing;
    g.inl.list = l;
    g.inl.rec = rec;
    g.inl.frame = g.frame;
    g.inl.slot = slot;
    g.inl.writes = current.writes;
    g.inl.color = color_id;
    g.inl.history = pending;
    g.inl.boundary = {color_id, depth_id, current};
    g.inl.valid = true;
    g.inl_frame = g.frame;
    ++g.stats.inline_recorded;
    ft("+REC");
    if(matched_mode==kByEntry)++g.stats.entry_matched;
    else if (matched_mode == kByClass) ++g.stats.class_matched;
    else if (matched_mode == kByPair) ++g.stats.class_pair_matched;
    else if (matched_mode == kByBarrier) ++g.stats.barrier_matched;
    else ++g.stats.legacy_matched;
    // Remember what placed this frame's DLAA, so a later scene write demotes exactly that
    // pattern/class - including a boundary-matcher placement at a barrier.
    g.class_fired = matched_mode!=kByEntry && (by_class || fired_at_barrier);
    g.fired_mode = matched_mode;
    g.fired_barrier_event = fired_at_barrier;
    g.fired_class = live_class;
    g.fired_producer = live_producer;
    g.fired_context = live_context;
}

void on_table_bind(ID3D12GraphicsCommandList* l,const na_object_id* srvs,uint32_t n,bool compute) {
    on_table_bind_impl(l,srvs,n,compute);
}

void on_entry(ID3D12GraphicsCommandList* l,const na::j2::InsertionEvent& entry) {
    const bool compute=entry.op==na::j2::Op::ComputeEntry || entry.op==na::j2::Op::IndirectComputeEntry;
    on_table_bind_impl(l,&entry.resource,1,compute,&entry);
}

const char* handoff_words(uint32_t bits, char* out, size_t cap)
{
    static const char* const kWord[] = {"untraced_list_dropped_scene", "scene_saved", "reader_in_writer_list", "unlearned_entry_read_first",
                                        "accepted_reader_without_scene", "record_failed", "recorded", "reader_class_not_accepted",
                                        "stale_scene_discarded", "blocked_inline_pending", "blocked_frame_already_has_dlss", "blocked_other",
                                        "unlearned_entry_after_final_write", "recorded_before_previous_present_that_frame_had_dlss",
                                        "recorded_before_previous_present_inline_was_pending"};
    size_t used = 0;
    if (cap) out[0] = 0;
    for (uint32_t i = 0; i < sizeof kWord / sizeof kWord[0]; ++i) {
        if (!(bits & (1u << i))) continue;
        const int n = std::snprintf(out + used, cap - used, "%s%s", used ? "+" : "", kWord[i]);
        if (n <= 0 || static_cast<size_t>(n) >= cap - used) break;
        used += static_cast<size_t>(n);
    }
    if (!used && cap) std::snprintf(out, cap, "none");
    return out;
}

static std::atomic<ComparisonPhase> comparison_phase{ComparisonPhase::Idle};

struct GameSharpening {
    ComPtr<ID3D12Device> device;
    D3D12_RESOURCE_DESC desc{};
    sharpen::Pass pass;
    struct Slot {
        ComPtr<ID3D12Resource> scratch;
        na::recordings::RecordingLease use;
    };
    std::array<Slot, 3> slots;
    enum class Status { Preparing, Ready, Unavailable };
    std::atomic<Status> status{Status::Preparing};
};

// Projection window engagement, once per present under g.m. Game command lists are
// recorded before the frame they belong to is submitted, so the two switches are ordered:
// a windowed frame without the scissor only costs more GPU time, while a scissored frame
// without the window would lose its picture outside the corner. So the scissor starts
// three frames after windowing starts, and stops three frames before windowing stops.
void update_window(bool executed)
{
    auto& w = g.win;
    constexpr uint64_t kLag = 3;
    const auto stop = [&](const char* why, uint64_t hold) {
        if (!w.engaged || w.drain_until) return;
        std::snprintf(g.stats.window_note, sizeof g.stats.window_note, "%s", why);
        w.drain_until = g.frame + kLag; // windowing continues while scissored recordings drain
        w.hold_until = g.frame + kLag + hold;
        w.scissor_from = UINT64_MAX;
    };
    w.streak = executed ? w.streak + 1 : 0;
    const int mode = static_cast<int>(na::settings::Get().j2_scale_mode.load());
    const double f = mode > 0 && mode <= 4 ? na::scale::FractionForMode(mode) : 1.0;
    const bool wanted = g_window_enabled.load() && f < 1.0 && !Paused() && !g.latched && g.w && g.h && g.jitter_on;
    if (w.engaged && w.last_frame == g.frame) { // a windowed frame is presenting now
        ++w.recent_frames;
        if (!executed) { ++w.recent_missed; ++g.stats.window_missed; }
        if (w.recent_frames >= 300) w.recent_frames = w.recent_missed = w.recent_repeated = 0;
        // No automatic drop to DLAA: an on/off cycle (cf65722: 8 engagements in
        // two minutes) is worse than a repeated frame. A miss repeats the last result and is
        // counted; the counters say what to fix. The note records a bad stretch for the log.
        if (w.recent_missed > 10 || w.recent_repeated > 45) {
            ++w.breaker_stops;
            std::snprintf(g.stats.window_note, sizeof g.stats.window_note, "bad stretch #%u: %u missed, %u full-size of %u frames (kept on)",
                          w.breaker_stops, w.recent_missed, w.recent_repeated, w.recent_frames);
            w.recent_frames = w.recent_missed = w.recent_repeated = 0;
        }
    }
    if (w.engaged && w.drain_until && g.frame >= w.drain_until) { w.engaged = false; w.drain_until = 0; }
    if (!wanted) stop(mode == 0 ? "Render mode DLAA." : "Projection window switched off.", 0);
    else if (w.engaged && (g.w != w.w || g.h != w.h)) stop("The scene size changed.", 30);
    else if (w.engaged && !w.drain_until && mode != w.mode) { // live mode change: new corner
        w.mode = mode;
        w.ew = (std::max)(1u, static_cast<uint32_t>(std::lround(g.w * f)));
        w.eh = (std::max)(1u, static_cast<uint32_t>(std::lround(g.h * f)));
        w.scissor_from = g.frame + kLag; // no scissor until recordings use the new corner
    } else if (!w.engaged && g.frame >= w.hold_until && w.streak >= 30) {
        w.engaged = true;
        w.engage_frame = g.frame + 1;
        w.scissor_from = w.engage_frame + kLag;
        w.drain_until = 0;
        w.mode = mode;
        w.w = g.w; w.h = g.h;
        w.ew = (std::max)(1u, static_cast<uint32_t>(std::lround(g.w * f)));
        w.eh = (std::max)(1u, static_cast<uint32_t>(std::lround(g.h * f)));
        w.recent_frames = w.recent_missed = w.recent_repeated = 0;
        ++g.stats.window_engagements;
        g.stats.window_note[0] = 0;
    }
    const bool scissor = w.engaged && !w.drain_until && g.frame + 1 >= w.scissor_from && g_window_scissor_wanted.load();
    if (scissor) {
        uint64_t depth = 0, color = 0;
        na::observe::GetLiveSelection(&depth, &color);
        g_window_depth.store(depth);
        g_window_ew.store(w.ew);
        g_window_eh.store(w.eh);
        g_window_scissor.store(depth != 0, std::memory_order_release);
    } else g_window_scissor.store(false, std::memory_order_release);
    g.stats.window_engaged = w.engaged;
    g.stats.window_w = w.engaged ? w.ew : 0;
    g.stats.window_h = w.engaged ? w.eh : 0;
}
} // namespace

namespace dlaa12 {
void scene_starts_again()
{
    std::lock_guard<std::mutex> lock(g.m);
    if (begin_early()) ++g.early_at_clear;
    else if (g.inl.valid && g.inl.frame == g.frame) g.next_cleared = g.frame; // tried again at the next picture's reader
}

// Append to the frame's placement trace (diagnostic only). Dropped silently when full.
// Recording side (inline): " i<list>:<A accepted|M mid-scene|L learning|U unknown><context>" then
// "+REC" when DLSS was recorded there, ":own<s|i>" frame number already had DLSS, ":notread".
// Submission side (hand-off): " |" starts a submitted batch, "x<I|O|q|d|s|m>" hand-off not tried
// (inline pending, frame owned, other queue, DLSS not ready, no selection, route mode), "T" a saved
// scene from an earlier frame number was dropped, " L<list>:" then per event W write(s), e/E entry
// not accepted/accepted, c<v> consumer with its class verdict number, b other, X no trace,
// S scene saved at the list's end, R DLSS recorded before this reader, F record failed.
void ft(const char* fmt, ...)
{
    if (g.frame_trace_used >= sizeof g.frame_trace - 1) return;
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(g.frame_trace + g.frame_trace_used, sizeof g.frame_trace - g.frame_trace_used, fmt, ap);
    va_end(ap);
    if (n > 0) g.frame_trace_used = (std::min)(g.frame_trace_used + static_cast<uint32_t>(n), static_cast<uint32_t>(sizeof g.frame_trace - 1));
}

void committed_sources(const PendingHistory& p) {
    if (p.sets_j2_output) { g.output_from_sharp = p.output_from_sharp; g.output_kept = p.output_kept; }
    if (!p.keep_reset && p.scene_inputs[0] && p.scene_inputs[1]) g.last_scene_inputs = p.scene_inputs;
    if (p.folded && g_last_fold_frame != g.frame) {
        g_last_fold_frame = g.frame;
        g_fold_delivered_frames.fetch_add(1, std::memory_order_relaxed);
    }
    if (p.jitter_history != neural_alias::JitterMode::Unset) g.jitter_history = p.jitter_history;
    if (p.recovery_scene.color) g.recovery.SetScene(p.recovery_scene);
    else g.recovery.Suspend();
    if(p.native_source) {
        const auto order=p.native_source.SubmissionOrder(g.queue.Get());
        if(order)g.consumed_native_order=(std::max)(g.consumed_native_order,order);
        else g.consumed_foreign_native_source=(std::max)(g.consumed_foreign_native_source,p.native_source_serial);
    }
    if(p.depth_source>=1 && p.depth_source<=4)++g.stats.depth_sources[p.depth_source-1];
    if(p.camera_source>=1 && p.camera_source<=6)++g.stats.camera_sources[p.camera_source-1];
    g.stats.depth_source_last=p.depth_source;g.stats.camera_source_last=p.camera_source;
    g.stats.camera_age_last=p.camera_age;
    g.stats.camera_age_max=(std::max)(g.stats.camera_age_max,p.camera_age);
    // Whose motion the delivered frame got, and the newest delivered DLSS reset.
    g.delivered_border = p.viewport_border;
    g.no_camera_last=p.no_camera;g.measured_refused=false;
    if (p.verify_camera_cut && !p.keep_reset)
        na::camera_trust::CommitCut(na::j2::compute_flow::CameraLane::Dx12, p.selection_version, p.frame);
    if(p.measured)++g.stats.supplied_measured;else ++g.stats.supplied_camera;
    na::referee::g_camera_search.NoteMotion(p.measured);
    if (camera_setting() == 1) { // camera/endless-search-stops
        static na::referee::CameraSearchTrial trial; // under g.m
        using V = na::referee::CameraSearchTrial::Verdict;
        static uint64_t pictures = 0;
        LARGE_INTEGER hz{}; QueryPerformanceFrequency(&hz);
        const V verdict = trial.Note(p.selection_version, g_full_scan_frame == p.frame, {g_camera_ticks, ++pictures, double(hz.QuadPart) / 1000.0});
        if (verdict != V::Nothing)
            na::eventlog::Emit(verdict == V::Stopped ? "camera_search_stopped" : "camera_search_kept",
                               "api=dx12 frame=%llu camera_ms=%.2f limit_ms=%.1f pictures=%u cheap=%u motion{camera=%llu measured=%llu} why=\"%s\"",
                               static_cast<unsigned long long>(p.frame), trial.Last().cost_ms, na::referee::CameraSearchTrial::kCostMs, trial.Last().pictures, trial.Last().cheap,
                               static_cast<unsigned long long>(trial.Last().camera), static_cast<unsigned long long>(trial.Last().measured),
                               verdict == V::Stopped ? "the camera search still read every block on most pictures and cost more than the limit; it is not looked for again in this session and the motion is measured on the pictures"
                                                     : "the camera search still reads every block on most pictures, but costs less than the limit; it stays on");
    }
    if(p.reset)g.last_reset_frame=p.frame;
    // The hand-over is on the queue: the lists before it are this frame's depth evidence, the
    // lists after it are not (an inline hand-over was already cut at its list in Execute).
    if(p.depth_cut && g.depth_evidence) {
        if(!p.depth_inline && !g.depth_post_scene && p.depth_submission && p.depth_submission==g.depth_batch.submission)depth_feed_locked(p.depth_lists);
        g.depth_post_scene=true;
    }
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, UINT before, UINT after)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = static_cast<D3D12_RESOURCE_STATES>(before);
    b.Transition.StateAfter = static_cast<D3D12_RESOURCE_STATES>(after);
    return b;
}

bool texture(UINT w, UINT h, DXGI_FORMAT fmt, bool uav, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out)
{
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    out.Reset();
    return SUCCEEDED(na::gpu::mem::CreateResource(g.device.Get(),D3D12_HEAP_TYPE_DEFAULT,d,state,nullptr,out.GetAddressOf()));
}

// A typed format for our own copies of a (possibly typeless) game texture.
DXGI_FORMAT typed(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    default: return f;
    }
}

// Writes the debug picture into `out` (UNORDERED_ACCESS, ow x oh); motion and depth32 (rw x rh)
// are readable (NPSR). slot < 2 * kRing (see debug_init).
bool debug_record(ID3D12GraphicsCommandList* l, int mode, ID3D12Resource* out, DXGI_FORMAT out_format, uint32_t ow, uint32_t oh,
                  uint32_t rw, uint32_t rh, uint32_t slot)
{
    if (!debug_init() || !out || slot >= 2 * kRing) return false;
    const UINT base = slot * 3;
    D3D12_CPU_DESCRIPTOR_HANDLE c = g_dbg.heap->GetCPUDescriptorHandleForHeapStart();
    c.ptr += static_cast<SIZE_T>(base) * g_dbg.inc;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    sv.Format = DXGI_FORMAT_R32G32_FLOAT;
    g.device->CreateShaderResourceView(g.motion.Get(), &sv, c);
    c.ptr += g_dbg.inc;
    sv.Format = DXGI_FORMAT_R32_FLOAT;
    g.device->CreateShaderResourceView(g.depth32.Get(), &sv, c);
    c.ptr += g_dbg.inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = out_format;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g.device->CreateUnorderedAccessView(out, nullptr, &uv, c);
    D3D12_GPU_DESCRIPTOR_HANDLE gh = g_dbg.heap->GetGPUDescriptorHandleForHeapStart();
    gh.ptr += static_cast<UINT64>(base) * g_dbg.inc;
    ID3D12DescriptorHeap* heaps[] = {g_dbg.heap.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(g_dbg.root.Get());
    l->SetPipelineState(g_dbg.pso.Get());
    l->SetComputeRootDescriptorTable(0, gh);
    const float scale = mode == 2 ? 5.0f : 0.25f;
    uint32_t k[6] = {static_cast<uint32_t>(mode), 0, ow, oh, rw, rh};
    std::memcpy(&k[1], &scale, 4);
    l->SetComputeRoot32BitConstants(1, 6, k, 0);
    l->Dispatch((ow + 7) / 8, (oh + 7) / 8, 1);
    return true;
}

// A render-size target in UNORDERED_ACCESS for the shifted colour (kept across frames; replaced
// when the size or format changes).
bool jshift_target(ComPtr<ID3D12Resource>& tex, uint32_t w, uint32_t h, DXGI_FORMAT f)
{
    if (tex) {
        const auto d = tex->GetDesc();
        if (d.Width == w && d.Height == h && d.Format == f) return true;
        tex.Reset();
    }
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = f; rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const na::stall::Step making("DX12: making DLAA's working pictures");
    if (FAILED(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&tex))))
        return false;
    na::gpu::KeepOnCard(g.device.Get(), tex.Get());
    tex->SetName(L"NeuralAlias jitter-shifted colour");
    return true;
}

// `in` readable (NON_PIXEL_SHADER_RESOURCE), `out` UNORDERED_ACCESS (left so; the caller
// transitions it for DLSS). Sign: DLSS's contract (EvalDesc, measured in dlss_real_test) is that
// pixel p's colour was sampled at (centre - jitter), so the shifted colour samples there.
bool jshift_dispatch(ID3D12GraphicsCommandList* l, ID3D12Resource* in, ID3D12Resource* out, uint32_t w, uint32_t h, DXGI_FORMAT f,
                     float jx, float jy, UINT slot)
{
    if (!in || !out || slot >= 2 * kRing || !jshift_init()) return false;
    const int sign = na::settings::Get().j2_jitter_shift.load(std::memory_order_relaxed);
    if (!sign) return false;
    D3D12_CPU_DESCRIPTOR_HANDLE c = g_jshift.heap->GetCPUDescriptorHandleForHeapStart();
    c.ptr += static_cast<SIZE_T>(slot) * 2 * g_jshift.inc;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = f;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    g.device->CreateShaderResourceView(in, &sv, c);
    c.ptr += g_jshift.inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = f;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g.device->CreateUnorderedAccessView(out, nullptr, &uv, c);
    D3D12_GPU_DESCRIPTOR_HANDLE gh = g_jshift.heap->GetGPUDescriptorHandleForHeapStart();
    gh.ptr += static_cast<UINT64>(slot) * 2 * g_jshift.inc;
    ID3D12DescriptorHeap* heaps[] = {g_jshift.heap.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(g_jshift.root.Get());
    l->SetPipelineState(g_jshift.pso.Get());
    l->SetComputeRootDescriptorTable(0, gh);
    const float sx = static_cast<float>(sign) * jx, sy = static_cast<float>(sign) * jy;
    uint32_t k[4] = {w, h, 0, 0};
    std::memcpy(&k[2], &sx, 4);
    std::memcpy(&k[3], &sy, 4);
    l->SetComputeRoot32BitConstants(1, 4, k, 0);
    l->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    ++g.stats.jitter_shifted;
    return true;
}

// What our own sample of the coming frame is chosen for (core/temporal_aa.hpp SampleAsk).
na::taa::SampleAsk taa12_ask()
{
    const uint32_t v = g_taa12_share.load(std::memory_order_relaxed);
    na::taa::SampleAsk a;
    a.way = na::taa::Way(v & 0xff);
    a.game_shifts = (v >> 8 & 1) != 0;
    a.finished = (v >> 9 & 1) != 0;
    a.cycle = v >> 16;
    a.block[0] = g_fold.spacing.block.x;
    a.block[1] = g_fold.spacing.block.y;
    a.small_window = SmallWindowLevel() != 0;
    return a;
}

// Depth direction evidence costs draw time, so it is gathered only while asked for.
void depth_evidence_want(bool on)
{
    if (g.depth_evidence == on) return;
    g.depth_evidence = g.stats.depth_evidence = on;
    na::observe::SetDepthWriteEvidence(on);
    if (!on) { // nothing is decided while nothing is counted
        g.depth_dir.Reset();
        g.depth_batch = State::DepthBatch{};
        g.depth_fed_id = 0;
        g.depth_post_scene = false;
        g.stats.depth_near = 0;
    }
    na::eventlog::Emit("j2_depth_evidence", "on=%u camera_setting=%d", on ? 1u : 0u, camera_setting());
}

// The team audit (SE5-STABILITY-REVIEW-20261107, item 1): the producer for a consumer is
// the newest retained scene recording of the same colour/depth that is unused and ALREADY
// ordered before the consumer on the GPU: submitted (Ready), or earlier in the batch being
// submitted, or the consumer's own list. CPU Close order alone qualifies nothing. g.m held.
// allow_unsubmitted: the pre-existing scene-pass route (no stretch input) also accepts a closed,
// not yet submitted producer of this frame; its order is then only CHECKED at submission
// (producer_order/order_refused), which cannot cancel the recorded work. The Quality step
// route does not use that allowance.
const SceneInput* pick_producer_locked(uint64_t color,uint64_t depth,ID3D12CommandQueue* queue,
                                       ID3D12CommandList* const* lists,UINT count,UINT at,bool allow_unsubmitted)
{
    const SceneInput *submitted=nullptr,*prefix=nullptr,*closed=nullptr,*latest=nullptr;
    uint64_t order=g.consumed_native_order,newest_frame=0;
    UINT prefix_at=0;
    for(const auto& p:g.native_producers) {
        if(p.color!=color || p.depth!=depth || !p.native_origin || !p.native_recording || !p.native_list)continue;
        if(p.native_origin.Retired() && !p.native_origin.Ready(queue))continue; // discarded, never executed
        latest=&p;
        newest_frame=(std::max)(newest_frame,p.frame);
        if(!p.native_origin.Retired() && !p.native_origin.Ready(queue))closed=&p;
        if(lists)for(UINT j=0;j<=at && j<count;++j)
            if(lists[j] && uint64_t(na::observe::IdOf(lists[j]))==p.native_list && na::observe::ListRecording(lists[j])==p.native_recording && (!prefix || j>=prefix_at)) {
                prefix=&p;prefix_at=j;
            }
        const auto executed=p.native_origin.SubmissionOrder(queue);
        if(executed>order){submitted=&p;order=executed;}
    }
    // An exact prefix is later than any previously submitted writer. A future
    // CPU Close cannot hide it. Without a prefix, never substitute last frame's
    // scene for this frame's as-yet-unsubmitted producer.
    if(prefix)return prefix;
    if(submitted && submitted->frame>=newest_frame)return submitted;
    // Keep the existing completed-foreign-queue route. Same-queue receipt
    // numbers deliberately do not manufacture an order across queues.
    if(latest && latest->native_serial>g.consumed_foreign_native_source &&
       !latest->native_origin.SubmissionOrder(queue) && latest->native_origin.Ready(queue))return latest;
    return allow_unsubmitted?closed:nullptr;
}
} // namespace dlaa12

void SetEnabled(bool on)
{
    na::settings::ConfigureReferee(on, referee::gpu::Supported());
    g.enabled.store(on);
    g.configured.store(on);
    if (on) {
        na::observe::SetTableBindCallback(&on_table_bind);
        if (native_discovery_enabled() && !g_screen_discovery_installed.load()) InstallScreenDiscovery();
    }
    na::observe::SetEntryCallback(on?&on_entry:nullptr);
}

void EnableRelativeSceneCamera(bool on) { g.wwii_scene_camera.store(on, std::memory_order_relaxed); }
bool Enabled() { return na::settings::EffectsReady() && g.enabled.load(); }
void SetUpscaleTarget(const UpscaleTarget& t) { std::lock_guard<std::mutex> lk(g_up_m); g_up = t; }

void KeepOperationRecords() {
    na::observe::SetOperationSnapshots(true);
    na::observe::SetRasterStateTracking(true);
}

void EnableNativeScaleBridge(bool enabled) {
    g_native_bridge.store(enabled);g_native_reduced.store(false);
    if (enabled) InstallScreenDiscovery();
}

void EnableCameraInputDiagnostic(bool enabled) { g_camera_input_diagnostic.store(enabled); }

NativeBridgeStats GetNativeBridgeStats() {
    NativeBridgeStats r;auto& n=g_nb;
    r.enabled=g_native_bridge.load();r.reduced=g_native_reduced.load();
    r.lighting_reader = g_trace.lighting_pso.load(std::memory_order_acquire);
    r.hints=n.hints.load();r.examined=n.examined.load();r.not_reading=n.not_reading.load();r.snapshot=n.snapshot.load();
    r.source_size=n.source_size.load();r.draw_state=n.draw_state.load();r.viewport=n.viewport.load();r.no_destination=n.no_destination.load();
    r.ambiguous=n.ambiguous.load();r.candidates=n.candidates.load();r.recorded=n.recorded.load();r.record_failed=n.record_failed.load();
    r.after_skipped=n.after_skipped.load();r.redirected=n.redirected.load();r.redirect_failed=n.redirect_failed.load();
    r.redirect_submitted=n.redirect_submitted.load();r.depth_state_refused=n.depth_state_refused.load();
    {std::lock_guard<std::mutex> lock(g_up_m);r.rw=g_native_extent.rw;r.rh=g_native_extent.rh;r.ow=g_native_extent.ow;r.oh=g_native_extent.oh;}
    std::lock_guard<std::mutex> lock(n.m);std::snprintf(r.reason,sizeof r.reason,"%s",n.reason);
    r.src_w=n.src_w;r.src_h=n.src_h;r.src_fmt=n.src_fmt;r.seen_w=n.seen_w;r.seen_h=n.seen_h;r.seen_fmt=n.seen_fmt;
    r.st_gated=n.st_gated.load();r.st_full=n.st_full.load();r.st_examined=n.st_examined.load();r.st_no_input=n.st_no_input.load();
    r.st_ambiguous=n.st_ambiguous.load();r.st_draw_state=n.st_draw_state.load();r.st_candidates=n.st_candidates.load();
    r.st_recorded=n.st_recorded.load();r.st_failed=n.st_failed.load();r.st_ungated_full=n.st_ungated_full.load();r.st_budget=n.st_budget.load();r.st_aux=n.st_aux.load();
    r.st_late_staged=n.st_late_staged.load();r.st_late_changed=n.st_late_changed.load();r.st_late_same=n.st_late_same.load();r.st_late_resolved=n.st_late_resolved.load();r.st_late_inline=n.st_late_inline.load();
    r.st_late_no_producer=n.st_late_no_producer.load();r.st_late_no_state=n.st_late_no_state.load();
    r.snap_closes=n.snap_closes.load();r.snap_depth_unknown=n.snap_depth_unknown.load();r.snap_format=n.snap_format.load();r.snap_no_slot=n.snap_no_slot.load();r.snap_taken=n.snap_taken.load();
    size_t used=0;
    for(uint32_t i=0;i<n.step_count&&used+100<sizeof r.steps;++i){
        const auto& e=n.steps[i];
        const int k=std::snprintf(r.steps+used,sizeof r.steps-used,"%s[%s pso=%llu out=%ux%u/%u in=%u:%ux%u/%u scene=%u n=%llu %s]",i?" ":"",
            e.compute?"cs":"draw",(unsigned long long)e.pso,e.dw,e.dh,e.df,e.inputs,e.iw,e.ih,e.ifmt,e.scene,(unsigned long long)e.n,e.verdict);
        if(k<=0)break;used+=size_t(k);
    }
    r.delivered=n.delivered;r.first_delivery_frame=n.first_delivery_frame;r.streak=n.streak;r.best_streak=n.best_streak;
    r.order_refused=n.order_refused;r.later_written=n.later_written;
    probe_stats(r.probe,sizeof r.probe);
    {
        // Furthest stage the Quality route reached (the team 480af25), in pipeline order;
        // submission and screen confirmation are separate stages.
        uint64_t learned=0;{std::lock_guard<std::mutex> t(g_trace.m);learned=g_trace.learned.pso?1:0;}
        const bool screen=std::strstr(r.probe,"verdict=confirmed_in_presented")!=nullptr;
        const char* furthest=screen?"screen_confirmed":n.delivered?"submitted":r.st_recorded?"recorded":n.q_entered.load()?"entered":
            r.st_candidates?"matched":learned?"learned":"not_learned";
        // record_failed: every record() refusal at the learned step (colour/depth state, camera,
        // NGX...), each also counted under its reason in refusals{}; actual NGX failures are dlss_failed.
        std::snprintf(r.stages,sizeof r.stages,"learned=%llu matched=%llu entered=%llu recorded=%llu record_failed=%llu submitted=%llu order_refused=%llu furthest=%s gate{run=%llu warmup=%u held=%llu drops=%llu} stop=\"%s\"",
            (unsigned long long)learned,(unsigned long long)r.st_candidates,(unsigned long long)n.q_entered.load(),(unsigned long long)r.st_recorded,
            (unsigned long long)n.q_failed.load(),(unsigned long long)n.delivered,(unsigned long long)n.order_refused,furthest,
            (unsigned long long)g.q_run,g_quality_warmup,(unsigned long long)n.q_warmup.load(),(unsigned long long)n.q_drops.load(),n.reason);
    }
    used=0;
    for(uint32_t i=0;i<n.refusal_kinds&&used+120<sizeof r.refusals;++i){
        const int k=std::snprintf(r.refusals+used,sizeof r.refusals-used,"%s%llu:%s",i?" | ":"",(unsigned long long)n.refusals[i].n,n.refusals[i].why);
        if(k<=0)break;used+=size_t(k);
    }
    return r;
}

void SetQualityWarmupForTests(uint32_t frames){ g_quality_warmup=frames; }

void NativeTraceResult(char* out,size_t n,uint64_t* traces){
    std::lock_guard<std::mutex> lock(g_trace.m);
    std::snprintf(out,n,"%s",g_trace.result);if(traces)*traces=g_trace.traces;
}

void SetNativeRenderExtent(uint32_t rw,uint32_t rh,uint32_t ow,uint32_t oh) {
    {std::lock_guard<std::mutex> lock(g_up_m);g_native_extent={rw,rh,ow,oh};}
    g_native_reduced.store(g_native_bridge.load()&&rw&&rh&&ow&&oh&&(rw<ow||rh<oh),std::memory_order_release);
}

uint32_t JitterPhasesFor(uint32_t render_w, uint32_t out_w)
{
    return na::fold::JitterCycleFor(render_w, out_w); // 16 / 20 / 24 / 32 by level, as on DX11
}

float UpscaleMipBias(uint32_t render_w, uint32_t out_w)
{
    if (!render_w || !out_w) return -1.0f;
    return static_cast<float>(std::log2(static_cast<double>(render_w) / out_w)) - 1.0f;
}

bool Configured() { return g.configured.load(); }

void SetPaused(bool paused)
{
    if (!paused && Paused()) { std::lock_guard<std::mutex> lock(g.m); g.resume_reset = true; }
    g.paused.store(paused);
    // The next DX11 draws can precede Present. Resume watching uploads now.
    na::native11::SetEvaluationPaused(Paused() || !g.enabled.load());
}

static na::asked::PowerSwitch g_power_switch;
bool SwitchedByPlayer() { return !g_power_switch.SavedSettingsMaySetIt(); }

void SwitchByPlayer(bool on)
{
    g_power_switch.ByPlayer();
    if (on) na::door::OpenAll(); // whatever stopped after a failure is tried again at once
    SetPaused(!on);
    // DX11 asks for both at each draw (on12/d3d11_on12.cpp, install_native).
    if (!na::observe::GetMipLiveStats().enabled) return;
    if (LodSelectable()) na::observe::SetSamplerMipBiasLive(on ? na::settings::LodBias(na::settings::Get()) : 0.0f);
    na::observe::SetSamplerAfFollow(on && !na::settings::SafeStart() ? 2 : 0);
}

bool Paused()
{
    const auto phase = comparison_phase.load(std::memory_order_acquire);
    return phase == ComparisonPhase::Before || (phase == ComparisonPhase::Idle && g.paused.load());
}

bool PausedByPlayer() { return g.paused.load(); }

void SetComparisonPhase(ComparisonPhase phase)
{
    const bool was_paused = Paused();
    settings::SetComparisonBaseline(phase == ComparisonPhase::Before);
    comparison_phase.store(phase, std::memory_order_release);
    const bool paused = Paused();
    if (!paused && was_paused) {
        std::lock_guard<std::mutex> lock(g.m);
        g.resume_reset = true;
    }
    native11::SetEvaluationPaused(paused || !g.enabled.load());
    if (phase == ComparisonPhase::Before)
        observe::SetSceneViewportJitter(0, 0.f, 0.f);
}

bool RecordGameDlssSharpening(ID3D12GraphicsCommandList* list, ID3D12Resource* output,
                              uint32_t width, uint32_t height, uint32_t strength)
{
    if (!strength || !list || !output || !width || !height ||
        !na::nr::states::CanTransitionOn(list->GetType(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS) ||
        !na::observe::ListStateRestorable(list)) return false;
    const auto desc = output->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Width != width || desc.Height != height ||
        desc.DepthOrArraySize != 1 || desc.MipLevels != 1 || desc.SampleDesc.Count != 1 ||
        (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) return false;
    switch (desc.Format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT: break;
    default: return false;
    }
    D3D12_RESOURCE_STATES state{};
    if (na::nr::states::Inspect(list, output, state) != na::nr::states::Evidence::Known ||
        state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) return false;
    ComPtr<ID3D12Device> device;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&device)))) return false;

    static auto& mutex = *new std::mutex;
    static auto& current = *new std::shared_ptr<GameSharpening>;
    std::lock_guard<std::mutex> lock(mutex);
    if (!current || current->device != device || current->desc.Width != width ||
        current->desc.Height != height || current->desc.Format != desc.Format) {
        if (current && current->status.load(std::memory_order_acquire) == GameSharpening::Status::Preparing) return false;
        auto next = std::make_shared<GameSharpening>();
        next->device = device;
        next->desc = desc;
        next->desc.Alignment = 0;
        next->desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        next->desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (na::background::Submit([next] {
            auto prepare = [&] {
                D3D12_FEATURE_DATA_FORMAT_SUPPORT support{next->desc.Format};
                if (FAILED(next->device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)) ||
                    !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) return false;
                if (!sharpen::Init(next->device.Get(), next->pass, static_cast<uint32_t>(next->slots.size()))) return false;
                D3D12_HEAP_PROPERTIES heap{};
                heap.Type = D3D12_HEAP_TYPE_DEFAULT;
                heap.CreationNodeMask = heap.VisibleNodeMask = 1;
                for (auto& slot : next->slots)
                    if (FAILED(next->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &next->desc,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&slot.scratch))))
                        return false;
                return true;
            };
            next->status.store(prepare() ? GameSharpening::Status::Ready : GameSharpening::Status::Unavailable,
                               std::memory_order_release);
        })) current = std::move(next);
        return false;
    }
    if (current->status.load(std::memory_order_acquire) != GameSharpening::Status::Ready) return false;
    for (UINT i = 0; i < current->slots.size(); ++i) {
        auto& slot = current->slots[i];
        if (slot.use && !slot.use.Retired()) continue;
        auto use = na::recordings::RetainRecording(list, current);
        if (!use) return false;
        slot.use = std::move(use);
        na::observe::HostWorkScope own;
        auto read = transition(output, state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        list->ResourceBarrier(1, &read);
        const bool recorded = sharpen::Record(device.Get(), current->pass, list, output, slot.scratch.Get(), width,
                                               height, strength, desc.Format, i, static_cast<uint32_t>(current->slots.size()));
        if (recorded) {
            const D3D12_RESOURCE_BARRIER copy[] = {
                transition(output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                transition(slot.scratch.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE)
            };
            list->ResourceBarrier(2, copy);
            list->CopyResource(output, slot.scratch.Get());
            const D3D12_RESOURCE_BARRIER restore[] = {
                transition(output, D3D12_RESOURCE_STATE_COPY_DEST, state),
                transition(slot.scratch.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
            };
            list->ResourceBarrier(2, restore);
        } else {
            auto restore = transition(output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, state);
            list->ResourceBarrier(1, &restore);
        }
        na::observe::RestoreListState(list);
        return recorded;
    }
    return false;
}

bool RecordSharpeningForTests(ID3D12Device* device, ID3D12GraphicsCommandList* list, ID3D12Resource* in, ID3D12Resource* out,
                        uint32_t w, uint32_t h, uint32_t percent, DXGI_FORMAT fmt)
{
    std::lock_guard<std::mutex> lock(g.m);
    if (!g.device) g.device = device;
    if (g.device.Get() != device) return false;
    return sharpen_dispatch(list, in, out, w, h, percent, fmt, 0);
}

bool CompileHudShadersForTests(char* why, size_t why_size)
{
    for (const char* entry : {"classify", "dilate", "composite", "clear", "layer", "witness", "wclear", "unblend", "uclear"}) {
        ComPtr<ID3DBlob> code, err;
        if (FAILED(::na::shader_cache::Compile(kHudHlsl, sizeof(kHudHlsl) - 1, "j2_small_hud.hlsl", nullptr, nullptr, entry, "cs_5_0",
                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err))) {
            std::snprintf(why, why_size, "%s: %s", entry, err ? static_cast<const char*>(err->GetBufferPointer()) : "no message");
            return false;
        }
    }
    return true;
}

bool RecordHudUnblendForTests(ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* list, ID3D12Resource* picture, DXGI_FORMAT picture_format,
                              ID3D12Resource* l0, ID3D12Resource* l1, DXGI_FORMAT view, float grey, bool srgb, ID3D12Resource* out,
                              uint32_t w, uint32_t h, ID3D12Resource* counts)
{
    std::lock_guard<std::mutex> lock(g.m);
    if (!small_init(queue) || !hud_init()) return false;
    uint32_t grey_bits = 0;
    std::memcpy(&grey_bits, &grey, 4);
    const uint32_t k[8] = {w, h, w, h, srgb ? 4u : 0u, 0, grey_bits, 0};
    {
        ID3D12Resource* const srv[3] = {nullptr, nullptr, nullptr};
        const DXGI_FORMAT sf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
        ID3D12Resource* const uav[3] = {nullptr, nullptr, nullptr};
        const DXGI_FORMAT uf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
        hud_pass(list, 8, 0, srv, sf, uav, uf, k, 1, 1);
    }
    std::vector<D3D12_RESOURCE_BARRIER> b;
    b.push_back(uav_barrier(g_small.hud_stats.Get()));
    flush(list, b);
    {
        ID3D12Resource* const srv[3] = {picture, l0, l1};
        const DXGI_FORMAT sf[3] = {picture_format, view, view};
        ID3D12Resource* const uav[3] = {out, nullptr, nullptr};
        const DXGI_FORMAT uf[3] = {picture_format, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
        hud_pass(list, 7, 0, srv, sf, uav, uf, k, (w + 7) / 8, (h + 7) / 8);
    }
    if (counts) {
        b.push_back(uav_barrier(g_small.hud_stats.Get()));
        add(b, g_small.hud_stats.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        flush(list, b);
        list->CopyBufferRegion(counts, 0, g_small.hud_stats.Get(), 64, 32);
        add(b, g_small.hud_stats.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        flush(list, b);
    }
    return true;
}

bool RecordHudLayerForTests(ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* list, ID3D12Resource* picture, DXGI_FORMAT picture_format,
                            ID3D12Resource* n0, ID3D12Resource* n1, DXGI_FORMAT view, float grey, bool srgb, ID3D12Resource* out,
                            uint32_t w, uint32_t h)
{
    std::lock_guard<std::mutex> lock(g.m);
    if (!small_init(queue) || !hud_init()) return false;
    uint32_t grey_bits = 0;
    std::memcpy(&grey_bits, &grey, 4);
    const uint32_t k[8] = {w, h, w, h, srgb ? 4u : 0u, 0, grey_bits, 0};
    ID3D12Resource* const srv[3] = {picture, n0, n1};
    const DXGI_FORMAT sf[3] = {picture_format, view, view};
    ID3D12Resource* const uav[3] = {out, nullptr, nullptr};
    const DXGI_FORMAT uf[3] = {picture_format, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
    hud_pass(list, 4, 0, srv, sf, uav, uf, k, (w + 7) / 8, (h + 7) / 8);
    return true;
}

bool RecordHudClassifyForTests(ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* list, ID3D12Resource* cur, ID3D12Resource* prev,
                               DXGI_FORMAT color_format, ID3D12Resource* motion, ID3D12Resource* evidence, uint32_t w, uint32_t h, uint32_t flags)
{
    std::lock_guard<std::mutex> lock(g.m);
    if (!small_init(queue) || !hud_init()) return false;
    const uint32_t k[8] = {w, h, w, h, flags, 0, 0, 0};
    ID3D12Resource* const srv[3] = {cur, prev, motion};
    const DXGI_FORMAT sf[3] = {color_format, color_format, DXGI_FORMAT_R32G32_FLOAT};
    ID3D12Resource* const uav[3] = {nullptr, evidence, nullptr};
    const DXGI_FORMAT uf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_UNKNOWN};
    hud_pass(list, 0, 0, srv, sf, uav, uf, k, (w + 7) / 8, (h + 7) / 8);
    return true;
}

bool RecordJitterWitnessForTests(ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* list, ID3D12Resource* cur,
    ID3D12Resource* prev, ID3D12Resource* motion, uint32_t w, uint32_t h, float dx, float dy, ID3D12Resource* counts)
{
    std::lock_guard<std::mutex> lock(g.m);
    if (!small_init(queue) || !hud_init() || !counts) return false;
    uint32_t k[8] = {w,h,0,0,0,0,0,0};
    std::memcpy(&k[6],&dx,4); std::memcpy(&k[7],&dy,4);
    ID3D12Resource* const empty[3] = {nullptr,nullptr,nullptr};
    const DXGI_FORMAT none[3] = {DXGI_FORMAT_UNKNOWN,DXGI_FORMAT_UNKNOWN,DXGI_FORMAT_UNKNOWN};
    hud_pass(list,6,0,empty,none,empty,none,k,1,1);
    auto barrier=uav_barrier(g_small.hud_stats.Get());list->ResourceBarrier(1,&barrier);
    ID3D12Resource* const srv[3] = {cur,prev,motion};
    const DXGI_FORMAT sf[3] = {typed(cur->GetDesc().Format),typed(prev->GetDesc().Format),DXGI_FORMAT_R32G32_FLOAT};
    hud_pass(list,5,0,srv,sf,empty,none,k,(w+7)/8,(h+7)/8);
    barrier=uav_barrier(g_small.hud_stats.Get());list->ResourceBarrier(1,&barrier);
    std::vector<D3D12_RESOURCE_BARRIER> b;
    add(b,g_small.hud_stats.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);flush(list,b);
    list->CopyBufferRegion(counts,0,g_small.hud_stats.Get(),32,16);
    add(b,g_small.hud_stats.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);flush(list,b);
    return true;
}

void SetDebugView(int mode) { g_debug_view.store(mode < 0 || mode > 3 ? 0 : mode); }
int DebugView() { return g_debug_view.load(); }
void SetProjectionWindow(bool on) { g_window_enabled.store(on); }
void SetProjectionWindowScissor(bool on) { g_window_scissor_wanted.store(on); }
bool ProjectionWindow() { return g_window_enabled.load(); }

bool ProjectionWindowScissor(uint64_t* depth, uint32_t* ew, uint32_t* eh)
{
    if (!g_window_scissor.load(std::memory_order_acquire)) return false;
    if (depth) *depth = g_window_depth.load();
    if (ew) *ew = g_window_ew.load();
    if (eh) *eh = g_window_eh.load();
    return true;
}

void SetJitter(bool on)
{
    std::lock_guard<std::mutex> lock(g.m);
    g.jitter_on = on;
    if (!on && !g.jit.applied) g.jit.valid = false;
}

bool Jitter()
{
    std::lock_guard<std::mutex> lock(g.m);
    return g.jitter_on;
}

void OnPresent(ID3D12CommandQueue* queue, na::referee::gpu::Presentation* receipt)
{
    na::capture::scene_blend::PollDx12(queue != nullptr);
    na::eventlog::TickFrame(); // every game Present: the event log's frame number
    na::game_msaa::Allow(Enabled() && !Paused() && settings::Get().MsaaRequested());
    na::stall::Step waiting("DX12: waiting for DLAA work on another thread");
    std::lock_guard<std::mutex> lock(g.m);
    waiting.End();
    const na::stall::Step working("DX12: DLAA's own work at the end of a picture");
    if (queue && g.queue.Get() == queue) {
        if (g.before.waiting) swap_picture(); // this Present shows the picture before the one being drawn
        const void* source = receipt ? receipt->swapchain : nullptr;
        if (!settings::Get().referee_enabled.load(std::memory_order_relaxed)) source = nullptr;
        const bool source_changed = g.recovery_swapchain != source;
        if (source_changed) {
            g.recovery.Clear();
            g.recovery_swapchain = source;
        }
        {
            // Route selector: close this frame's structure + outcome.
            na::j2::FrameObservation& o = g.frame_agg.Observation();
            o.executed = g.submitted_frame == g.frame;
            if (receipt) {
                receipt->ordinal = g.frame;
                receipt->owns_temporal_inputs = g.enabled.load(std::memory_order_relaxed);
                receipt->eligible = receipt->scene = o.scene;
                // Upload buffers may be reused with an earlier matrix patch, even after jitter stops.
                receipt->jittered = (g.jit.applied && g.jit.valid && g.jit.frame == g.frame) ||
                                    (settings::ComparisonBaseline() && g.jitter_writes.Size());
                receipt->submitted = o.scene && o.executed && g.placement_unproved != g.frame;
            }
            const uint64_t late = g.stats.inline_late_writes + g.stats.post_scene_batches;
            o.later_scene_write = o.executed && late > g.route_prev_late;
            na::capture::j2::OnFrameClosed(g.frame, late - g.route_prev_late); // evidence capture identity
            o.camera_missed = g.stats.no_camera > g.route_prev_no_camera;
            o.depth_state_missed = g.stats.no_state > g.route_prev_no_state;
            if (!o.executed && g.stats.frames) { // a present without DLAA, once DLAA has run at all: why
                if (o.camera_missed) ++g.stats.miss_no_camera;
                else if (o.depth_state_missed) ++g.stats.miss_no_state;
                else if (g.inline_mode && g.inl_frame != g.frame) ++g.stats.miss_no_candidate;
                else ++g.stats.miss_other;
            }
            if (o.scene && g.stats.frames && !Paused() &&
                g.works_ahead.Note((g.frame_handoff & (kHoEarlyVsSubmit | kHoEarlyVsInline)) != 0, g.frame_handed_early, o.executed)) {
                // handed_early counts a second list that draws and reads the scene after this picture's DLSS: the next
                // picture's, or a late layer of this one. recorded_early is the next picture's for certain.
                const auto& r = g.works_ahead.Last();
                na::eventlog::Emit("works_ahead", "api=dx12 next_picture_before_present=%s pictures=%u recorded_early=%u started_early=%u without_dlss=%u",
                                   WorksAhead::Word(r.recorded_early > r.handed_early ? r.recorded_early : r.handed_early),
                                   r.pictures, r.recorded_early, r.handed_early, r.without_dlss);
            }
            if (g.stats.frames) { // every delivered/not-delivered edge, timed to the frame (sub-5 s flicker)
                static na::eventlog::Edge exec_edge;
                if (exec_edge.Changed(o.executed ? 1 : 0)) {
                    const char* why = o.executed ? "delivered"
                                    : o.camera_missed ? "no_camera"
                                    : o.depth_state_missed ? "no_depth_state"
                                    : (g.inline_mode && g.inl_frame != g.frame) ? "no_candidate" : "other";
                    const auto& fs = g.insertion_frame.decision;
                    const auto& ls = g.insertion_learned.decision;
                    char handoff[512];
                    na::eventlog::Emit("dlss", "delivered=%u why=%s inline=%u rejects=%u reject=\"%s\" later_scene_write=%u "
                                       "shape{writer=%llu occ=%u tr=%u cand=%u writes=%u dst=%llu} prev_shape{writer=%llu occ=%u tr=%u cand=%u} remembered=%d "
                                       "handoff=%s handoff_reader=\"%s\" inline_recorded=%u entries_after_dlss{this=%u prev=%u} lists=\"%s\" trace=\"%s\"",
                                       o.executed ? 1u : 0u, why, g.inline_mode ? 1u : 0u, unsigned(g.frame_rejects),
                                       g.frame_reject_text, o.later_scene_write ? 1u : 0u,
                                       (unsigned long long)fs.boundary_writer, fs.writer_occurrence, fs.final_transition, fs.final_candidate, fs.writes,
                                       (unsigned long long)fs.destination, (unsigned long long)ls.boundary_writer, ls.writer_occurrence,
                                       ls.final_transition, ls.final_candidate, g.delivered_shape_count,
                                       handoff_words(g.frame_handoff, handoff, sizeof handoff), g.handoff_reader, g.inl_frame == g.frame ? 1u : 0u,
                                       unsigned(g.frame_owned_entries), unsigned(g.prev_owned_entries), g.insertion_trace, g.frame_trace);
                }
            }
            {
                // Current-frame ownership by a supported upscaler: the GAME's own evaluations
                // this frame (J2's NGX calls are marked as injector calls and excluded).
                // Lifetime/creation counts are not ownership; when the game stops
                // evaluating, the selector relearns from structure.
                const uint64_t external = na::ffx::GetStats().upscale_dispatches +
                                          na::xess::GetStats().executes;
                o.interceptor = external > g.route_prev_external;
                g.route_prev_external = external;
            }
            const auto& incumbent = g.router.Current();
            const bool can_place = source && o.scene && !o.interceptor &&
                g.router.Mode() == na::j2::RouteMode::Auto && !g_native_reduced.load(std::memory_order_relaxed) &&
                !window_now() && !window_frame_now();
            uint64_t depth = 0, color = 0, lighting = 0;
            if (can_place) {
                na::observe::GetLiveSelection(&depth, &color);
                if (g_trace.lighting_pso.load(std::memory_order_acquire) &&
                    (!g.placement_trial.OwnsComparison() || g.placement_lighting)) {
                    std::lock_guard<std::mutex> trace_lock(g_trace.m);
                    const auto& first = g_trace.lighting[0];
                    if (g_trace.discovery_source == source && first.scene == color && first.native_depth == depth &&
                        first.lighting_pair(g_trace.lighting[1])) lighting = first.pso;
                }
            }
            if (receipt && can_place && o.executed && !o.camera_missed && !o.depth_state_missed) {
                using na::referee::shadow::Path;
                const auto& route = g.router.Current();
                auto& alternate = receipt->alternate;
                if (lighting)
                    alternate.placement = {Path::Inline, lighting};
                else if (route.route == na::j2::Route::Inline && o.consumer_in_later_list && g.frame_seq_complete) {
                    uint64_t producer = 0;
                    if (const auto* reader = na::j2::SeparateSceneReader(g.frame_seq, &producer)) {
                        using V = na::j2::ConsumerProfile::Verdict;
                        const auto verdict = g.profile.Judge(na::j2::MakeClass(reader->raw, g.scene_w, g.scene_h), producer);
                        if (verdict == V::Accepted || verdict == V::AcceptedWithProducer)
                            alternate.placement = {Path::Between, 0};
                    }
                } else if (route.route == na::j2::Route::Between && o.boundary_inside_list && o.inline_signature)
                    alternate.placement = {Path::Inline, o.inline_signature};
                if (alternate.placement.path != Path::None) {
                    na::observe::GetLiveSelection(&alternate.depth, &alternate.color);
                    alternate.generation = route.history_generation;
                }
            }
            g.route_prev_late = late;
            g.route_prev_no_camera = g.stats.no_camera;
            g.route_prev_no_state = g.stats.no_state;
            auto& placement = g.placement_trial;
            const bool was_candidate = placement.UsesCandidate();
            const auto previous_phase = placement.Comparison().Current();
            const auto now = GetTickCount64();
            const bool placement_available = can_place &&
                ((incumbent.route == Route::Inline && (lighting || g.frame_seq_complete)) ||
                 (lighting && incumbent.route == Route::Between));
            const uint64_t selection = placement_available ? na::observe::LiveSelectionVersion() : 0;
            const auto scope = placement_available ? referee::PlacementTrial::Scope{color, depth, incumbent.history_generation,
                                                                                     selection, lighting}
                                                   : referee::PlacementTrial::Scope{};
            const bool lost_lighting = g.placement_lighting && g.placement_lighting != lighting;
            const bool placement_invalidated = placement.OwnsComparison() &&
                (source_changed || !placement.Matches(scope) || lost_lighting);
            if (source_changed) {
                placement.ClearPresentation();
                g.placement_lighting = 0;
            } else if (placement_invalidated) placement.Invalidate(now);
            if (source) {
                using na::referee::shadow::Path;
                static referee::TrialSample sample;
                const bool can_nominate = can_place && o.executed && !o.camera_missed && !o.depth_state_missed;
                // An intact inline recording can run ahead during warmup,
                // but receives no candidate ticket.
                const bool warmup_fallback = g.inl_frame == g.frame && !placement.Ticket(g.frame);
                const bool candidate_submitted = o.executed && !o.later_scene_write &&
                    (g.placement_submitted == g.frame || warmup_fallback);
                referee::AdvancePlacement(placement, scope, can_nominate, lighting != 0, candidate_submitted, g.recovery,
                    g.frame, now, referee::gpu::TakeTrialSample,
                    [&](const referee::TrialSample& seen, bool active, bool candidate) {
                        const auto& context = seen.context;
                        if (context.color != color || context.depth != depth || context.generation != incumbent.history_generation)
                            return false;
                        if (!active && !lighting && referee::PlacementTrial::ShowsFlicker(seen) &&
                            seen.origin.stage != referee::FlickerStage::Unknown && native_discovery_enabled()) {
                            std::lock_guard<std::mutex> trace_lock(g_trace.m);
                            if (g_trace.native_resolution && !g_trace.find_lighting &&
                                (!g_trace.lighting_search_at ||
                                 g_trace.presents - g_trace.lighting_search_at >= g_trace.learned_interval)) {
                                g_trace.find_lighting = true;
                                g_trace.lighting_search_at = g_trace.presents;
                                g_trace.refresh_requested.store(true, std::memory_order_relaxed);
                            }
                        }
                        if (candidate)
                            return g.placement_lighting ? context.placement == referee::shadow::Placement{Path::Inline, g.placement_lighting}
                                                       : context.placement.path == Path::Between;
                        const auto incumbent_path = incumbent.route == Route::Between ? Path::Between : Path::Inline;
                        if (context.placement.path != incumbent_path) return false;
                        if (!active || placement.Comparison().Current() == referee::RouteTrial::Phase::Baseline)
                            return (lighting && seen.alternate == referee::shadow::Placement{Path::Inline, lighting}) ||
                                (!verified_native_reader() && seen.alternate.path == Path::Between);
                        return true;
                    }, sample, lighting && referee::gpu::ParityRoleSwapSeen(source, scope));
                if (previous_phase != referee::RouteTrial::Phase::Baseline &&
                    placement.Comparison().Current() == referee::RouteTrial::Phase::Baseline)
                    g.placement_lighting = lighting;
                // VARIANT: referee/proved-roles-kept: a proved role pair skips the baseline.
                if (placement.KeptByStructure() && !g.placement_lighting) g.placement_lighting = lighting;
            }
            if (!placement.OwnsComparison()) g.placement_lighting = 0;
            g_trace.active_lighting.store(placement.UsesCandidate() ? g.placement_lighting : 0, std::memory_order_release);
            if (was_candidate != placement.UsesCandidate()) {
                g.resume_reset = true;
                g.waiting_scene = {};
            }
            const auto& comparison = placement.Comparison();
            if (comparison.Current() != previous_phase)
                na::eventlog::Emit("dx12_route_trial", "next_frame=%llu phase=%s region=%u stops=%.3f/%.3f/%.3f regional=%u verified_reduction=%.4f why=%s",
                    (unsigned long long)(g.frame + 1), placement_invalidated ? "rejected" : comparison.Name(), comparison.Region(),
                    comparison.Baseline(), comparison.Candidate(), comparison.Confirmation(),
                    unsigned(comparison.Regional()), comparison.VerifiedReduction(),
                    placement_invalidated ? "the scene or comparison scope changed" : comparison.Reason());
            if (comparison.Current() != previous_phase && !placement_invalidated)
                referee::EmitTrialEvidence("dx12_route", g.frame + 1, comparison);
            const auto& d = g.router.OnFrame(o, placement.OwnsComparison());
            g.frame_agg.Reset();
            auto& r = g.stats.route;
            r.route = static_cast<uint32_t>(d.route);
            r.state = static_cast<uint32_t>(d.state);
            r.mode = static_cast<uint32_t>(g.router.Mode());
            r.matches = d.matches;
            r.observed = d.observed;
            r.generation = d.history_generation;
            r.changes = d.route_changes;
            r.scene_frames = d.scene_frames;
            r.executed_frames = d.executed_frames;
            r.placement_consistent = d.placement_consistent;
            r.contradictions = d.contradictions;
            r.unstable_windows = d.unstable_windows;
            r.contribution_established = d.contribution_established ? 1u : 0u;
            std::snprintf(r.reason, sizeof r.reason, "%s", d.reason);
            std::snprintf(r.missing, sizeof r.missing, "%s", d.missing);
            std::snprintf(r.change, sizeof r.change, "%s", d.change);
            {
                static na::eventlog::Edge route_edge;
                int64_t was = 0;
                if (route_edge.Changed(int64_t(r.route) << 16 | int64_t(r.state) << 8 | int64_t(r.mode), &was))
                    na::eventlog::Emit("route", "route=%u state=%u mode=%u was{route=%lld state=%lld mode=%lld} changes=%u reason=\"%s\" change=\"%s\" missing=\"%s\"",
                                       r.route, r.state, r.mode, was < 0 ? -1ll : (long long)(was >> 16), was < 0 ? -1ll : (long long)(was >> 8 & 0xFF),
                                       was < 0 ? -1ll : (long long)(was & 0xFF), unsigned(r.changes), r.reason, r.change, r.missing);
            }
            apply_route_locked(nullptr);
        }
        std::memcpy(g.stats.insertion_frame_trace, g.insertion_trace, sizeof g.insertion_trace);
        g.insertion_trace[0] = 0;
        g.insertion_trace_used = 0;
        if (g.inline_mode) {
            ++g.stats.inline_presents;
            if (g.submitted_frame == g.frame) ++g.stats.inline_covered;
            else if (g.insertion_frame.decision.writes)
                // The reason recorded at rejection time this frame (never a recycled
                // earlier success string); else no candidate reached the matcher.
                std::snprintf(g.stats.insertion_last_miss, sizeof g.stats.insertion_last_miss,
                    "frame=%llu rejects=%u %s", (unsigned long long)g.frame, g.frame_rejects,
                    g.frame_reject_text[0] ? g.frame_reject_text
                                           : "no candidate reached the matcher (no read of the scene colour after its last write was seen in a scene recording)");
            if (g.insertion_frame.decision.writes && g.submitted_frame != g.frame) {
                char why[200];
                std::snprintf(why, sizeof why, "Inline DLAA missed this frame (%s).",
                              g.frame_reject_text[0] ? "the scene boundary did not match the learned one; see j2_last_miss" : "no boundary candidate");
                reason(why); // not the previous frame's "running" text
            }
            g.stats.active = g.submitted_frame == g.frame;
        }
        if (g.submitted_frame == g.frame && g.submitted_boundary.color &&
            g.stats.inline_late_writes + g.stats.post_scene_batches > g.route_prev_late_class) {
            // A once-terminal boundary can become intermediate when an optional
            // scene pass appears. Withdraw every cached alias matching the actual
            // executed prefix; otherwise FindBoundary rescues it forever despite
            // the entry profile learning "middle", and the route cycles 3 on/2 off.
            // Do this only after submission and observed later writes. The current
            // completed frame still teaches its true final boundary below.
            int kept = 0;
            for (int i = 0; i < g.delivered_shape_count; ++i) {
                if (na::j2::MatchesBoundary(g.delivered_shapes[i], g.submitted_boundary.color,
                        g.submitted_boundary.depth, g.submitted_boundary.decision)) {
                    ++g.stats.entry_shapes_retired;
                } else g.delivered_shapes[kept++] = g.delivered_shapes[i];
            }
            g.delivered_shape_count = kept;
            g.stats.entry_shapes = static_cast<uint32_t>(kept);
        }
        g.submitted_boundary = {};
        if (g.insertion_frame.color) {
            g.insertion_learned = g.insertion_frame;
            g.learned_delivered = g.submitted_frame == g.frame;
            if (g.submitted_frame == g.frame && g.stats.inline_late_writes + g.stats.post_scene_batches == g.route_prev_late_class) {
                // Remember only deliveries that survived the remaining observed scene work.
                const auto same = [](const State::LearnedInsertion& a, const State::LearnedInsertion& b) {
                    return a.color == b.color && a.depth == b.depth && a.decision.final_candidate == b.decision.final_candidate &&
                           a.decision.final_transition == b.decision.final_transition && a.decision.boundary_writer == b.decision.boundary_writer &&
                           a.decision.writer_occurrence == b.decision.writer_occurrence && a.decision.destination == b.decision.destination &&
                           a.decision.pipeline == b.decision.pipeline;
                };
                int at = g.delivered_shape_count < State::kShapes ? g.delivered_shape_count : State::kShapes - 1;
                for (int k = 0; k < g.delivered_shape_count; ++k) if (same(g.delivered_shapes[k], g.insertion_frame)) { at = k; break; }
                for (int k = at; k > 0; --k) g.delivered_shapes[k] = g.delivered_shapes[k - 1];
                g.delivered_shapes[0] = g.insertion_frame;
                if (at == g.delivered_shape_count && g.delivered_shape_count < State::kShapes) ++g.delivered_shape_count;
                g.stats.entry_shapes = static_cast<uint32_t>(g.delivered_shape_count);
            }
        }
        {
            // Placement profile: label this frame's consumers from the submission-ordered
            // writes and reads (facts once the frame is closed) and learn their classes.
            if (g.frame_seq_complete && !g.frame_seq.empty() && g.scene_w) {
                g.entries.Observe(g.frame_seq,true,g.frame);
                g.stats.entry_keys=static_cast<uint32_t>(g.entries.Size());g.stats.entry_ctx_keys=static_cast<uint32_t>(g.entries.ContextSize());
                std::vector<na::j2::Labelled> labels;
                na::j2::LabelFrame(g.frame_seq, g.scene_w, g.scene_h, labels);
                for (const auto& lab : labels) g.profile.Observe(lab, g.frame);
                ++g.stats.labelled_frames;
            } else if (!g.frame_seq.empty()) {
                ++g.stats.unlabelled_frames;
            }
            if (g.submitted_frame == g.frame && g.stats.inline_late_writes + g.stats.post_scene_batches > g.route_prev_late_class) note_late_frame();
            // A class-triggered DLAA followed by more scene content: demote that class now.
            if (g.class_fired && g.submitted_frame == g.frame && g.stats.inline_late_writes + g.stats.post_scene_batches > g.route_prev_late_class) {
                // The route tolerates an isolated misplacement; the pattern that caused it
                // does not keep its acceptance.
                g.profile.Contradict(g.fired_class, g.fired_producer, g.frame, g.fired_context);
                if (g.fired_class.op == na::j2::Op::Barrier) ++g.stats.barrier_contradictions;
                else ++g.stats.class_contradictions;
            }
            g.route_prev_late_class = g.stats.inline_late_writes + g.stats.post_scene_batches;
            g.class_fired = false;
            g.fired_mode = 0;
            g.fired_barrier_event = false;
            g.frame_seq.clear();
            g.frame_seq_complete = true;
            na::observe::ResetDerived();
            g.stats.profile_accepted = g.profile.AcceptedCount();
            g.stats.profile_rejected = g.profile.RejectedCount();
            g.stats.profile_ambiguous = g.profile.AmbiguousCount();
            g.stats.profile_entries = static_cast<uint32_t>(g.profile.Size());
            g.stats.profile_forgotten = g.profile.Evictions();
            // An inline recording that was never submitted within two frames is released
            // (its capture slot retired; the frame already counted as missed).
            if (g.inl.valid && g.frame >= g.inl.frame + 2) {
                na::capture::j2::Discard(g.inl.history.capture, true);
                g.inl.history.capture = 0;
                g.inl.valid = false; g.inl_redirected = false;
                ++g.stats.expired_inline;
            }
        }
        g.insertion_frame = {};
        update_window(g.submitted_frame == g.frame);
        // I1.4: what the Present-time source may use for the frame that closes now.
        g.pcam = {};
        if (g.jit.valid && g.jit.applied && g.jit.frame == g.frame) {
            const auto L = g.jit.layout ? na::camera::Layout::ColumnMajor : na::camera::Layout::RowMajor;
            const std::vector<uint8_t> jb(g.jit.jvp[g.jit.layout], g.jit.jvp[g.jit.layout] + 64);
            const na::camera::Matrix m = na::camera::LoadMatrix(jb, 0, L);
            na::camera::Candidate c{};
            if (na::camera::ViewProjection(m, c)) {
                g.pcam.valid = true; g.pcam.frame = g.frame; g.pcam.vp = m;
                g.pcam.px[0] = g.jit.px[0]; g.pcam.px[1] = g.jit.px[1];
            }
        }
        g.depth_clears_closed = g_depth_clears.exchange(0, std::memory_order_relaxed);
        {
            uint64_t dsel = 0, csel = 0;
            na::observe::GetLiveSelection(&dsel, &csel);
            g_clear_watch.store(dsel, std::memory_order_relaxed);
        }
        g.stats.depth_clears_last = g.depth_clears_closed;
        // Stability gate: judge the frame that just ended.
        if (g.q_attempt_frame.load(std::memory_order_relaxed)==g.frame) {
            if (g.q_ok_frame.load(std::memory_order_relaxed)==g.frame) ++g.q_run;
            else { if (g.q_run>=g_quality_warmup) g_nb.q_drops.fetch_add(1,std::memory_order_relaxed); g.q_run=0; }
        }
        depth_frame_end_locked();
        taa12_frame_end(g.frame);
        g.wwii_submitted_camera = {};
        g.native_deferred = {};
        if (g.before.waiting) { // the next picture has its number and its sample already
            swap_picture();
            g.before.waiting = false;
        } else begin_picture();
        g.clock.Present();
        if (g.clock.Drawing() != g.frame) g.clock.Restart(g.frame);
        update_draw_replay();
        update_depth_reads();
        {
            const bool changed = g.early.Shown();
            g_early_open.store(g.early.Open(), std::memory_order_relaxed);
            static uint64_t said_at = 0;
            if (changed) said_at = g.frame;
            if (changed || (g.early.Open() && g.frame == said_at + 600))
                na::eventlog::Emit("picture_clock", "api=dx12 next_picture_numbered_early=%d at_its_clear=%llu at_its_reader=%llu given_before_present=%llu why=\"%s\"",
                                   g.early.Open() ? 1 : 0, static_cast<unsigned long long>(g.early_at_clear),
                                   static_cast<unsigned long long>(g.early_at_reader), static_cast<unsigned long long>(g.early_given),
                                   !changed ? "600 pictures later" : g.early.Open() ? "this game records its next picture before it shows the current one"
                                                                                    : "the next picture went to the graphics card before the current one was shown; counted by Presents again for a while");
        }
        if (g.scene_batches_cur) {
            g.batch_hist[g.batch_hist_n++ % 16] = static_cast<uint8_t>(g.scene_batches_cur > 255 ? 255 : g.scene_batches_cur);
            uint32_t votes[256] = {};
            const uint32_t n = g.batch_hist_n < 16 ? g.batch_hist_n : 16;
            for (uint32_t i = 0; i < n; ++i) ++votes[g.batch_hist[i]];
            uint32_t best = 0;
            for (uint32_t c = 1; c < 256; ++c) if (votes[c] > votes[best]) best = c;
            g.scene_batches_target = best;
            g.stats.scene_batches = g.scene_batches_cur;
            g.stats.scene_batches_target = best;
            if (g.scene_batches_cur > g.stats.scene_batches_max) g.stats.scene_batches_max = g.scene_batches_cur;
        }
        g.scene_batches_cur = 0;
    } else if (receipt) {
        *receipt = {};
    }
}

namespace {
void shutdown_locked();
uint64_t source_id(const ID3D12CommandQueue* queue) { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(queue)); }
// The game draws its scene on another queue, or on another device (core/source_follow.hpp says when). Moves there once
// the graphics card has finished what was given on the old one; until then the game's frames pass untouched and this is
// asked again at its next submission. Never waits. g.m held.
void follow_locked(ID3D12CommandQueue* queue, bool lost)
{
    ComPtr<ID3D12Device> device;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || !device || FAILED(device->GetDeviceRemovedReason())) return;
    const bool same = device.Get() == g.device.Get() && queue->GetDesc().Type == g.queue->GetDesc().Type;
    if (!lost) {
        const uint64_t done = g.fence ? g.fence->GetCompletedValue() : UINT64_MAX;
        if ((done != UINT64_MAX && done + 1 < g.fence_next) || !small_idle()) return;
    }
    if (!na::j2::flow::LeaveOthers(device.Get(), queue)) return;
    if (same) {
        if (g.inl.valid) na::capture::j2::Discard(g.inl.history.capture, true);
        g.inl.valid = false; g.inl_redirected = false;
        g.waiting_scene = {};
        g.scene_batches_target = 0;
        g.queue = queue;
        g.resume_reset = true; // no picture of the old queue goes into the new one's history
        ++g.stats.history_resets;
    } else {
        if (!na::dlss::LeaveOtherDevice(device.Get())) { reason("The game moved to another graphics device: DLAA is letting go of the old one."); return; }
        const uint64_t frame = g.frame;
        shutdown_locked();
        g_small = SmallRing{};
        g.frame = frame; // the count goes on: other parts compare it
        g.clock.Restart(frame);
        g.latched = false;
        StartRetry().Open();
        g.resume_reset = true;
    }
    g.follow.Moved();
    na::eventlog::Emit("j2_source", "api=dx12 the game draws its scene on another %s%s: DLAA follows it, with the settings and the level it had",
                       same ? "queue" : "device", lost ? " (the old one was lost)" : "");
}
}

void Execute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists, ExecuteFn forward)
{
    // A layer between the game and the driver (the debug layer, a capture tool, an overlay that wraps the queue) can
    // pass a submission we forward back through this hook on the same thread, while g.m is still held: that inner call
    // is our own forwarding, and only goes on.
    static thread_local bool t_inside = false;
    if (t_inside) {
        forward(queue, count, lists);
        return;
    }
    struct Inside { Inside() { t_inside = true; } ~Inside() { t_inside = false; } } inside;
    if (forward) g_forward.store(forward, std::memory_order_relaxed);
    // Whatever way this submission goes on, the pieces kept out of DLSS's picture are laid on before the scene is read.
    forward = [](ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* l) { late_overlays12::Submit(q, n, l, g_forward.load(std::memory_order_relaxed)); };
    if (lists && count) { try { trace_submit(queue, count, lists); } catch (...) {} }
    if (lists && count) { try { live_hud_submitted(count, lists); } catch (...) {} } // live Frame Generation: queue order is certain here
    if (!na::settings::EffectsReady() || !g.enabled.load(std::memory_order_relaxed) || Paused() || !queue || !lists || !count) {
        forward(queue, count, lists);
        return;
    }
    const na::observe::HostWorkScope host; // our objects and our list are never observed as the game's
    na::stall::Step waiting("DX12: waiting for DLAA work on another thread");
    SubmissionLock lock(g.m, count, lists);
    waiting.End();
    const na::stall::Step working("DX12: DLAA's own work beside the game's submission");
    if (g.device && g.queue && queue != g.queue.Get() && queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        const bool lost = FAILED(g.device->GetDeviceRemovedReason());
        if (lost) g.follow.Other(source_id(queue), g.frame, true);
        if (g.follow.Due(source_id(queue), lost)) follow_locked(queue, lost);
    }
    if (g.latched && retryable_latch_due()) g.latched = false;
    if (g.latched) {
        g.stats.active = false;
        lock.unlock();
        forward(queue, count, lists);
        return;
    }
    ++g.stats.submissions;
    {
        // [j2] route=auto|between|inline (diagnostic overrides); legacy inline=1 = inline override.
        const uint32_t rm = na::settings::Get().j2_route.load();
        const na::j2::RouteMode mode = rm == 1 ? na::j2::RouteMode::ForceBetween
                                     : (rm == 2 || na::settings::Get().j2_inline.load()) ? na::j2::RouteMode::ForceInline
                                     : na::j2::RouteMode::Auto;
        g.router.SetMode(mode);
        apply_route_locked(queue);
    }
    uint64_t selected_depth = 0, selected_color = 0;
    bool requires_screen = false;
    na::observe::GetLiveSelection(&selected_depth, &selected_color, &requires_screen);
    if (requires_screen && !selected_color && !g.device && native_discovery_enabled() &&
        queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        uint64_t depth = 0, color = 0;
        na::observe::GetScreenSelection(&depth, &color);
        for (UINT i = 0; color && depth && i < count; ++i) {
            if (!lists[i] || !na::observe::ListRendersTo(lists[i], color, depth)) continue;
            ensure_device(queue);
            break;
        }
    }
    depth_batch_open_locked(lists, count, selected_depth);
    if(vpj_mode()&&selected_depth)for(UINT i=0;i<count;++i){
        const auto sample = na::observe::ListSceneViewportJitter(lists[i], selected_depth);
        if (sample.packed) {
            if (g.vpj_submitted_frame != g.frame || g.vpj_submitted_depth != selected_depth) g.vpj_submitted.Clear();
            g.vpj_submitted.Include(sample);
            g.vpj_submitted_frame = g.frame;
            g.vpj_submitted_depth = selected_depth;
        }
    }
    if (selected_color && selected_color != g.scene_color_id) {
        // A different scene image: its size is the class reference; the old profile does not apply.
        g.scene_color_id = selected_color;
        g.scene_single_subresource = false;
        g.scene_w = g.scene_h = 0;
        g.profile.Clear();
        g.entries.Clear();
        ComPtr<ID3D12Resource> c;
        c.Attach(na::observe::AcquireResource(selected_color));
        if (c) {
            const D3D12_RESOURCE_DESC cd = c->GetDesc();
            g.scene_single_subresource = cd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && cd.MipLevels == 1 && cd.DepthOrArraySize == 1;
            g.scene_w = static_cast<uint32_t>(cd.Width);
            g.scene_h = cd.Height;
        }
    }
    na::wwii::SceneCameraReceipt scene_camera_to_submit;
    UINT after_last_selected_write = 0;
    if (selected_color && selected_depth) for (UINT i = 0; i < count; ++i) {
        if (!lists[i]) continue;
        const auto id = na::observe::IdOf(lists[i]);
        const auto decision = na::observe::ListInsertionDecision(lists[i], selected_color);
        if (decision.truncated || decision.states_unknown) {
            // Name a list that reached a limit. A truncated one leaves the frame unknown: without this it
            // looked like a list that never touches the scene, and DLAA waited for ever without a reason.
            if (decision.truncated) g.frame_seq_complete = false;
            static uint64_t seen[2]; // submissions are serialized by our lock
            const uint64_t n = ++seen[decision.truncated ? 0 : 1];
            if (n == 1 || n % 4096 == 0)
                na::eventlog::Emit("command_list_limit", "api=dx12 list=%llu what=\"%s\" times=%llu", (unsigned long long)id,
                                   decision.truncated ? "more scene reads and target changes than are kept; the frame is not used"
                                                      : "resource states not fully known", (unsigned long long)n);
        }
        if (decision.writes) after_last_selected_write = i + 1;        if (decision.writes && g.scene_w && g.scene_h) { // I1.1: this frame's scene was drawn at this size
            g.stats.seen_scene_w = g.scene_w; g.stats.seen_scene_h = g.scene_h; g.stats.seen_scene_frame = g.frame;
        }
        if ((decision.writes || decision.all_reads) && g.frame_seq_complete) {
            // Placement profile: this list's writes and consumers, in submission order.
            // 512 events silently dropped later lists in the Sniper frames and
            // taught early barriers as final ones. Bound the complete frame, and
            // never train on an unmarked prefix when that bound is exceeded.
            if (!na::observe::ListColorEvents(lists[i], selected_color, g.frame_seq)) g.frame_seq_complete = false;
            constexpr size_t kMaxFrameEvents = 16384;
            if (g.frame_seq.size() > kMaxFrameEvents) {
                g.frame_seq.resize(kMaxFrameEvents);
                g.frame_seq_complete = false;
                static uint64_t seen = 0;
                if (++seen == 1 || seen % 4096 == 0)
                    na::eventlog::Emit("command_list_limit", "api=dx12 list=%llu what=\"the frame's lists together hold more scene reads and target changes than are kept\" times=%llu",
                                       (unsigned long long)id, (unsigned long long)seen);
            }
        }
        {
            // Structure for the route selector, in submission order.
            na::j2::ListSummary sum;
            sum.renders_scene = na::observe::ListRendersTo(lists[i], selected_color, selected_depth);
            sum.color_writes = decision.writes;
            sum.reads = decision.all_reads + decision.derived_reads; // a read of a copy of the scene continues its chain
            sum.reads_after_last_write = decision.final_candidate ? 1u : 0u;
            sum.consumed_after_last_write = decision.consumed_after_last_write;
            sum.clears_color = g.scene_single_subresource && decision.cleared_full_view;
            sum.boundary_signature = na::j2::BoundarySignature(decision);
            g.frame_agg.AddList(sum);
            if (sum.renders_scene && g.device) { // moved to at the next submission (follow_locked)
                if (g.queue.Get() == queue) g.follow.Bound();
                else g.follow.Other(source_id(queue), g.frame, false);
            }
            if (sum.renders_scene) {
                if (g.inline_mode && g.queue.Get() == queue && g.wwii_scene_camera.load(std::memory_order_relaxed) && vpj_mode()) {
                    const uint32_t submitted_writes = g.wwii_submitted_camera.Matches(g.frame, selected_color, selected_depth) ?
                        g.wwii_submitted_camera.writes : 0;
                    if (decision.writes > std::max(submitted_writes, scene_camera_to_submit.writes)) {
                        const auto camera = wwii_scene_camera(lists[i], selected_color, selected_depth, decision.writes);
                        if (camera.writes) scene_camera_to_submit = camera;
                    }
                }
                // Present must be attributable to learn, and every route needs DLSS:
                // start it here (host-work scope), never from Present.
                if (!g.device) ensure_device(queue);
                if (g.device && g.queue.Get() == queue && !g.dlss_ready && g.dlss_tried_frame != g.frame) {
                    g.dlss_tried_frame = g.frame;
                    dlss_on();
                }
            }
        }
        if ((decision.writes || decision.all_reads) && g.insertion_trace_used < sizeof g.insertion_trace - 160) {
            const int n = std::snprintf(g.insertion_trace + g.insertion_trace_used, sizeof g.insertion_trace - g.insertion_trace_used,
                " L%llu:w%u/r%u/f%u/d%llu/p%llu/b%llu:%u%s", (unsigned long long)id, decision.writes,
                decision.all_reads, decision.final_candidate, (unsigned long long)decision.destination,
                (unsigned long long)decision.pipeline, (unsigned long long)decision.boundary_writer,
                decision.writer_occurrence, g.inl.valid && g.inl.list == lists[i] ? "*" : "");
            if (n > 0) g.insertion_trace_used += static_cast<size_t>(n);
        }
        if (!na::observe::ListRendersTo(lists[i], selected_color, selected_depth)) continue;
        // Command-list objects are pooled/reused. Learn the last scene-writing
        // recording in SUBMISSION order across this frame, not the prior job
        // assigned to this particular object. A later write-only list invalidates
        // an earlier consumer; a later consumer after that write replaces it.
        if (decision.writes) {
            if (g.insertion_frame.decision.final_candidate != decision.final_candidate)
                ++g.stats.insertion_changes;
            // Learned in SUBMISSION order from recordings actually submitted (the team #4);
            // a recording that is never submitted cannot replace the learned anchor.
            g.insertion_frame = {selected_color, selected_depth, decision};
        }
        ++g.stats.insertion_traces;
        if (decision.candidates) {
            g.stats.insertion_list = id;
            g.stats.insertion_reads = decision.candidates;
            g.stats.insertion_final = decision.final_candidate;
            g.stats.insertion_writes = decision.writes;
            g.stats.insertion_destination = decision.destination;
            g.stats.insertion_pipeline = decision.pipeline;
        }
    }
    const bool lighting_owns = g.placement_lighting && g.placement_trial.UsesCandidate() &&
        g_trace.active_lighting.load(std::memory_order_acquire) == g.placement_lighting &&
        g.placement_trial.Matches({selected_color, selected_depth, g.router.Current().history_generation,
                                   na::observe::LiveSelectionVersion(), g.placement_lighting});
    // An inline recording is committed when its list is submitted, whatever the route: DLAA at the game's temporal
    // pass is recorded in the list that holds that pass, also when the scene reaches it between lists.
    if (g.inline_mode || lighting_owns || g.inl.valid) {
        // Count actual observed writes after our insertion, including later
        // lists without the scene depth bound. This is not a full-overwrite claim.
        bool after = g.submitted_frame == g.frame;
        for (UINT i = 0; i < count; ++i) {
            if (!lists[i]) continue;
            const bool lighting = g.inl.history.referee_lighting_reader &&
                (g.inl.valid || g.placement_submitted == g.frame);
            const auto color = lighting ? g.inl.color : selected_color;
            const auto d = na::observe::ListInsertionDecision(lists[i], color);
            if (g.inl.valid && lists[i] == g.inl.list && na::observe::ListRecording(lists[i]) == g.inl.rec) {
                if (d.writes > g.inl.writes) { g.stats.inline_late_writes += d.writes - g.inl.writes; note_late_writer(lists[i], color, g.inl.writes, 1, d.writes - g.inl.writes); }
                after = true;
            } else if (after) { g.stats.inline_late_writes += d.writes; if (d.writes) note_late_writer(lists[i], color, 0, 2, d.writes); }
        }
        // Inline mode: no J2 list is inserted; DLAA is already inside the game's list.
        // Its history is committed when that list is actually submitted.
        bool has = false;
        UINT consumer_at = 0;
        if (g.inl.valid)
            for (UINT i = 0; i < count && !has; ++i)
                if ((has = lists[i] == g.inl.list && na::observe::ListRecording(lists[i]) == g.inl.rec)) consumer_at = i;
        // The team bafa40a: a native delivery recorded before its separate scene producer
        // was submitted is valid only if that producer recording executes first on
        // this queue: submitted here earlier, or earlier in this same batch.
        bool producer_order = true;
        const char* producer_refusal = nullptr;
        if (has && g.inl.history.native_delivery && g.inl.producer) {
            producer_order = g.inl.producer.Ready(queue);
            for (UINT j = 0; j < consumer_at && !producer_order; ++j)
                producer_order = lists[j] && uint64_t(na::observe::IdOf(lists[j])) == g.inl.producer_list && na::observe::ListRecording(lists[j]) == g.inl.producer_rec;
            if (!producer_order) producer_refusal = "The scene producer was not submitted before the upscale list on this queue.";
        }
        // Delivery target written again later in the same recording than the delivery.
        uint32_t later_dest_writes = 0;
        if (has && g.inl.history.native_delivery && g.inl.dest) {
            const auto w = na::observe::ListInsertionDecision(lists[consumer_at], g.inl.dest).writes;
            if (w > g.inl.dest_writes) later_dest_writes = w - g.inl.dest_writes;
        }
        if (has && g_taa12_commit.op && g_taa12_commit.list == uint64_t(na::observe::IdOf(lists[consumer_at])) &&
            g_taa12_commit.recording == g.inl.rec)
            taa12_submitted();
        const bool lighting_binding_changed = has && g.inl.history.referee_lighting_reader &&
            na::observe::RefreshNativeOperation(*g.inl.history.referee_lighting_reader) != 0;
        if (lighting_binding_changed) g.placement_unproved = g.frame;
        jitter_batch(lists, count);
        bool ahead = false;
        for (UINT i = 0; i < count; ++i) { // was a reader in this batch refused under an earlier frame number?
            if (!lists[i]) continue;
            const uint64_t rec = na::observe::ListRecording(lists[i]);
            for (const auto& r : g.refused_readers)
                if (rec && r.list == lists[i] && r.rec == rec && r.frame != g.frame) {
                    g.frame_handoff |= r.by_submitted ? kHoEarlyVsSubmit : kHoEarlyVsInline;
                    ahead = true;
                } else if (rec && r.list == lists[i] && r.rec == rec && r.by_submitted) g.frame_handed_early = true;
        }
        if (ahead) g.early.Proof();
        for (UINT i = 0; i < count; ++i)
            if (lists[i] && na::observe::ListReferences(lists[i], selected_depth) &&
                !na::observe::ListRootConstantBuffers(lists[i]).empty())
                g.inline_camera_submitted = true;
        ID3D12GraphicsCommandList* ours = nullptr;
        PendingHistory pending;
        int before=lighting_owns ? -1 : record_deferred_native(queue,lists,count,&ours,pending);
        ft(" |");
        const bool placement_candidate = g.placement_trial.UsesCandidate() && !g.placement_lighting && !window_now() && !window_frame_now() &&
            settings::Get().referee_enabled.load(std::memory_order_relaxed) &&
            g.placement_trial.Matches({selected_color, selected_depth, g.router.Current().history_generation,
                                       na::observe::LiveSelectionVersion()});
        if (before<0 && !lighting_owns && !g_native_reduced.load(std::memory_order_relaxed) && !verified_native_reader() && !g.inl.valid &&
            g.submitted_frame != g.frame && g.queue.Get() == queue && g.dlss_ready &&
            selected_color && selected_depth && g.router.Mode() == na::j2::RouteMode::Auto)
            before=record_between_consumer(lists,count,selected_color,selected_depth,&ours,pending,placement_candidate,after_last_selected_write);
        else if (before<0 && !g_native_reduced.load(std::memory_order_relaxed))
        {
            g.frame_handoff |= g.inl.valid ? kHoBlockedInline : g.submitted_frame == g.frame ? kHoBlockedOwned : kHoBlockedOther;
            ft("x%c", g.inl.valid ? 'I' : g.submitted_frame == g.frame ? 'O' : g.queue.Get() != queue ? 'q' : !g.dlss_ready ? 'd'
                          : !(selected_color && selected_depth) ? 's' : 'm');
        }
        if (before >= 0) {
                std::vector<ID3D12CommandList*> batch(lists, lists + count);
                batch.insert(batch.begin() + before, ours);
                Slot& slot = g.slots[g.slot];
                g.slot = (g.slot + 1) % kRing;
                na::dlss::BeforeExecute(queue, static_cast<UINT>(batch.size()), batch.data());
                forward(queue, static_cast<UINT>(batch.size()), batch.data());
                na::dlss::OnExecuted(queue, static_cast<UINT>(batch.size()), batch.data());
                g.tracker = pending.tracker;
                if (pending.has_interlopers) g.interlopers = pending.interlopers;
                g.eval_selection_version = pending.selection_version;
                committed_sources(pending);
                picture_submitted(g.frame);
                if (pending.referee_handoff) g.placement_submitted = g.frame;
                if (!pending.keep_reset) g.resume_reset = false;
                g.stats.active = true;
                ++g.stats.frames;
                if (pending.native_delivery) { ++g.stats.native_deliveries; native_delivery_submitted(true,nullptr,0,g.frame); }
                else ++g.stats.between_observed;
                if (pending.cut) ++g.stats.cuts;
                for (UINT i = static_cast<UINT>(before); i < count; ++i)
                    if (lists[i]) g.stats.inline_late_writes += na::observe::ListInsertionDecision(lists[i], selected_color).writes;
                slot.fence_value = g.fence_next++;
                queue->Signal(g.fence.Get(), slot.fence_value);
                na::capture::j2::Submitted(pending.capture, queue, g.stats.submissions, pending.recovery_tools, pending.recovery_applied);
                na::j2::compute_flow::Committed(pending.compute_flow);
                na::j2::compute_flow::Committed(pending.compute_flow_prime);
                reason(pending.native_delivery ? "Native scene DLSS reconstructed between the upscale and the game's next list." :
                    "Live DLAA is running before a learned post-processing consumer in a separate list.");
                return;
        }
        na::capture::j2::Discard(pending.capture, false);
        const auto resolved = has && queue == g.queue.Get() && producer_order && !lighting_binding_changed && g.inl.frame == g.frame
            ? g.inl.history.resolved_raster : na::observe::ResolvedRaster{};
        if (has) g.def_given = g.inl.frame;
        lock.unlock();
        forward(queue, count, lists);
        if (resolved.sample) na::observe::SubmitResolvedRaster(resolved);
        if (!has && !scene_camera_to_submit.writes) return;
        lock.lock();
        // A recording only contributes its pose after forwarding the work on
        // the scene queue. If Present closed the frame meanwhile, drop it.
        if (scene_camera_to_submit.Matches(g.frame, selected_color, selected_depth) &&
            (!g.wwii_submitted_camera.Matches(g.frame, selected_color, selected_depth) ||
             scene_camera_to_submit.writes > g.wwii_submitted_camera.writes))
            g.wwii_submitted_camera = scene_camera_to_submit;
        if (!has) return;
        g.tracker = g.inl.history.tracker;
        if (g.inl.history.has_interlopers) g.interlopers = g.inl.history.interlopers;
        g.eval_selection_version = g.inl.history.selection_version;
        committed_sources(g.inl.history);
        g.submitted_boundary = g.inl.boundary;
        if (g.inl.history.native_delivery) { native_delivery_submitted(producer_order, producer_refusal, later_dest_writes, g.frame); probe_submitted(g.inl.frame, producer_order); }
        if (g.inl.history.native_delivery && producer_order) ++g.stats.native_deliveries;
        picture_submitted(g.frame);
        if (g.inl.history.referee_handoff && producer_order && !later_dest_writes && !lighting_binding_changed)
            g.placement_submitted = g.frame;
        if (!g.inl.history.keep_reset) g.resume_reset = false;
        // A delivery that read an unwritten depth snapshot: its history is not trusted.
        if (!producer_order || lighting_binding_changed) g.resume_reset = true;
        if (g.inl.history.cut) ++g.stats.cuts;
        ++g.stats.frames;
        ++g.stats.inline_frames;
        if (g.stats.inline_jitter_x != 0 || g.stats.inline_jitter_y != 0) ++g.stats.inline_jittered;
        g.stats.active = true;
        g.slots[g.inl.slot].fence_value = g.fence_next++;
        queue->Signal(g.fence.Get(), g.slots[g.inl.slot].fence_value);
        if (g.inl_redirected) { g_nb.redirect_submitted.fetch_add(1, std::memory_order_relaxed); g.inl_redirected = false; }
        na::capture::j2::Submitted(g.inl.history.capture, queue, g.stats.submissions, g.inl.history.recovery_tools, g.inl.history.recovery_applied);
        na::j2::compute_flow::Committed(g.inl.history.compute_flow);
        na::j2::compute_flow::Committed(g.inl.history.compute_flow_prime);
        g.inl.history.capture = 0;
        g.inl.valid = false;
        reason(g_native_reduced.load(std::memory_order_relaxed)?"Native scene DLSS reconstructed at full output before later game draws.":
            "Live DLAA is running inside the game's scene list (post-processing shares it).");
        return;
    }
    if (requires_screen) {
        if (!selected_color) reason("Waiting for the active scene rectangle to reach the screen.");
        lock.unlock();
        forward(queue, count, lists);
        return;
    }
    if (g.router.Current().route != na::j2::Route::Between) {
        // Observing, or a route that J2 does not run between lists (none / interceptor).
        const auto& d = g.router.Current();
        char why[200];
        std::snprintf(why, sizeof why, "%s %s", d.route == na::j2::Route::None ? "Choosing where DLAA belongs:" : "Route:", d.reason);
        reason(why);
        if (d.route == na::j2::Route::None) { // still observing: say in the status line whether a scene was chosen at all
            uint64_t ds = 0, cs = 0;
            na::observe::GetLiveSelection(&ds, &cs);
            if (!ds || !cs) ++g.stats.no_selection;
        }
        lock.unlock();
        forward(queue, count, lists);
        return;
    }
    if (g.submitted_frame == g.frame) {
        ++g.stats.duplicate_submissions;
        uint64_t dsel = 0, csel = 0;
        na::observe::GetLiveSelection(&dsel, &csel);
        if (g.jitter_on) count_post_dlaa(lists, 0, count, dsel); // later batches of a frame whose DLAA already ran
        // Scene drawing after our DLAA (this frame's insertion was too early): counted so
        // the next frame inserts after it, and reported (post_scene).
        if (dsel && csel) {
            // A batch that CLEARS the colour starts the image over (a repeat or another
            // view), not more of the same scene: not counted. A depth clear alone is
            // fine (first-person weapons are drawn that way onto the same image).
            bool scene_here = false, restarts = false;
            for (UINT i = 0; i < count; ++i) {
                if (!lists[i]) continue;
                if (na::observe::ListRendersTo(lists[i], csel, dsel)) {
                    scene_here = true;
                    if (na::observe::ListClearsTarget(lists[i], csel)) restarts = true;
                }
            }
            if (scene_here && !restarts) {
                ++g.scene_batches_cur; ++g.stats.post_scene_batches;
                for (UINT i = 0; i < count; ++i)
                    if (lists[i] && na::observe::ListRendersTo(lists[i], csel, dsel)) { note_late_writer(lists[i], csel, 0, 3, 1); break; }
            }
        }
        lock.unlock();
        forward(queue, count, lists);
        return;
    }
    uint64_t depth_id = 0, color_id = 0;
    na::observe::GetLiveSelection(&depth_id, &color_id);
    jitter_batch(lists, count); // J1, before anything in this batch is forwarded
    if (!depth_id || !color_id) {
        ++g.stats.no_selection;
        reason("Waiting for discovery to choose the scene depth and colour.");
        lock.unlock();
        forward(queue, count, lists);
        return;
    }
    int scene = -1;
    bool before_reader = false, restarts = false;
    for (UINT i = 0; i < count; ++i) {
        // Prefer the last scene writer BEFORE the first explicit downstream
        // reader (AA, tonemap, etc.). A postprocess list may rebind the scene RTV
        // at its end; that rebind must not move us past its earlier read.
        if (lists[i] && scene >= 0 && na::observe::ListSamplesTexture(lists[i], color_id)) {
            before_reader = true;
            break;
        }
        if (lists[i] && na::observe::ListRendersTo(lists[i], color_id, depth_id)) {
            scene = static_cast<int>(i);
            if (na::observe::ListClearsTarget(lists[i], color_id)) restarts = true;
        }
    }
    // A batch that clears the colour starts the image over: it is scene batch 1 again.
    if (scene >= 0) g.scene_batches_cur = restarts ? 1 : g.scene_batches_cur + 1;
    // More scene batches are expected this frame (the last frame had them) and
    // post-processing has not started: DLAA waits for the last one.
    const bool wait_later = scene >= 0 && g.scene_batches_cur < g.scene_batches_target;
    ID3D12GraphicsCommandList* ours = nullptr;
    PendingHistory pending;
    // P4-0b: the flow pair needs a GPU wait between our pre list and our DLAA list.
    // Without the diagnostic split switch that is only done when no game list follows
    // the scene list in this submission (the game's lists keep their grouping).
    na::j2::flow::Ticket flow_ticket;
    const bool flow_pair_ok = scene >= 0 && (static_cast<UINT>(scene) + 1 == count || na::j2::flow::AllowSplit());
    if (scene < 0) {
        ++g.stats.no_scene_list;
    } else if (wait_later) {
        ++g.stats.waited_batches;
    } else if (!ensure_device(queue)) {
        // reason set
    } else {
        if (!dlss_on()) {
            // reason set
        } else if (record(lists, static_cast<UINT>(scene), depth_id, color_id, &ours, pending, nullptr, nullptr, nullptr, 0,
                          &flow_ticket, flow_pair_ok)) {
            g.stats.later_passes = na::observe::ListTargetsAfter(lists[scene], color_id, depth_id);
        } else if (window_frame_now()) {
            // Projection window: whatever stopped DLSS this frame, the corner must not reach the
            // screen clipped. Repeat the last result.
            na::capture::j2::Discard(pending.capture, false);
            na::j2::flow::Abandon(queue, flow_ticket);
            flow_ticket = {};
            pending = PendingHistory{};
            if (record(lists, static_cast<UINT>(scene), depth_id, color_id, &ours, pending, nullptr, nullptr, nullptr, 0, nullptr, false, true))
                ++g.stats.window_repeat_fallbacks;
        }
    }
    if (!wait_later) g.stats.active = ours != nullptr;
    if (scene >= 0 && !wait_later) g.jit.valid = false; // the scene closes this frame's jitter: the next camera block starts a new sample
    if (!ours) {
        na::capture::j2::Discard(pending.capture, false); // our list is reset before any GPU use
        na::j2::flow::Abandon(queue, flow_ticket);        // never leaves the flow engine waiting
        lock.unlock();
        forward(queue, count, lists);
        return;
    }
    if (before_reader) ++g.stats.between_observed; // an observed reader follows in this batch
    else ++g.stats.between_predicted;              // placed after a predicted last scene list
    std::vector<ID3D12CommandList*> batch(lists, lists + count);
    UINT ours_at = static_cast<UINT>(scene) + 1;
    if (flow_ticket.valid) batch.insert(batch.begin() + ours_at++, flow_ticket.pre); // P4-0b pre list, right before ours
    batch.insert(batch.begin() + ours_at, ours);
    const UINT n2 = static_cast<UINT>(batch.size());
    Slot& s = g.slots[g.slot];
    g.slot = (g.slot + 1) % kRing;
    na::dlss::BeforeExecute(queue, n2, batch.data());
    na::j2::flow::Submit(queue, flow_ticket, batch.data(), n2, ours_at, forward); // one forward unless a flow pair is consumed
    if (g.jitter_on) count_post_dlaa(lists, static_cast<UINT>(scene) + 1, count, depth_id); // same batch, after the DLAA list
    // The void D3D12 forward has now submitted our list. Failed recording/NGX
    // attempts above must never replace the previous submitted camera.
    g.tracker = pending.tracker;
    if (pending.has_interlopers) g.interlopers = pending.interlopers;
    g.eval_selection_version = pending.selection_version;
    committed_sources(pending);
    picture_submitted(g.frame);
    if (!pending.keep_reset) g.resume_reset = false;
    ++g.stats.frames;
    if (pending.cut) ++g.stats.cuts;
    if (g.stats.later_passes) {
        char why[160];
        std::snprintf(why, sizeof why, "Live DLAA is running (inserted after the scene list; it draws %u other targets after the scene).", g.stats.later_passes);
        reason(why);
    } else if (before_reader) {
        reason("Live DLAA is running before a later scene-colour reader.");
    } else {
        reason("Live DLAA is running.");
    }
    na::dlss::OnExecuted(queue, n2, batch.data());
    s.fence_value = g.fence_next++;
    queue->Signal(g.fence.Get(), s.fence_value);
    na::j2::flow::Committed(flow_ticket, g.fence.Get(), s.fence_value);
    na::j2::compute_flow::Committed(pending.compute_flow);
    na::j2::compute_flow::Committed(pending.compute_flow_prime);
    na::capture::j2::Submitted(pending.capture, queue, g.stats.submissions, pending.recovery_tools, pending.recovery_applied);
}

int FormatInlineCost(char* out, size_t n)
{
    if (!out || !n) return 0;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    const double us = 1e6 / double(f.QuadPart);
    uint64_t t[kIcCount];
    for (uint32_t i = 0; i < kIcCount; ++i) t[i] = g_ic_ticks[i].exchange(0, std::memory_order_relaxed);
    const uint64_t calls = g_ic_calls.exchange(0, std::memory_order_relaxed), deep = g_ic_deep.exchange(0, std::memory_order_relaxed),
                   mx = g_ic_max.exchange(0, std::memory_order_relaxed);
    return std::snprintf(out, n,
        "j2_inline_cost calls=%llu past_lock=%llu us{pre=%.0f lock_wait=%.0f query=%.0f match=%.0f record=%.0f camera=%.0f evaluate=%.0f after_record=%.0f setup=%.0f copies=%.0f flow=%.0f textures=%.0f game_motion=%.0f motion=%.0f ao=%.0f finish=%.0f} max_call_us=%.0f\r\n",
        (unsigned long long)calls, (unsigned long long)deep, t[kIcPre] * us, t[kIcLock] * us, t[kIcQuery] * us, t[kIcMatch] * us,
        t[kIcRecord] * us, t[kIcCamera] * us, t[kIcEvaluate] * us, t[kIcAfter] * us, t[kIcSetup]*us, t[kIcCopies]*us, t[kIcFlow]*us, t[kIcTextures]*us, t[kIcGameMotion]*us, t[kIcMotion]*us, t[kIcAO]*us, t[kIcFinish]*us, double(mx) * us);
}

bool FoldRefused(uint32_t level) { return level && g_fold.st.refused.load(std::memory_order_relaxed) == level; }
void FoldStatus(char* out, size_t n) { g_fold.st.Format(out, n); }
uint64_t FoldDeliveredFrames() { return g_fold_delivered_frames.load(std::memory_order_relaxed); }

Stats GetStats()
{
    std::lock_guard<std::mutex> lock(g.m);
    g.stats.frame_now = g.frame;
    if (g.game_motion_ok) g.game_motion.Describe(g.stats.game_motion, sizeof g.stats.game_motion);
    na::j2::depth_reads::Format(g.stats.depth_reads, sizeof g.stats.depth_reads);
    if (na::settings::Get().j2_draw_replay.load(std::memory_order_relaxed)) {
        na::observe::DrawReplayStats d{};
        na::observe::GetDrawReplayStats(&d);
        const char* state = !vpj_mode() ? "Requires viewport jitter mode." :
            !g.submitted_frame || g.frame > g.submitted_frame + 2 ? "Waiting for DLAA." :
            g.replay_fed_frame && g.replay_fed_frame + 2 >= g.frame ? "Replay motion available to DLSS." :
            !d.built && d.build_failed ? "Could not prepare a replay pipeline." :
            "Waiting for matching scene draws.";
        std::snprintf(g.stats.draw_replay, sizeof g.stats.draw_replay, "%s", state);
    } else {
        g.stats.draw_replay[0] = '\0';
    }
    return g.stats;
}

namespace {
void shutdown_locked()
{
    taa12_reset();
    g.recovery.Clear();
    g.placement_trial = referee::PlacementTrial{};
    g.placement_submitted = 0;
    g.placement_unproved = 0;
    g.placement_lighting = 0;
    g.recovery_swapchain = nullptr;
    g.depth32.Reset(); g.motion.Reset(); g.provenance.Reset(); g.output.Reset(); g.color_in.Reset(); g.sharp.Reset(); g.jshift.Reset();
    g.msaa = MsaaResolve{};
    for (auto& s : g.slots) { s.list.Reset(); s.alloc.Reset(); s.fence_value = 0; s.native_scale_resources={}; s.late_input_buffer={}; }
    na::j2::flow::Shutdown(); // before the device and J2's fence go
    na::j2::depth_reads::Shutdown(); // the game's views go back to its own depth; the twin's users keep it alive
    na::j2::compute_flow::Reset();
    g.fence.Reset(); g.queue.Reset(); g.device.Reset();
    g.arbiter = na::motion::gpu::Arbiter{};
    na::observe::SetDrawReplay(0, nullptr);
    g.replay = na::j2::replay_motion::Pass{}; g.replay_ok = false; g.replay_fed_frame = 0;
    g.game_motion = na::j2::game_motion::Feed{}; g.game_motion_ok = false; g.game_motion_logged = false; g.game_motion_used = -2;
    g_late_input_copy=LateInputCopy{};
    g_dbg = DebugPass{};
    g_sharpen = sharpen::Pass{};
    g_sharpen_stretched = {};
    g.output_from_sharp = false;
    g_jshift = JitterShift{}; // released here, not in static destruction after D3D12 has gone
    na::observe::SetSceneCoarseShading(0);
    g_fold.pass.Reset(); g_fold.frame_mode = na::fold::Mode::Off; g_fold.rate_set = 0;
    g_small.jshift.Reset();
    g.arbiter_ok = false;
    g.passes_made = false;
    na::fg::HudPaste::Forget();
    {
        auto& start = TheDlssStart();
        int running = DlssStart::Running;
        if (!start.state.compare_exchange_strong(running, DlssStart::Abandoned) && running == DlssStart::Finished) {
            start.passes.reset();
            na::dlss::LetGoUnused(start.device); // started, never used
            start.state.store(DlssStart::Idle, std::memory_order_release);
        }
    }
    g.tracker.Reset();
    g.interlopers.Reset();
    g.cam_f0 = g.cam_f1 = 0;
    g.vpj_submitted = {};
    g.vpj_submitted_depth = g.vpj_submitted_frame = 0;
    g.frame = 1;
    g.submitted_frame = 0;
    g.before = {};
    g.clock.Restart(1);
    g.early = {};
    g_early_open.store(false, std::memory_order_relaxed);
    g.next_cleared = 0;
    g.def_before = {};
    g.def_given = 0;
    g.eval_selection_version = 0;
    g.last_scene_inputs = {};
    g.scene_batches_cur = g.scene_batches_target = 0;
    g.batch_hist_n = 0;
    g.inline_mode = false;
    g.router.Reset();
    g.frame_agg.Reset();
    g.route_prev_late = g.route_prev_post_scene = g.route_prev_no_camera = g.route_prev_no_state = 0;
    g.route_gen_applied = 0;
    g.dlss_ready = false;
    g.dlss_tried_frame = ~0ull;
    g.frame_rejects = 0;
    g.frame_reject_text[0] = 0;
    g.frame_handoff = 0;
    g.handoff_reader[0] = 0;
    g.frame_trace[0] = 0;
    g.frame_trace_used = 0;
    g.frame_owned_entries = 0;
    g.prev_owned_entries = 0;
    for (auto& r : g.refused_readers) r = {};
    g.refused_next = 0;
    g.profile.Clear();
    g.entries.Clear();
    g.waiting_scene = {};
    g.native_scene = {};
    g.native_producers.clear();
    g.native_deferred = {};
    g_native_reduced.store(false);g_native_bridge.store(false);g_native_discovery.store(false);
    {
        std::lock_guard<std::mutex> trace_lock(g_trace.m);
        g_trace.ClearLighting();
    }
    g.jitter_writes.Clear();
    g.frame_seq.clear();
    g.frame_seq_complete = true;
    g.scene_color_id = 0;
    g.scene_w = g.scene_h = 0;
    g.class_fired = false;
    g.route_prev_late_class = 0;
    g.insertion_frame = g.insertion_learned = g.submitted_boundary = {};
    g.learned_delivered = false;
    g.delivered_shape_count = 0;
    g.inl = State::InlinePending{};
    g.inl_frame = 0;
    g.inline_sample_locked = false;
    g.inline_camera_submitted = false;
    g.resume_reset = false;
    g.jitter_history = g.small_jitter_history = neural_alias::JitterMode::Unset;
    g.no_camera_last = g.measured_refused = false;
    g.last_reset_frame = 0;
    g.camera_streak = 0;
    depth_evidence_want(false);
    g.w = g.h = 0;
    g.rw = g.rh = g.ow = g.oh = 0;
}
}
void Shutdown()
{
    std::lock_guard<std::mutex> lock(g.m);
    shutdown_locked();
}

void LetGoForResize()
{
    {
        const na::stall::Step stall("DX12: giving back the pictures of the size before");
        const ULONGLONG t0 = GetTickCount64();
        std::lock_guard<std::mutex> lock(g.m);
        if (!g.device || !g.fence || !g.output) return; // nothing made
        // A recording of the game's that holds our work and is not submitted yet, or not finished, still reads these.
        const char* kept = g.inl.valid ? "a recording that uses them is not submitted yet" : nullptr;
        for (const auto& s : g.slots) if (s.native_scale_use && !s.native_scale_use.Completed()) kept = "a recording that uses them is not finished";
        const auto idle = [] {
            const uint64_t done = g.fence->GetCompletedValue(); // UINT64_MAX: a lost device, which reads nothing any more
            return (done == UINT64_MAX || done + 1 >= g.fence_next) && small_idle();
        };
        while (!kept && !idle()) {
            if (GetTickCount64() - t0 > 100) kept = "the graphics card is still working on them";
            else Sleep(1);
        }
        if (!kept) {
            g.def.valid = g.def_before.valid = false; // the smaller window's inputs were in these
            g.depth32.Reset(); g.motion.Reset(); g.provenance.Reset(); g.output.Reset(); g.color_in.Reset(); g.sharp.Reset(); g.jshift.Reset();
            g.msaa = MsaaResolve{};
            g.output_from_sharp = false;
            g_small.sharp.Reset(); g_small.jshift.Reset();
            for (auto& k : g_small.keep_hudfree) k.Reset();
            na::vram::Set("dlaa_core_dx12", 0, "given back before the screen changes its size");
        }
        na::eventlog::Emit("resize_room", "api=dx12 given_back=%d%s%s in %llu ms", kept ? 0 : 1, kept ? " why=" : "", kept ? kept : "",
                           static_cast<unsigned long long>(GetTickCount64() - t0));
    }
    na::recordings::Maintain();
}

} // namespace na::j2
