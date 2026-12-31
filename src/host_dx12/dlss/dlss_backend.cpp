// C6: generic DLSS Super Resolution / DLAA backend. See dlss_backend.hpp.
#include "host_dx12/dlss/dlss_backend.hpp"
#include "host_dx12/diag/gpu_breadcrumbs.hpp"
#include "host_dx12/diag/dred.hpp"
#include "host_dx12/dlss/call_origin.hpp"

#include "core/dlss_order.hpp"
#include "core/door.hpp"
#include "core/frame_contract.hpp"
#include "core/load_wait.hpp"
#include "core/stall_watch.hpp"
#include "host_dx12/dlss/scene_alpha.hpp"
#include "host_dx12/dlss/scene_exposure.hpp"
#include "host_dx12/fsr316/backend.hpp"

#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <atomic>
#include <cstring>
#include <mutex>
#include <chrono>
#include <condition_variable>
#include <thread>
#include <vector>
#include <array>
#include <string>
#include <algorithm>
#include <optional>

#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/vram_ledger.hpp"
#include "host_dx12/diag/release_trace.hpp"
#include "host_dx12/diag/memory_watch.hpp"

#if defined(NA_HAVE_NGX_SDK)
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>
#endif

using Microsoft::WRL::ComPtr;

namespace na::dlss {

const char* QualityName(Quality q)
{
    switch (q) {
    case Quality::MaxPerformance: return "Performance";
    case Quality::Balanced: return "Balanced";
    case Quality::MaxQuality: return "Quality";
    case Quality::UltraPerformance: return "Ultra Performance";
    case Quality::UltraQuality: return "Ultra Quality";
    case Quality::DLAA: return "DLAA";
    }
    return "Unknown";
}

Quality QualityForScale(uint32_t render_w, uint32_t render_h, uint32_t out_w, uint32_t out_h)
{
    if (!render_w || !render_h) return Quality::MaxQuality;
    if (render_w == out_w && render_h == out_h) return Quality::DLAA;
    const double ratio = static_cast<double>(out_w) / static_cast<double>(render_w);
    // Nominal DLSS ratios: Quality 1.5, Balanced 1.72, Performance 2.0, Ultra Performance 3.0.
    if (ratio < 1.6) return Quality::MaxQuality;
    if (ratio < 1.85) return Quality::Balanced;
    if (ratio < 2.5) return Quality::MaxPerformance;
    return Quality::UltraPerformance;
}

const char* Validate(const EvalDesc& d)
{
    if (!d.color || !d.depth || !d.motion || !d.output) return "DLSS needs colour, depth, motion and an output texture.";
    if (!d.render_w || !d.render_h || !d.out_w || !d.out_h) return "DLSS was given an empty render or output size.";
    if (d.render_w > d.out_w || d.render_h > d.out_h) return "DLSS cannot make the picture smaller (render larger than output).";
    if ((d.max_render_w && d.max_render_w < d.render_w) || (d.max_render_h && d.max_render_h < d.render_h))
        return "This frame is larger than the game's stated maximum render size.";
    if (d.max_render_w > d.out_w || d.max_render_h > d.out_h) return "The maximum render size is larger than the output.";
    if (d.quality == Quality::DLAA && (d.render_w != d.out_w || d.render_h != d.out_h))
        return "DLAA needs the render size to equal the output size.";
    if (!std::isfinite(d.jitter_x) || !std::isfinite(d.jitter_y) || std::fabs(d.jitter_x) > 1.f || std::fabs(d.jitter_y) > 1.f)
        return "Camera jitter is missing or out of range (must be within one pixel).";
    if (!std::isfinite(d.mv_scale_x) || !std::isfinite(d.mv_scale_y) || d.mv_scale_x == 0.f || d.mv_scale_y == 0.f)
        return "Motion-vector scale is missing or invalid.";
    if (!std::isfinite(d.pre_exposure) || d.pre_exposure <= 0.f) return "Pre-exposure must be a positive number.";
    if (!std::isfinite(d.exposure_scale) || d.exposure_scale <= 0.f) return "Exposure scale must be a positive number.";
    if (static_cast<int>(d.quality) < 0 || static_cast<int>(d.quality) > 5) return "Unknown DLSS quality mode.";
    return nullptr;
}

bool FromFrame(const abundance::Frame& f, const FrameResources& r, Quality q, EvalDesc* out, const char** reason)
{
    static thread_local char buf[128];
    const auto fail = [&](const char* why) {
        if (reason) *reason = why;
        return false;
    };
    if (!out) return fail("No output description.");
    const abundance::Decision v = abundance::validate_inputs(f, abundance::Feature::reconstruction);
    if (!v.ready) {
        std::snprintf(buf, sizeof(buf), "%s", v.reason.c_str());
        return fail(buf);
    }
    EvalDesc d;
    d.color = r.color;
    d.depth = r.depth;
    d.motion = r.motion;
    d.output = r.output;
    d.exposure = r.exposure;
    d.render_w = f.color.extent.width;
    d.render_h = f.color.extent.height;
    d.out_w = f.output.width;
    d.out_h = f.output.height;
    d.jitter_x = f.jitter_x;
    d.jitter_y = f.jitter_y;
    d.mv_display_res = f.motion.extent == f.output && !(f.motion.extent == f.color.extent);
    // Contract motion is current->previous. Pixels pass through; normalised
    // values become pixels of the motion texture's own extent.
    if (f.motion_space == abundance::MotionSpace::normalized_current_to_previous) {
        d.mv_scale_x = static_cast<float>(f.motion.extent.width);
        d.mv_scale_y = static_cast<float>(f.motion.extent.height);
    }
    d.mv_jittered = !f.motion_excludes_jitter; // validate_inputs requires excludes_jitter today
    // NGX's HDR flag selects linear-light processing, not whether the monitor
    // is HDR. The NVIDIA guide accepts sRGB/gamma LDR with IsHDR clear, and
    // requires IsHDR for linear input (including linear SDR values <= 1).
    d.hdr = f.color_space != abundance::ColorSpace::srgb_sdr;
    d.auto_exposure = r.exposure == nullptr;
    d.depth_inverted = r.depth_inverted;
    d.reset = v.reset;
    d.quality = q;
    if (const char* bad = Validate(d)) return fail(bad);
    *out = d;
    if (reason) *reason = nullptr;
    return true;
}

namespace {

#if defined(NA_HAVE_NGX_SDK)
using PfnParams = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
using PfnDestroy = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);
using PfnCreate = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using PfnEvaluate = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*);
using PfnRelease = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);
#endif

constexpr uint32_t kRecords = 32;        // tracked evaluations awaiting GPU completion
constexpr uint32_t kFeatures = 16;       // feature handles owned at once (current + retired)
constexpr uint32_t kViews = 8;           // independent frame sources
constexpr uint64_t kAbandonCalls = 512;  // OnExecuted calls before an unsubmitted record is given up

enum class RecState : uint8_t { Free, Recorded, Submitted };

struct Record {
    ComPtr<ID3D12Fence> fence; // private timeline (never shared between queues)
    uint64_t next_value = 0, value = 0;
    RecState state = RecState::Free;
    ID3D12CommandList* list = nullptr; // identity only
    int feature = -1;                  // feature slot this evaluation used
    int view = -1;                     // view slot it belongs to
    uint64_t recorded_at = 0;          // OnExecuted counter when recorded
    uint64_t gen = 0;                  // unique per use of this slot
    ID3D12CommandQueue* queue = nullptr; // identity: where it was submitted
    // R-303: the same view's previous evaluation on the same feature (record
    // slot + generation). BeforeExecute orders this one after it on the GPU.
    int pred = -1;
    uint64_t pred_gen = 0;
    uint64_t measured = 0;     // the picture whose brightness was measured on this list (scene_exposure.hpp); 0: none
    ComPtr<ID3D12Fence> after; // the feature's off-frame creation, waited for on the GPU before this runs
    uint64_t after_value = 0;
};

// R-301/R-305: every created handle lives in exactly one slot until released.
struct Feature {
    void* handle = nullptr;
    bool retired = false;      // no longer current for any view
    uint32_t outstanding = 0;  // tracked evaluations not yet proven complete
    bool tainted = false;      // some use can never be proven complete: release only at Shutdown
    uint32_t render_w = 0, render_h = 0, out_w = 0, out_h = 0, flags = 0, preset = 0;
    Quality quality = Quality::MaxQuality;
    uint64_t ordered_group = 0;
    bool recreate = false;
    bool reserved = false;              // a background creation will put its handle here
    bool prepared = false;              // made off the frame, not yet adopted by its view
    ComPtr<ID3D12Fence> made_fence;     // the creation's own GPU work (made off the frame)
    uint64_t made_value = 0;
};

// What a feature is made for (an off-frame creation is adopted only by the same description).
struct Key {
    uint64_t view = 0, group = 0;
    uint32_t w = 0, h = 0, ow = 0, oh = 0, flags = 0, preset = 0;
    Quality q = Quality::DLAA;
    bool operator==(const Key& o) const
    {
        return view == o.view && group == o.group && w == o.w && h == o.h && ow == o.ow && oh == o.oh && flags == o.flags &&
               preset == o.preset && q == o.q;
    }
};

struct View {
    bool used = false;
    uint64_t id = 0;
    int feature = -1;
    bool needs_reset = true;
    int last_rec = -1;          // record of its most recent evaluation (R-303)
    uint64_t last_rec_gen = 0;
    ComPtr<ID3D12Fence> wait_fence; // an adopted feature's creation: its next evaluation waits for it on the GPU
    uint64_t wait_value = 0;
    // Its last description as the OTHER family makes it (DLSS | FSR 3.1): what a switch makes ahead for it.
    Key other{};
    bool other_known = false;
    scene_exposure::Follow exposure; // what DLSS's own exposure is multiplied by
    float lit_from = 0;
    uint64_t exposure_said_ms = 0;
    bool exposure_said = false;
    uint64_t used_at = 0; // GetTickCount64 of its last frame (drop_idle_views_locked)
};

struct State {
    std::mutex m;
    ComPtr<ID3D12Device> device;
    Api api{};
    bool attached = false, own = false, latched = false;
    bool fsr = false;
    void* cap_params = nullptr;  // from GetCapabilityParameters (owned: destroyed at Shutdown)
    void* eval_params = nullptr; // allocated once, reused for create + evaluate
    Capabilities caps{};
    Feature features[kFeatures];
    View views[kViews];
    Record recs[kRecords];
    uint64_t exec_calls = 0;
    uint64_t rec_gen = 0;
    Stats stats{};
    // The one off-frame creation (PrepareFeature).
    struct Prep {
        Prepared state = Prepared::None;
        Key key{};
        int slot = -1;
        uint64_t gen = 0;
        ComPtr<ID3D12Fence> fence;
        uint64_t value = 0;
        uint64_t done_ms = 0; // when it was made
    } prep;
    Key full{};              // the last full-size feature in use (ScreenSizeChanged)
    bool full_known = false;
    na::load_wait::Load load; // what the frames that met a load under way have waited (Evaluate, load_beside)
    uint64_t evaluated_ms = 0; // the last frame DLSS was given: an upscaled picture is on screen
    uint64_t prep_gen = 0;
    ComPtr<ID3D12CommandQueue> make_queue; // the creations' own queue
    void* make_params = nullptr;          // their own parameter object (allocated once)
    PrepareStats prep_stats{};
    // Handles no longer in use, released on a thread of their own right after the call that found them
    // free (coordinator 2026-11-27: releasing on the game's thread cost a frame +24-28 ms).
    std::vector<void*> to_release;
    na::door::Door door; // with `latched`: when the next try is due (core/door.hpp)
    bool releasing = false;
    // The start-up warm-up of the levels' DLSS (a small Quality and Performance feature made and released
    // before the first feature of the session), so the first real creation of each level is not NVIDIA's
    // first of its kind.
    bool warming = false;
    uint64_t warm_gen = 0;
    int creating = 0; // off-frame creations inside NVIDIA's create call without g.m (Shutdown waits for them)
    const char* holder = "none"; // the background work last holding g.m (WHY log of the game's waits)
    std::array<Key, 2> warmed_keys{};
};
State g;
std::condition_variable g_prep_cv; // with g.m: a background creation finished
std::atomic<void (*)()> g_thread_init{nullptr};
std::atomic<OwnSubmitFn> g_own_submit{nullptr}; // SetOwnSubmit
std::recursive_mutex g_life_m; // serializes all public lifecycle mutations
// Every call into NVIDIA's runtime (NGX is not thread safe). Taken after g.m where both are held; the off-frame
// creation holds only this one while NVIDIA makes the feature, so the game thread's per-submission hooks
// (BeforeExecute, OnExecuted), which never call NVIDIA, do not wait for it (2026-11-27: a 19.6 ms creation held
// g.m and the frame it started on took +21 ms). Recursive: some NVIDIA calls are made from helpers of others.
// Timed: a creation can take seconds (a model NVIDIA loads for the first time), and a frame does not wait that long.
using NgxMutex = std::recursive_timed_mutex;
NgxMutex g_ngx;
// Counts the runtimes let go (Shutdown, under g.m and g_ngx both): work done beside the game under g_ngx alone sees by it
// whether the runtime it began with is still the one in use.
std::atomic<uint64_t> g_runtime_life{0};
std::atomic<bool> g_loading{false}; // Loading()
ComPtr<ID3D12Device> g_tried_device;
std::atomic<void (*)()> g_release_view_hook{nullptr};
std::atomic<bool> g_any_attached{false}; // hot-path filter for OnExecuted (every game submission)
std::atomic<bool> g_inline_for_tests{false}; // SetInlineForTests

void set_reason(char* dst, const char* text) { std::snprintf(dst, 128, "%s", text ? text : ""); }

std::atomic<bool> fsr_selected{false}, fsr_generation{false};

// ---- DLSS | FSR 3.1 (core/upscaler_choice.hpp) ----
std::atomic<uint32_t> g_wanted{0};              // the stored family the player asked for
std::atomic<bool> g_facts_known{false}, g_card_nvidia{false}, g_card_software{false}, g_fsr_files{false};
std::atomic<int> g_did_not_start{-1};           // the family that did not start at the last switch (the menu says so and still offers it)
std::atomic<bool> g_choice_here{false};         // our own DLSS or FSR is what runs (not a game's own runtime)
std::atomic<bool> g_switch_pending{false};
std::atomic<bool> g_switch_committing{false};
std::atomic<uint64_t> g_leaving_ms{0};          // when leaving the device was last asked for (LeaveOtherDevice); 0: not
std::mutex g_switch_request_m;
std::atomic<uint64_t> g_switch_asked_ms{0};
// WHY log of a switch (2026-12-03, RTX fixture: a switch that took long did not say which step took it).
std::atomic<uint64_t> g_switch_began_ms{0};      // when the player asked (g_switch_asked_ms restarts once NVIDIA's runtime is ready)
std::atomic<uint64_t> g_switch_said_ms{0};       // the last "still waiting" line (one a second)
std::atomic<bool> g_switch_first_feature{false}; // the next feature made on the frame is the first after a switch
std::atomic<bool> g_start_taken_ahead{false};    // InitOwn attached the runtime that was started ahead
std::atomic<bool (*)()> g_hold_probe{nullptr};
std::atomic<const na::upscaler::Facts*> g_test_facts{nullptr};
std::wstring g_data_path;                       // under g_life_m: where our own NVIDIA instance keeps its data

na::upscaler::Facts known_facts()
{
    na::upscaler::Facts f;
    f.nvidia_card = g_card_nvidia.load(std::memory_order_acquire);
    f.software_card = g_card_software.load(std::memory_order_acquire);
    f.fsr_installed = g_fsr_files.load(std::memory_order_acquire);
    return f;
}
// Reads the card and the folder once per start (InitOwn).
na::upscaler::Facts read_facts(ID3D12Device* device)
{
    na::upscaler::Facts f;
    if (const na::upscaler::Facts* test = g_test_facts.load(std::memory_order_acquire)) f = *test;
    else {
        bool nvidia = false, software = false;
        // A card that cannot be asked keeps the earlier behaviour (DLSS's path).
        if (!fsr316::Card(device, &nvidia, &software)) software = true;
        f.nvidia_card = nvidia;
        f.software_card = software;
        f.fsr_installed = fsr316::Installed();
    }
    g_card_nvidia.store(f.nvidia_card, std::memory_order_release);
    g_card_software.store(f.software_card, std::memory_order_release);
    g_fsr_files.store(f.fsr_installed, std::memory_order_release);
    g_facts_known.store(true, std::memory_order_release);
    return known_facts();
}

std::atomic<bool> g_resting{false}; // Resting()

// DLSS or FSR refused: no frame is given to it until its door opens (core/door.hpp). `ask`: what was asked for, so that
// another size or quality is not held back by this one's failure. Before this one refusal lasted until the game ended.
void latch(const char* why, uint64_t ask)
{
    g.latched = true;
    g.caps.latched_off = true;
    g.door.Fail(GetTickCount64(), ask);
    set_reason(g.caps.reason, why);
    set_reason(g.stats.reason, why);
    na::eventlog::Emit("dlss_door", "stopped why=\"%s\" failures_in_a_row=%u next=\"%s\"", why, g.door.Failures(), g.door.Next());
}
// With g.m held, for a frame that asks for `ask`. True: it may be given (running, or tried again now).
bool open_latch_locked(uint64_t ask)
{
    if (!g.latched) return true;
    if (!g.door.MayRun(GetTickCount64(), ask)) return false;
    na::eventlog::Emit("dlss_door", "tried again after \"%s\" (try %u)", g.caps.reason, g.door.Tries());
    g.latched = g.caps.latched_off = false;
    set_reason(g.caps.reason, "");
    set_reason(g.stats.reason, "");
    if (g.prep.state == Prepared::Failed) { // one made beside the frame that failed is asked for anew too
        g.prep = State::Prep{};
        g.prep.gen = ++g.prep_gen;
    }
    return true;
}

#if defined(NA_HAVE_NGX_SDK)
NVSDK_NGX_Parameter* EP() { return static_cast<NVSDK_NGX_Parameter*>(g.eval_params); }
NVSDK_NGX_Parameter* CP() { return static_cast<NVSDK_NGX_Parameter*>(g.cap_params); }

void release_handle(void* h)
{
    std::lock_guard<NgxMutex> ngx(g_ngx);
    if (h && g.api.release_feature) reinterpret_cast<PfnRelease>(g.api.release_feature)(static_cast<NVSDK_NGX_Handle*>(h));
}

// The video memory every DLSS feature of ours holds together, as NVIDIA reports it (its statistics
// callback); one item in the ledger (diag/vram_ledger.hpp), with how many features hold it.
void note_dlss_vram_locked(const char* why)
{
    unsigned long long bytes = 0;
    uint32_t count = 0;
    for (const Feature& f : g.features) count += f.handle ? 1u : 0u;
    // g.m is held here, and the game's submissions take it: while NVIDIA makes a feature on another thread this is left out
    // (that thread reports once it is done).
    std::unique_lock<NgxMutex> ngx(g_ngx, std::try_to_lock);
    if (!ngx.owns_lock()) return;
    NVSDK_NGX_Parameter* p = CP();
    void* cb = nullptr;
    if (p && NA_NGX_OK(p->Get(NVSDK_NGX_Parameter_DLSSGetStatsCallback, &cb)) && cb &&
        NA_NGX_OK(reinterpret_cast<PFN_NVSDK_NGX_DLSS_GetStatsCallback>(cb)(p)))
        p->Get(NVSDK_NGX_Parameter_SizeInBytes, &bytes);
    else if (count)
        bytes = 0; // not reported by this runtime: the count alone is logged
    char text[160];
    std::snprintf(text, sizeof text, "%s (%u DLSS feature%s held%s)", why, count, count == 1 ? "" : "s", bytes || !count ? "" : "; NVIDIA reported no size");
    na::vram::Set("dlss_features", count ? (bytes ? bytes : 1) : 0, text);
}
#endif

void free_record(Record& r)
{
    ComPtr<ID3D12Fence> fence = std::move(r.fence);
    const uint64_t next = r.next_value;
    r = Record{};
    r.fence = std::move(fence);
    r.next_value = next;
}

bool create_completion_fences(ID3D12Device* device)
{
    for (Record& rec : g.recs) {
        if (SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&rec.fence)))) continue;
        for (Record& allocated : g.recs) allocated.fence.Reset();
        return false;
    }
    return true;
}

// A tracked use of feature slot `f` finished (done) or can never be proven (lost).
void use_ended(int f, bool done)
{
    if (f < 0) return;
    Feature& ft = g.features[f];
    if (ft.outstanding) --ft.outstanding;
    if (!done) ft.tainted = true; // sticky until Shutdown
}

#if defined(NA_HAVE_NGX_SDK)
void kick_release_locked();
#endif

static_assert(scene_exposure::kSlots >= kRecords); // a record's own number is its slot
// The models that read an exposure (NVIDIA's guide 3.9), where DLSS works it out itself. The others are steady as they are.
[[maybe_unused]] bool steers_exposure(const EvalDesc& d)
{
    return d.hdr && d.auto_exposure && !d.exposure && d.exposure_scale == 1.f && d.pre_exposure == 1.f && (d.preset == 10 || d.preset == 11);
}
// The graphics card is done with this record: the brightness measured on it steers its view's next pictures.
void take_brightness_locked(const Record& r)
{
    if (!r.measured || r.view < 0) return;
    View& v = g.views[r.view];
    const auto m = scene_exposure::Result(static_cast<uint32_t>(&r - g.recs));
    if (!m.valid) return;
    const uint64_t now = GetTickCount64();
    v.exposure.Take(scene_exposure::ScaleFor(m), r.measured, now);
    v.lit_from = scene_exposure::LitFrom(m);
    const bool held = v.exposure.scale < 1.f;
    if (held == v.exposure_said && !(held && now - v.exposure_said_ms >= 30000)) return;
    if (now - v.exposure_said_ms < 1000) return; // at the edge of the rule: at most a line a second
    v.exposure_said = held;
    v.exposure_said_ms = now;
    na::eventlog::Emit("scene_exposure", "view=%llu %s scale=%.4f log_average=%.5g smooth_light_that_breaks{share=%.5f exposed=%.4g} counts_from_share=%.5f steady_up_to=%.4g",
                       static_cast<unsigned long long>(v.id), held ? "bright smooth light in a dark scene: DLSS's exposure is held down" : "DLSS's own exposure as it is",
                       v.exposure.scale, m.log_average, m.share, m.level, scene_exposure::kShareFrom, scene_exposure::kSteady);
}

// Frees completed records, abandons stale unsubmitted ones, releases retired
// features none of whose uses can still be running. Never waits.
void collect_locked()
{
    for (Record& r : g.recs) {
        if (r.state == RecState::Submitted && r.fence->GetCompletedValue() != UINT64_MAX && r.fence->GetCompletedValue() >= r.value) {
            use_ended(r.feature, true);
            take_brightness_locked(r);
            free_record(r);
        } else if (r.state == RecState::Recorded && g.exec_calls - r.recorded_at > kAbandonCalls) {
            use_ended(r.feature, false); // never seen submitted
            free_record(r);
        }
    }
    for (Feature& f : g.features) {
        if (!f.handle || !f.retired || f.tainted || f.outstanding) continue;
        if (f.made_fence && f.made_fence->GetCompletedValue() < f.made_value) continue; // its creation still runs on the GPU
        if (g.fsr) fsr316::DestroyUpscale(f.handle);
#if defined(NA_HAVE_NGX_SDK)
        else g.to_release.push_back(f.handle); // released by release_thread (kick_release_locked), never on this thread
#endif
        f = Feature{};
        ++g.stats.features_released;
    }
#if defined(NA_HAVE_NGX_SDK)
    kick_release_locked();
#endif
}

#if defined(NA_HAVE_NGX_SDK)
// Releases the handles collect_locked found free, under g_ngx only (NGX is not thread safe): the game
// thread's per-submission hooks take g.m and are not held while NVIDIA releases. Shutdown waits for it
// (g.releasing). Times every release (PrepareStats).
void release_thread()
{
    if (auto init = g_thread_init.load(std::memory_order_acquire)) init();
    std::vector<void*> handles;
    bool attached = false;
    {
        std::lock_guard<std::mutex> lock(g.m);
        handles.swap(g.to_release);
        attached = g.attached;
    }
    std::vector<double> times;
    double total = 0;
    {
        std::lock_guard<NgxMutex> ngx(g_ngx);
        for (void* h : handles) {
            const auto t0 = std::chrono::steady_clock::now();
            if (attached) release_handle(h);
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            na::diag::release_trace::Note("dlss_feature_release", ms, GetTickCount64());
            times.push_back(ms);
            total += ms;
        }
    }
    std::lock_guard<std::mutex> lock(g.m);
    g.holder = "release thread";
    for (const double ms : times) {
        g.prep_stats.release_last_ms = ms;
        if (ms > g.prep_stats.release_longest_ms) g.prep_stats.release_longest_ms = ms;
        ++g.prep_stats.released_off_frame;
    }
    if (!handles.empty() && g.attached) {
        const auto t0 = std::chrono::steady_clock::now();
        note_dlss_vram_locked("a DLSS feature no longer in use was released (off the frame)");
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (ms > g.prep_stats.size_query_longest_ms) g.prep_stats.size_query_longest_ms = ms;
    }
    g.releasing = false;
    if (!g.to_release.empty()) kick_release_locked();
    g_prep_cv.notify_all();
    if (!handles.empty())
        na::eventlog::Emit("dlss", "released %zu DLSS feature%s off the frame in %.1f ms (longest one so far %.1f ms)", handles.size(),
                           handles.size() == 1 ? "" : "s", total, g.prep_stats.release_longest_ms);
}

void kick_release_locked()
{
    if (g.releasing || g.to_release.empty()) return;
    if (g_inline_for_tests.load(std::memory_order_relaxed)) {
        for (void* h : g.to_release) release_handle(h);
        g.to_release.clear();
        note_dlss_vram_locked("a DLSS feature no longer in use was released");
        return;
    }
    g.releasing = true;
    try {
        std::thread(release_thread).detach();
    } catch (...) { // no thread: released here, as before
        g.releasing = false;
        for (void* h : g.to_release) release_handle(h);
        g.to_release.clear();
        note_dlss_vram_locked("a DLSS feature no longer in use was released");
    }
}
#endif

void retire_feature_locked(int f)
{
    if (f >= 0 && g.features[f].handle) g.features[f].retired = true;
}

// The view is over: its feature is released once every use of it has completed.
void forget_view_locked(int vi)
{
    retire_feature_locked(g.views[vi].feature);
    for (Record& r : g.recs)
        if (r.view == vi) r.view = -1;
    g.views[vi] = View{};
}

// DLAA inside the frame and DLSS on the finished picture (the smaller window) are two views, and a level draws only one
// of them: the other kept its feature, a few hundred MB, for as long as the game ran. A view that has stood still while
// another one draws is over. It starts afresh when it draws again, as after any pause.
void drop_idle_views_locked(int drawing, uint64_t now)
{
    constexpr uint64_t kIdleMs = 1000;
    // Made ahead for a size the game never came to: given back.
    if (g.prep.state == Prepared::Ready && g.prep.slot >= 0 && g.prep.key == g.full && now - g.prep.done_ms >= 30000) {
        g.features[g.prep.slot].prepared = false;
        retire_feature_locked(g.prep.slot);
        ++g.prep_stats.cancelled;
        g.prep = State::Prep{};
        g.prep.gen = ++g.prep_gen;
    }
    for (int i = 0; i < static_cast<int>(kViews); ++i)
        if (i != drawing && g.views[i].used && now - g.views[i].used_at >= kIdleMs) forget_view_locked(i);
}

int find_view_locked(uint64_t id, bool create)
{
    for (int i = 0; i < static_cast<int>(kViews); ++i)
        if (g.views[i].used && g.views[i].id == id) return i;
    if (!create) return -1;
    for (int i = 0; i < static_cast<int>(kViews); ++i)
        if (!g.views[i].used) {
            g.views[i] = View{};
            g.views[i].used = true;
            g.views[i].id = id;
            return i;
        }
    return -1;
}

int free_feature_slot_locked()
{
    for (int i = 0; i < static_cast<int>(kFeatures); ++i)
        if (!g.features[i].handle && !g.features[i].reserved) return i;
    return -1;
}

uint32_t flags_for(const EvalDesc& d, bool fsr)
{
    if (fsr) return fsr316::UpscaleFlags(d);
    uint32_t f = 0;
#if defined(NA_HAVE_NGX_SDK)
    if (d.hdr) f |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
    if (!d.mv_display_res) f |= NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
    if (d.mv_jittered) f |= NVSDK_NGX_DLSS_Feature_Flags_MVJittered;
    if (d.depth_inverted) f |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
    if (d.auto_exposure && !d.exposure) f |= NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
#endif
    return f;
}

// What `d` asks for as the given family makes it (the two differ in their flags and in DLSS's preset).
Key key_for(const EvalDesc& d, bool fsr)
{
    Key k;
    k.view = d.view_id;
    k.group = d.ordered_feature_group;
    k.w = d.max_render_w ? d.max_render_w : d.render_w;
    k.h = d.max_render_h ? d.max_render_h : d.render_h;
    k.ow = d.out_w;
    k.oh = d.out_h;
    k.flags = flags_for(d, fsr);
    k.preset = fsr ? 0u : d.preset;
    k.q = d.quality;
    return k;
}
Key key_of(const EvalDesc& d) { return key_for(d, g.fsr); }
uint64_t ask_of(const Key& k)
{
    return na::door::Ask({k.w, k.h, k.ow, k.oh, k.flags, k.preset, static_cast<uint64_t>(k.q)});
}

// The off-frame creation (PrepareFeature), on its own thread. NVIDIA makes the feature under g_ngx alone
// (its slot reserved under g.m first), so the game's frames are not held while it does; the command list
// and queue are its own.
#if defined(NA_HAVE_NGX_SDK)
// What NVIDIA is told when a feature is made away from a frame (off-frame creation, the levels' warm-up, ahead
// of a DLSS | FSR 3.1 switch).
void set_create_params(NVSDK_NGX_Parameter* p, const Key& k)
{
    p->Reset();
    // Without this NVIDIA keeps a released feature's memory for the next one (its programming guide, 3.14), and every
    // change of level or window size asks for another size: hundreds of MB more after a few switches, until the game ends.
    p->Set(NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1);
    p->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
    p->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
    p->Set(NVSDK_NGX_Parameter_Width, k.w);
    p->Set(NVSDK_NGX_Parameter_Height, k.h);
    p->Set(NVSDK_NGX_Parameter_OutWidth, k.ow);
    p->Set(NVSDK_NGX_Parameter_OutHeight, k.oh);
    p->Set(NVSDK_NGX_Parameter_PerfQualityValue, static_cast<int>(k.q));
    p->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, static_cast<int>(k.flags));
    p->Set(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, 0);
    const unsigned int pr = k.preset ? k.preset : static_cast<unsigned int>(NVSDK_NGX_DLSS_Hint_Render_Preset_Default);
    p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, pr);
    p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, pr);
    p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, pr);
    p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, pr);
    p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, pr);
    p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality, pr);
}

// With g.m held (core/dlss_order.hpp).
na::dlss_order::Facts order_locked(bool wanted)
{
    na::dlss_order::Facts f{wanted && g.attached && !g.latched, g.warming, g.creating, 0};
    for (const Feature& one : g.features) f.in_use += one.handle && !one.retired;
    return f;
}

void make_prepared(Key k, uint64_t gen, ComPtr<ID3D12Device> dev)
{
    if (auto init = g_thread_init.load(std::memory_order_acquire)) init();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL); // the next frame may be waiting for it
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12CommandQueue> queue;
    bool ok = SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) &&
              SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list))) &&
              SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    // The queue our creations run on, kept for all of them. Windows takes 20 ms for it, and the game's submissions wait for
    // g.m (BeforeExecute), so the first one is made before the lock is taken (2026-12-29: 12 to 14 ms of the first change of level).
    ComPtr<ID3D12CommandQueue> fresh;
    bool have_queue = false;
    {
        std::lock_guard<std::mutex> lock(g.m);
        have_queue = g.make_queue && g.device.Get() == dev.Get();
    }
    if (ok && !have_queue) {
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ok = SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&fresh)));
        if (ok) fresh->SetName(L"NeuralAlias DLSS feature creation");
    }
    int slot = -1;
    double ms = 0;
    int32_t code = 0;
    Api api{};
    uint64_t life = 0;
    {
        std::unique_lock<std::mutex> lock(g.m);
        // The start-up warm-up makes its smaller features first (warm_levels). Only this thread waits; the game goes on.
        const auto turn = [&] { return na::dlss_order::Real(order_locked(g.prep.gen == gen)); };
        g_prep_cv.wait(lock, [&] { return turn() != na::dlss_order::Answer::Wait; });
        ok = ok && turn() == na::dlss_order::Answer::Make;
        g.holder = "off-frame creation";
        // A card without room for two sizes: the feature of the one before goes first. The graphics card is often still
        // busy with its last picture when the next one is asked for, and what is made over the budget stays slow.
        if (ok && !na::memory_watch::RoomForFullSize(uint64_t(k.ow) * k.oh)) {
            const auto from = std::chrono::steady_clock::now();
            const auto over = [] {
                if (g.releasing || !g.to_release.empty()) return false;
                for (const Feature& f : g.features) if (f.handle && f.retired && !f.tainted) return false;
                return true;
            };
            while (g.prep.gen == gen && g.attached && !g.latched && std::chrono::steady_clock::now() - from < std::chrono::milliseconds(300)) {
                collect_locked();
                if (over()) break;
                g_prep_cv.wait_for(lock, std::chrono::milliseconds(2));
            }
        }
        if (g.prep.gen != gen || !g.attached || g.latched || g.device.Get() != dev.Get()) ok = false;
        api = g.api;
        life = g_runtime_life.load(std::memory_order_acquire);
        if (ok && !g.make_queue) {
            g.make_queue = fresh; // dev is g.device here
            ok = g.make_queue != nullptr; // DLSS was stopped and started meanwhile: asked for again
        }
        if (ok) {
            slot = free_feature_slot_locked();
            ok = slot >= 0;
        }
        if (ok) {
            g.features[slot].reserved = true;
            ++g.creating;
            queue = g.make_queue;
        }
    }
    NVSDK_NGX_Handle* made = nullptr;
    const bool counted = ok; // in g.creating, which Shutdown waits for
    if (ok) {   // NVIDIA makes the feature: g_ngx only
        std::lock_guard<NgxMutex> ngx(g_ngx);
        if (g_runtime_life.load(std::memory_order_acquire) != life) ok = false; // that runtime is gone
        if (ok && !g.make_params) { // (the runtime's own object: written and let go under g_ngx)
            NVSDK_NGX_Parameter* p = nullptr;
            ok = NA_NGX_OK(reinterpret_cast<PfnParams>(api.allocate_parameters)(&p)) && p;
            g.make_params = p;
        }
        if (ok) {
            NVSDK_NGX_Parameter* p = static_cast<NVSDK_NGX_Parameter*>(g.make_params);
            set_create_params(p, k);
            NVSDK_NGX_Handle* h = nullptr;
            const auto t0 = std::chrono::steady_clock::now();
            const NVSDK_NGX_Result r = reinterpret_cast<PfnCreate>(api.create_feature)(list.Get(), NVSDK_NGX_Feature_SuperSampling, p, &h);
            ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            {
                char what[96];
                std::snprintf(what, sizeof what, "dlss_create_off_frame %ux%u->%ux%u q%d", k.w, k.h, k.ow, k.oh, int(k.q));
                na::diag::release_trace::Note(what, ms, GetTickCount64());
            }
            code = static_cast<int32_t>(r);
            ok = NA_NGX_OK(r) && h;
            made = ok ? h : nullptr;
        }
    }
    if (slot >= 0) {
        std::lock_guard<std::mutex> lock(g.m);
        g.holder = "off-frame creation (record)";
        if (g_runtime_life.load(std::memory_order_acquire) != life) {
            ok = false; // DLSS was let go while NVIDIA was making it (longer than Shutdown waits): the feature went with it
            slot = -1;  // and the slot is nobody's
        } else {
            g.features[slot].reserved = false;
        }
        if (ok) {
            NVSDK_NGX_Handle* h = made;
            {
                Feature& nf = g.features[slot];
                nf = Feature{};
                nf.handle = h;
                nf.render_w = k.w;
                nf.render_h = k.h;
                nf.out_w = k.ow;
                nf.out_h = k.oh;
                nf.flags = k.flags;
                nf.quality = k.q;
                nf.preset = k.preset;
                nf.ordered_group = k.group;
                nf.prepared = true;
                nf.made_fence = fence;
                nf.made_value = 1;
            }
        } else {
            slot = -1;
        }
    }
    // Submitted outside the lock: the game's frames go on meanwhile. (Shutdown waits: it is still counted in g.creating.)
    if (ok) ok = SUCCEEDED(list->Close());
    const bool handed_over = ok;
    if (ok) {
        ID3D12CommandList* lists[] = {list.Get()};
        SubmitOwnWork(queue.Get(), 1, lists);
        ok = SUCCEEDED(queue->Signal(fence.Get(), 1));
    }
    {
        std::lock_guard<std::mutex> lock(g.m);
        g.holder = "off-frame creation (after)";
        if (counted) --g.creating;
        const bool current = g.prep.gen == gen;
        if (slot >= 0 && g.features[slot].handle && g.features[slot].prepared && (!ok || !current)) {
            // Never submitted, or nobody wants it any more: released once nothing of it can run on the GPU.
            g.features[slot].prepared = false;
            if (!ok) {
                // The card has its list and nothing will ever say when it is through it: kept until Shutdown.
                if (handed_over) { g.features[slot].tainted = true; (void)list.Detach(); (void)alloc.Detach(); }
                g.features[slot].made_fence.Reset();
            }
            retire_feature_locked(slot);
            slot = -1;
        }
        if (current) {
            g.prep.state = ok ? Prepared::Ready : Prepared::Failed;
            g.prep.slot = ok ? slot : -1;
            if (ok) g.prep.fence = fence;
            else g.prep.fence.Reset();
            g.prep.value = ok ? 1 : 0;
            g.prep.done_ms = GetTickCount64();
            ++(ok ? g.prep_stats.made : g.prep_stats.failed);
            g.prep_stats.last_ms = ms;
            if (ms > g.prep_stats.longest_ms) g.prep_stats.longest_ms = ms;
            g.prep_stats.w = k.w;
            g.prep_stats.h = k.h;
        }
        collect_locked();
        if (ok) note_dlss_vram_locked("a DLSS feature was made off the frame");
    }
    g_prep_cv.notify_all();
    na::eventlog::Emit("dlss", "feature %s off the frame: %ux%u -> %ux%u quality=%s preset=%u view=0x%llx in %.1f ms (NVIDIA code 0x%08X)",
                       ok ? "made" : "NOT made", k.w, k.h, k.ow, k.oh, QualityName(k.q), k.preset, static_cast<unsigned long long>(k.view), ms,
                       static_cast<unsigned>(code));
    // The state is published above, so adoption can enqueue its GPU dependency.
    // Keep this worker's list and allocator alive until its own submission retires.
    if (ok && fence->GetCompletedValue() < 1) fence->SetEventOnCompletion(1, nullptr);
}
#endif

#if defined(NA_HAVE_NGX_SDK)
// VARIANT: dlss/levels-warmed-at-start (coordinator 2026-11-27, option a)
// At start-up, before the session's first DLSS feature: the Quality and Performance features exactly as the
// levels will ask for them (the host's descriptions: render and output size, quality, flags, preset) made on
// this thread and released again, so the first real creation of each level is not NVIDIA's first of its kind
// (the first DLAA -> Quality creation took 62 ms against 10-20 ms later; with small stand-ins the first
// Performance one still took up to 30 ms). Made before any real feature: DLSS 310.9.16 spoils a larger feature
// evaluated after a smaller one was made, so an Evaluate that would make the first real feature waits for this
// (Evaluate, below). Under g_ngx alone from the first creation to the release: with g.m held as well (as it was until
// Dec 27) every submission of the game stood still for it, 13 s once with none of the driver's shaders saved. Shutdown
// takes g_ngx before NVIDIA is let go. Their GPU work runs on its own queue, waited for on this thread. The alternative
// was small 640x360 stand-ins at Attach (2026-11-27, 932f89a0).
// The other way round it is given up: a real feature that was there first would be the spoiled one, for as long as it is
// used (2026-12-29: coloured bands over the whole picture in a third of the first starts at Quality).
void warm_levels(uint64_t gen, uint64_t life, Api api, ComPtr<ID3D12Device> dev, std::array<Key, 2> keys)
{
    if (auto init = g_thread_init.load(std::memory_order_acquire)) init();
    const auto start = std::chrono::steady_clock::now();
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    bool ok = SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) &&
              SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list))) &&
              SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) &&
              SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
    if (ok) queue->SetName(L"NeuralAlias DLSS levels warm-up");
    NVSDK_NGX_Handle* made[2] = {};
    double ms[2] = {0, 0};
    int32_t code[2] = {0, 0};
    double release_ms = 0;
    bool came_first = false; // a real feature did
#if defined(NA_TEST_SLOW_WARM_UP) // never in a build for players: the card test "Quality right after the start" (dlss_order_test.cpp)
    char slow[16]{};
    if (GetEnvironmentVariableA("NA_TEST_SLOW_WARM_UP", slow, sizeof slow)) Sleep(static_cast<DWORD>(std::atoi(slow)));
#endif
    {
        std::unique_lock<NgxMutex> ngx(g_ngx, std::defer_lock);
        for (std::unique_lock<std::mutex> lock(g.m); ok;) { // whoever makes a real one counts it with g.m held, before it asks for g_ngx
            if (na::dlss_order::WarmUp(order_locked(g.warm_gen == gen)) != na::dlss_order::Answer::Make) {
                came_first = g.warm_gen == gen && g.attached && !g.latched;
                ok = false;
            }
            else if (ngx.try_lock()) break;
            else g_prep_cv.wait_for(lock, std::chrono::milliseconds(1)); // g.m is never held while NVIDIA works for another
        }
        if (g_runtime_life.load(std::memory_order_acquire) != life) ok = false; // that runtime is gone
        NVSDK_NGX_Parameter* p = nullptr;
        if (ok) ok = NA_NGX_OK(reinterpret_cast<PfnParams>(api.allocate_parameters)(&p)) && p;
        for (int i = 0; ok && i < 2; ++i) {
            set_create_params(p, keys[i]);
            const auto t0 = std::chrono::steady_clock::now();
            const NVSDK_NGX_Result r = reinterpret_cast<PfnCreate>(api.create_feature)(list.Get(), NVSDK_NGX_Feature_SuperSampling, p, &made[i]);
            ms[i] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            code[i] = static_cast<int32_t>(r);
            if (!NA_NGX_OK(r)) made[i] = nullptr;
        }
        if (p) reinterpret_cast<PfnDestroy>(api.destroy_parameters)(p);
        // Their GPU work, on this thread's own queue, finished before they are released.
        bool gpu_done = false;
        if (ok && SUCCEEDED(list->Close())) {
            ID3D12CommandList* lists[] = {list.Get()};
            SubmitOwnWork(queue.Get(), 1, lists);
            if (SUCCEEDED(queue->Signal(fence.Get(), 1))) {
                if (fence->GetCompletedValue() < 1) {
                    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                    if (ev && SUCCEEDED(fence->SetEventOnCompletion(1, ev))) WaitForSingleObject(ev, 5000);
                    if (ev) CloseHandle(ev);
                }
                gpu_done = fence->GetCompletedValue() >= 1;
            }
        } else if (!ok) {
            gpu_done = true; // nothing was submitted
        }
        // Never evaluated. A creation whose GPU work did not finish in 5 s is left (never happens unless the device is lost).
        const auto t0 = std::chrono::steady_clock::now();
        for (auto* h : made)
            if (h && gpu_done) reinterpret_cast<PfnRelease>(api.release_feature)(h);
        release_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    }
    {
        std::lock_guard<std::mutex> lock(g.m);
        g.holder = "warm-up (after)";
        g.prep_stats.warm_quality_ms = ms[0];
        g.prep_stats.warm_performance_ms = ms[1];
        g.prep_stats.warm_release_ms = release_ms;
        g.prep_stats.warm_total_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        g.prep_stats.warmed = made[0] && made[1];
        if (g.warm_gen == gen) g.warming = false;
    }
    g_prep_cv.notify_all();
    if (came_first) {
        na::eventlog::Emit("dlss", "levels NOT warmed at start: a real feature was made first, and a smaller one made after it would spoil it");
        return;
    }
    na::eventlog::Emit("dlss", "levels warmed at start: Quality %s in %.1f ms (0x%08X), Performance %s in %.1f ms (0x%08X), released in %.1f ms; %.1f ms in all, off the frame",
                       made[0] ? "made" : "NOT made", ms[0], static_cast<unsigned>(code[0]), made[1] ? "made" : "NOT made", ms[1],
                       static_cast<unsigned>(code[1]), release_ms, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
}

void read_caps_locked()
{
    Capabilities& c = g.caps;
    NVSDK_NGX_Parameter* p = CP();
    if (!p) {
        set_reason(c.reason, "The NVIDIA runtime gave no DLSS capability information.");
        return;
    }
    int avail = 0, needs = 0;
    unsigned int major = 0, minor = 0;
    int init_result = 0;
    p->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &avail);
    p->Get(NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needs);
    p->Get(NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor, &major);
    p->Get(NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor, &minor);
    p->Get(NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &init_result);
    void* cb = nullptr;
    p->Get(NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, &cb);
    c.available = avail != 0;
    c.needs_driver_update = needs != 0;
    c.min_driver_major = major;
    c.min_driver_minor = minor;
    c.feature_init_result = init_result;
    c.optimal_settings = cb != nullptr;
    if (c.needs_driver_update) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "DLSS needs a newer NVIDIA driver (version %u.%u or later).", major, minor);
        set_reason(c.reason, buf);
    } else if (!c.available) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "DLSS is not available on this GPU or install (NVIDIA code 0x%08X).",
                      static_cast<unsigned>(init_result));
        set_reason(c.reason, buf);
    } else {
        set_reason(c.reason, "");
    }
}
#endif

} // namespace

#if defined(NA_HAVE_NGX_SDK)
#if defined(NA_HAVE_NGX_LIB)
bool OwnInit(ID3D12Device* device, const wchar_t* data_path, Api* api, char* reason); // dlss_own_ngx.cpp
void OwnShutdown(ID3D12Device* device);
#endif

namespace {
// Our own NVIDIA runtime is part of this build (NA_HAVE_NGX_LIB). Without it everything below is built and
// never used: no DLSS of ours is ever attached.
bool own_built()
{
#if defined(NA_HAVE_NGX_LIB)
    return true;
#else
    return false;
#endif
}
bool own_start(ID3D12Device* device, const wchar_t* path, Api* api, char* reason)
{
#if defined(NA_HAVE_NGX_LIB)
    return OwnInit(device, path, api, reason);
#else
    (void)device;
    (void)path;
    (void)api;
    set_reason(reason, "This build cannot start DLSS on its own (NVIDIA NGX library not included).");
    return false;
#endif
}
void own_stop(ID3D12Device* device)
{
#if defined(NA_HAVE_NGX_LIB)
    OwnShutdown(device);
#else
    (void)device;
#endif
}

// Ready ahead of the switch.
// A DLSS | FSR 3.1 switch gets the family asked for READY ahead of the switch, on a thread of its own, while the
// family in use keeps rebuilding the picture. The switch itself then only attaches what is ready.
//  - FSR 3.1 -> DLSS: NVIDIA's runtime is started there (RTX 5070 Ti, 2026-12-02: its start held the game's
//    thread 1.5 s when done at the switch).
//  - Both ways: the first feature of every view in use is made there too (same card, 2026-12-03, the run of
//    the switch fixture: DLSS's first feature held the switching frame 1.28 s, FSR 3.1's first one 485 ms).
//  - DLSS -> FSR 3.1 KEEPS our NVIDIA runtime started (it holds no feature then), so the way back does not wait
//    for NVIDIA's start again (same run: 7.2 to 7.4 s off the thread, longer than the fixture's 6 s).
// A view whose description changed meanwhile makes its feature on its first frame, as before; the log says which.
struct Ahead {
    std::thread thread;
    std::atomic<int> state{0}; // 0 nothing being got ready, 1 working, 2 ready, 3 NVIDIA's runtime did not start
    // The rest: written by the thread while state is 1, by anyone else only while it is not.
    na::upscaler::Family target = na::upscaler::Family::Dlss;
    bool runtime = false; // NVIDIA's runtime is started and held here, attached to nothing (api, device)
    Api api{};
    char reason[128] = {};
    ComPtr<ID3D12Device> device;
    struct Made {
        Key key{};
        void* handle = nullptr;
        double ms = 0;
    };
    Made made[kViews];
    int made_n = 0;
};
Ahead g_ahead;
bool g_ahead_keep = false; // under g_life_m: a switch is being made (Shutdown leaves what was got ready and keeps our runtime started)

// The features of made[0..n) made by NVIDIA's runtime `api`, which is attached to nothing yet: on this thread's
// own list and queue, their work on the graphics card finished before this returns. The caller gives them
// smallest first (DLSS 310.9.16 spoils a larger feature evaluated after a smaller one was made). Returns how
// many were made.
int ngx_make_ahead(const Api& api, ID3D12Device* dev, Ahead::Made* made, int n)
{
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (n <= 0 || !dev || !api.allocate_parameters || !api.destroy_parameters || !api.create_feature || !api.release_feature ||
        FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list))) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) ||
        FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) return 0;
    queue->SetName(L"NeuralAlias DLSS made ahead of a switch");
    int count = 0;
    {
        std::lock_guard<NgxMutex> ngx(g_ngx);
        NVSDK_NGX_Parameter* p = nullptr;
        if (!NA_NGX_OK(reinterpret_cast<PfnParams>(api.allocate_parameters)(&p)) || !p) return 0;
        for (int i = 0; i < n; ++i) {
            set_create_params(p, made[i].key);
            NVSDK_NGX_Handle* h = nullptr;
            const auto t0 = std::chrono::steady_clock::now();
            const NVSDK_NGX_Result r = reinterpret_cast<PfnCreate>(api.create_feature)(list.Get(), NVSDK_NGX_Feature_SuperSampling, p, &h);
            made[i].ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            made[i].handle = NA_NGX_OK(r) ? h : nullptr;
            count += made[i].handle ? 1 : 0;
        }
        reinterpret_cast<PfnDestroy>(api.destroy_parameters)(p);
    }
    bool submitted = false, gpu_done = false;
    if (SUCCEEDED(list->Close())) {
        ID3D12CommandList* lists[] = {list.Get()};
        SubmitOwnWork(queue.Get(), 1, lists);
        submitted = true;
        if (SUCCEEDED(queue->Signal(fence.Get(), 1))) {
            if (fence->GetCompletedValue() < 1) {
                HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (ev && SUCCEEDED(fence->SetEventOnCompletion(1, ev))) WaitForSingleObject(ev, 5000);
                if (ev) CloseHandle(ev);
            }
            gpu_done = fence->GetCompletedValue() >= 1;
        }
    }
    if (gpu_done) return count;
    // Not finished on the graphics card (a lost device) or never given to it: none is used. One never given to
    // the card is released here; one whose work may still run is left, as the levels' warm-up leaves it.
    for (int i = 0; i < n; ++i) {
        if (made[i].handle && !submitted) {
            std::lock_guard<NgxMutex> ngx(g_ngx);
            reinterpret_cast<PfnRelease>(api.release_feature)(static_cast<NVSDK_NGX_Handle*>(made[i].handle));
        }
        made[i].handle = nullptr;
    }
    return 0;
}

// With the thread not working: the made features nobody attached are let go (DLSS's through the runtime held here).
void ahead_release_made()
{
    for (int i = 0; i < g_ahead.made_n; ++i) {
        Ahead::Made& m = g_ahead.made[i];
        if (!m.handle) continue;
        if (g_ahead.target == na::upscaler::Family::Fsr) fsr316::DestroyUpscale(m.handle);
        else if (g_ahead.runtime && g_ahead.api.release_feature) {
            std::lock_guard<NgxMutex> ngx(g_ngx);
            reinterpret_cast<PfnRelease>(g_ahead.api.release_feature)(static_cast<NVSDK_NGX_Handle*>(m.handle));
        }
        m.handle = nullptr;
    }
    g_ahead.made_n = 0;
}

void ahead_work(const std::wstring& path, na::upscaler::Family target)
{
    using na::upscaler::Family;
    if (const auto init = g_thread_init.load(std::memory_order_acquire)) init();
    const auto ms_since = [](std::chrono::steady_clock::time_point t0) {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    };
    const auto began = std::chrono::steady_clock::now();
    bool ok = true;
    char runtime_said[112] = "its library is loaded";
    if (target == Family::Dlss) {
        if (g_ahead.runtime) {
            std::snprintf(runtime_said, sizeof runtime_said, "NVIDIA's runtime was kept started since DLSS was last in use");
        } else {
            const auto t0 = std::chrono::steady_clock::now();
            {
                std::lock_guard<NgxMutex> ngx(g_ngx);
                ok = own_start(g_ahead.device.Get(), path.c_str(), &g_ahead.api, g_ahead.reason);
            }
            g_ahead.runtime = ok;
            std::snprintf(runtime_said, sizeof runtime_said, "NVIDIA's runtime %s in %.0f ms", ok ? "started" : "did NOT start", ms_since(t0));
        }
    }
    int n = 0, made = 0;
    double made_ms = 0;
    if (ok) {
        {   // what every view in use rebuilds now, as the family asked for makes it
            std::lock_guard<std::mutex> lock(g.m);
            for (const View& v : g.views) {
                if (n >= static_cast<int>(kViews)) break;
                if (!v.used || !v.other_known || v.feature < 0 || g.features[v.feature].retired) continue;
                g_ahead.made[n] = Ahead::Made{};
                g_ahead.made[n++].key = v.other;
            }
        }
        std::sort(g_ahead.made, g_ahead.made + n, [](const Ahead::Made& a, const Ahead::Made& b) {
            return static_cast<uint64_t>(a.key.w) * a.key.h < static_cast<uint64_t>(b.key.w) * b.key.h;
        });
        const auto t0 = std::chrono::steady_clock::now();
        if (target == Family::Dlss) {
            made = ngx_make_ahead(g_ahead.api, g_ahead.device.Get(), g_ahead.made, n);
        } else {
            for (int i = 0; i < n; ++i) {
                Ahead::Made& m = g_ahead.made[i];
                const auto t1 = std::chrono::steady_clock::now();
                m.handle = fsr316::CreateUpscale(g_ahead.device.Get(), m.key.w, m.key.h, m.key.ow, m.key.oh, m.key.flags);
                m.ms = ms_since(t1);
                made += m.handle ? 1 : 0;
            }
        }
        made_ms = ms_since(t0);
        g_ahead.made_n = n;
    }
    na::eventlog::Emit("upscaler", "%s got ready ahead of the switch, off the game's thread, in %.0f ms: %s; %d of %d first feature(s) made in %.1f ms%s%s",
                       na::upscaler::Name(target), ms_since(began), runtime_said, made, n, made_ms, ok ? "" : ": ", ok ? "" : g_ahead.reason);
    g_switch_asked_ms.store(GetTickCount64(), std::memory_order_release); // the switch's own wait is counted from here
    g_ahead.state.store(ok ? 2 : 3, std::memory_order_release);
}

// Called with the thread not working (state 0).
void ahead_start(ID3D12Device* device, const std::wstring& path, na::upscaler::Family target)
{
    if (g_ahead.thread.joinable()) g_ahead.thread.join();
    ahead_release_made();
    g_ahead.device = device;
    g_ahead.target = target;
    g_ahead.reason[0] = 0;
    g_ahead.state.store(1, std::memory_order_release);
    try {
        g_ahead.thread = std::thread(ahead_work, path, target);
    } catch (...) {
        // No thread to be had: nothing is got ready, the switch starts and makes everything itself (as it did before).
        g_ahead.state.store(2, std::memory_order_release);
    }
}

// Lets go of what was got ready (the switch was called off or withdrawn, or everything stops). Our NVIDIA
// runtime stays started with `keep_runtime` (it holds no feature); everything stopping lets it go too.
void ahead_drop(bool keep_runtime = false)
{
    if (g_ahead.thread.joinable()) g_ahead.thread.join();
    ahead_release_made();
    if (g_ahead.runtime && !keep_runtime) {
        std::lock_guard<NgxMutex> ngx(g_ngx);
        own_stop(g_ahead.device.Get());
        g_ahead.runtime = false;
    }
    if (!g_ahead.runtime) {
        g_ahead.device.Reset();
        g_ahead.api = Api{};
    }
    g_ahead.state.store(0, std::memory_order_release);
}

// With g.m held, right after a switch attached `target`: the features made ahead become their views' features,
// so the views' first frames make nothing. Returns how many are in place; *ms is the time their making took
// (off the game's thread).
int install_made_locked(na::upscaler::Family target, double* ms)
{
    int placed = 0;
    for (int i = 0; i < g_ahead.made_n; ++i) {
        Ahead::Made& m = g_ahead.made[i];
        if (!m.handle) continue;
        const int slot = free_feature_slot_locked();
        const int vi = slot >= 0 ? find_view_locked(m.key.view, true) : -1;
        if (vi < 0 || g.views[vi].feature >= 0) {
            if (target == na::upscaler::Family::Fsr) fsr316::DestroyUpscale(m.handle);
            else release_handle(m.handle);
            m.handle = nullptr;
            continue;
        }
        Feature& nf = g.features[slot];
        nf = Feature{};
        nf.handle = m.handle;
        nf.render_w = m.key.w;
        nf.render_h = m.key.h;
        nf.out_w = m.key.ow;
        nf.out_h = m.key.oh;
        nf.flags = m.key.flags;
        nf.quality = m.key.q;
        nf.preset = m.key.preset;
        nf.ordered_group = m.key.group;
        View& view = g.views[vi];
        view.used_at = GetTickCount64(); // not drawn yet, but not idle either
        view.feature = slot;
        view.needs_reset = true;
        view.last_rec = -1;
        ++g.stats.features_created;
        g.stats.feature_render_w = nf.render_w;
        g.stats.feature_render_h = nf.render_h;
        g.stats.feature_out_w = nf.out_w;
        g.stats.feature_out_h = nf.out_h;
        g.stats.feature_flags = nf.flags;
        g.stats.feature_preset = nf.preset;
        {
            auto& c = g.stats.creates[g.stats.create_seq % 8];
            c = {++g.stats.create_seq, m.key.view, nf.flags, nf.preset, static_cast<uint32_t>(nf.quality), nf.render_w, nf.render_h, nf.out_w, nf.out_h};
        }
        if (ms) *ms += m.ms;
        m.handle = nullptr;
        ++placed;
    }
    g_ahead.made_n = 0;
    if (placed && target == na::upscaler::Family::Dlss) note_dlss_vram_locked("DLSS's first feature was made ahead of the switch from FSR 3.1, off the frame");
    return placed;
}
} // namespace
#endif

namespace {
std::atomic<OwnAttachedFn> g_own_attached{nullptr};
wchar_t g_search_folder[260] = {}; // written once at boot, before our NGX starts
wchar_t g_dlss_folder[260] = {};   // the same: NeuralAlias's own DLSS file's folder
} // namespace
void SetOwnAttachedListener(OwnAttachedFn fn) { g_own_attached.store(fn, std::memory_order_release); }
void SetOwnDlssFolder(const wchar_t* folder) { wcsncpy_s(g_dlss_folder, folder ? folder : L"", _TRUNCATE); }
const wchar_t* OwnDlssFolder() { return g_dlss_folder; }
void SetOwnSearchFolder(const wchar_t* folder) { wcsncpy_s(g_search_folder, folder ? folder : L"", _TRUNCATE); }
const wchar_t* OwnSearchFolder() { return g_search_folder; }

bool Attach(ID3D12Device* device, const Api& api)
{
    std::lock_guard<std::recursive_mutex> life(g_life_m);
    std::lock_guard<std::mutex> lock(g.m);
    if (g.attached) return g.device.Get() == device && g.caps.available; // stopped after a failure: Evaluate tries again when it is due
    g.caps = Capabilities{};
    if (!device || !api.get_capability_parameters || !api.allocate_parameters || !api.destroy_parameters ||
        !api.create_feature || !api.evaluate_feature || !api.release_feature) {
        set_reason(g.caps.reason, "The NVIDIA DLSS runtime is incomplete (missing entry points).");
        return false;
    }
#if defined(NA_HAVE_NGX_SDK)
    g.device = device;
    g.api = api;
    NVSDK_NGX_Parameter* cap = nullptr;
    NVSDK_NGX_Result r = reinterpret_cast<PfnParams>(api.get_capability_parameters)(&cap);
    if (NA_NGX_FAILED(r) || !cap) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "The NVIDIA runtime refused to describe DLSS (code 0x%08X).", static_cast<unsigned>(r));
        set_reason(g.caps.reason, buf);
        g.stats.last_ngx_result = static_cast<int32_t>(r);
        g.device.Reset();
        g.api = Api{};
        return false;
    }
    g.cap_params = cap;
    // Also here, on the object NVIDIA is asked for its memory use with: set on the creation objects alone, the memory it
    // reports never fell after a release (Dec 27).
    cap->Set(NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1);
    NVSDK_NGX_Parameter* ep = nullptr;
    r = reinterpret_cast<PfnParams>(api.allocate_parameters)(&ep);
    if (NA_NGX_FAILED(r) || !ep) {
        reinterpret_cast<PfnDestroy>(api.destroy_parameters)(cap);
        g.cap_params = nullptr;
        char buf[128];
        std::snprintf(buf, sizeof(buf), "DLSS could not allocate its settings object (code 0x%08X).", static_cast<unsigned>(r));
        set_reason(g.caps.reason, buf);
        g.stats.last_ngx_result = static_cast<int32_t>(r);
        g.device.Reset();
        g.api = Api{};
        return false;
    }
    g.eval_params = ep;
    if (!create_completion_fences(device)) {
        set_reason(g.caps.reason, "Could not create the GPU fences DLSS needs for safe cleanup.");
        reinterpret_cast<PfnDestroy>(api.destroy_parameters)(ep);
        reinterpret_cast<PfnDestroy>(api.destroy_parameters)(cap);
        g.eval_params = g.cap_params = nullptr;
        g.device.Reset();
        g.api = Api{};
        return false;
    }
    g.attached = true;
    g.caps.attached = true;
    g_any_attached.store(true, std::memory_order_release);
    read_caps_locked();
    return g.caps.available;
#else
    set_reason(g.caps.reason, "This build has no NVIDIA DLSS support (SDK headers were not found).");
    return false;
#endif
}

bool UsingFsr316() { return fsr_selected.load(std::memory_order_acquire); }
bool Fsr316GenerationAvailable() { return fsr_generation.load(std::memory_order_acquire); }

static bool init_own(ID3D12Device* device, const wchar_t* data_path,
                     std::optional<na::upscaler::Family> switch_family = std::nullopt)
{
    std::lock_guard<std::recursive_mutex> life(g_life_m);
    {
        std::lock_guard<std::mutex> lock(g.m);
        if (g.attached) return g.device.Get() == device && g.caps.available; // stopped after a failure: Evaluate tries again when it is due
    }
    g_data_path = data_path ? data_path : L"";
    g_start_taken_ahead.store(false, std::memory_order_release);
    // The family: the player's choice where this card and this install allow it, otherwise the one they allow.
    const na::upscaler::Facts facts = read_facts(device);
    const auto wanted = switch_family.value_or(na::upscaler::FromStored(g_wanted.load(std::memory_order_acquire)));
    const bool use_fsr = na::upscaler::Use(wanted, facts) == na::upscaler::Family::Fsr;
    na::eventlog::Emit("upscaler", "start: %s (asked for %s; card=%s, FSR 3.1 files %s)", use_fsr ? "FSR 3.1" : "DLSS", na::upscaler::Name(wanted),
                       facts.software_card ? "software" : facts.nvidia_card ? "NVIDIA" : "not NVIDIA", facts.fsr_installed ? "installed" : "not installed");
    fsr_selected.store(use_fsr, std::memory_order_release);
    fsr_generation.store(false, std::memory_order_release);
    if (use_fsr) {
        std::lock_guard<std::mutex> lock(g.m);
        if (!fsr316::ProbeUpscale(device)) {
            set_reason(g.caps.reason, "FSR Native AA and upscaling require a compatible device and the bundled 3.1.6 upscaler.");
            return false;
        }
        if (!create_completion_fences(device)) {
            set_reason(g.caps.reason, "FSR could not allocate its GPU completion fences.");
            return false;
        }
        g.device = device;
        g.fsr = g.attached = g.caps.attached = g.caps.available = g.caps.optimal_settings = true;
        fsr_generation.store(fsr316::ProbeGeneration(device), std::memory_order_release);
        g_any_attached.store(true, std::memory_order_release);
        g_choice_here.store(true, std::memory_order_release);
        return true;
    }
#if defined(NA_HAVE_NGX_SDK) && defined(NA_HAVE_NGX_LIB)
    {
        std::lock_guard<std::mutex> lock(g.m);
        if (g.attached) return g.device.Get() == device && g.caps.available; // stopped after a failure: Evaluate tries again when it is due
    }
    Api api;
    char reason[128] = {};
    bool started_ahead = false;
    if (g_ahead.state.load(std::memory_order_acquire) != 1 && g_ahead.runtime) {
        if (g_ahead.device.Get() == device) {
            // Started ahead of a switch, or kept started since DLSS was last in use: attached as it is. What
            // else was got ready (the first features) is put in place by the switch itself.
            api = g_ahead.api;
            g_ahead.api = Api{};
            g_ahead.runtime = false;
            started_ahead = true;
            g_start_taken_ahead.store(true, std::memory_order_release);
        } else {
            ahead_drop(); // started for another device: let go before this one's start
        }
    }
    if (!started_ahead && !OwnInit(device, data_path, &api, reason)) {
        std::lock_guard<std::mutex> lock(g.m);
        set_reason(g.caps.reason, reason);
        return false;
    }
    const bool ok = Attach(device, api);
    bool attached = false;
    {
        std::lock_guard<std::mutex> lock(g.m);
        if (g.attached) {
            g.own = true;
            g.caps.own_instance = true;
            attached = true;
            g_choice_here.store(true, std::memory_order_release);
        } else {
            OwnShutdown(device);
        }
    }
    if (attached)
        if (const OwnAttachedFn fn = g_own_attached.load(std::memory_order_acquire)) fn(api);
    return ok;
#else
    (void)device;
    (void)data_path;
    std::lock_guard<std::mutex> lock(g.m);
    set_reason(g.caps.reason, "This build cannot start DLSS on its own (NVIDIA NGX library not included).");
    return false;
#endif
}

bool InitOwn(ID3D12Device* device, const wchar_t* data_path)
{
    if (init_own(device, data_path)) return true;
    // Every caller only hears no: the reason, with NVIDIA's own code, is said here once for each try.
    Capabilities caps;
    {
        std::lock_guard<std::mutex> lock(g.m);
        g.caps.start_failed = true;
        caps = g.caps;
    }
    na::eventlog::Emit("upscaler", "start FAILED: %s (runtime connected=%d, driver too old=%d, NVIDIA feature result 0x%08X)",
                       caps.reason[0] ? caps.reason : "no reason given", caps.attached ? 1 : 0, caps.needs_driver_update ? 1 : 0,
                       static_cast<unsigned>(caps.feature_init_result));
    return false;
}

void Shutdown()
{
    std::lock_guard<std::recursive_mutex> life(g_life_m);
    g_tried_device.Reset();
#if defined(NA_HAVE_NGX_SDK)
    if (!g_ahead_keep) ahead_drop();
#endif
    std::unique_lock<std::mutex> lock(g.m);
    if (g.fsr) {
        g.attached = false; // no new evaluations or preparation while the worker exits
        g.prep = State::Prep{}; // discard a size still being prepared off the frame
        ++g.prep_gen;
        g_prep_cv.wait(lock, [] { return g.creating == 0; });
        for (auto& feature : g.features) {
            if (feature.handle) fsr316::DestroyUpscale(feature.handle);
            feature = Feature{};
        }
        scene_alpha::Release();
    }
    g.fsr = false;
    g_choice_here.store(false, std::memory_order_release);
    fsr_selected.store(false, std::memory_order_release);
    fsr_generation.store(false, std::memory_order_release);
#if defined(NA_HAVE_NGX_SDK)
    if (g.prep.state == Prepared::Making && !g.creating) { // still waiting for the warm-up: given up before it starts
        g.prep = State::Prep{};
        g.prep.gen = ++g.prep_gen;
    }
    // The start-up warm-up releases its features while NVIDIA is attached: waited for (its GPU work is short).
    if (g.warming) g_prep_cv.wait_for(lock, std::chrono::seconds(6), [] { return !g.warming; });
    g.warming = false;
    ++g.warm_gen;
    // An off-frame creation inside NVIDIA's call (without g.m) records its feature before NVIDIA is let go.
    // ...and the release thread finishes the handles it took (it releases them without g.m).
    if (g.creating || g.releasing) g_prep_cv.wait_for(lock, std::chrono::seconds(6), [] { return g.creating == 0 && !g.releasing; });
    std::lock_guard<NgxMutex> ngx(g_ngx);
    g_runtime_life.fetch_add(1, std::memory_order_acq_rel); // whatever is still being made beside the game belongs to nobody now
    if (g.attached) {
        for (const Feature& f : g.features) { // one just made: its own work on the graphics card (not the caller's) ends first
            if (!f.handle || !f.made_fence || f.made_fence->GetCompletedValue() >= f.made_value) continue;
            HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (ev && SUCCEEDED(f.made_fence->SetEventOnCompletion(f.made_value, ev))) WaitForSingleObject(ev, 2000);
            if (ev) CloseHandle(ev);
        }
        for (void* h : g.to_release) release_handle(h);
        g.to_release.clear();
        // Caller guarantees GPU idle: release every owned handle exactly once,
        // tainted ones included.
        for (Feature& f : g.features)
            if (f.handle) {
                release_handle(f.handle);
                ++g.stats.features_released;
            }
        if (g.eval_params) reinterpret_cast<PfnDestroy>(g.api.destroy_parameters)(EP());
        if (g.cap_params) reinterpret_cast<PfnDestroy>(g.api.destroy_parameters)(CP());
        if (g.make_params) reinterpret_cast<PfnDestroy>(g.api.destroy_parameters)(static_cast<NVSDK_NGX_Parameter*>(g.make_params));
    }
    g.make_params = nullptr;
    g.make_queue.Reset();
    g.prep = State::Prep{};
    g.prep.gen = ++g.prep_gen; // a creation still running finds its generation gone and gives up
    g_prep_cv.notify_all();
    na::vram::Set("dlss_features", 0, "DLSS stopped: every feature released");
#if defined(NA_HAVE_NGX_LIB)
    if (g.own && g.device) {
        if (g_ahead_keep) {
            // DLSS -> FSR 3.1: our NVIDIA runtime, now holding no feature, stays started for the way back
            // (see Ahead). Everything stopping lets it go (ahead_drop, above).
            g_ahead.api = g.api;
            g_ahead.device = g.device;
            g_ahead.runtime = true;
        } else {
            OwnShutdown(g.device.Get());
        }
    }
#endif
#endif
    g_any_attached.store(false, std::memory_order_release);
    scene_exposure::Release();
    g.device.Reset();
    for (Record& r : g.recs) r = Record{};
    for (Feature& f : g.features) f = Feature{};
    for (View& v : g.views) v = View{};
    g.api = Api{};
    g.attached = g.own = g.latched = false;
    g.door.Open();
    g_resting.store(false, std::memory_order_release);
    g.cap_params = g.eval_params = nullptr;
    g.exec_calls = 0;
    g.load = {};
    g.evaluated_ms = 0;
    g_loading.store(false, std::memory_order_release);
    g.caps = Capabilities{};
    g.stats = Stats{};
}

bool LetGoUnused(ID3D12Device* device)
{
    std::lock_guard<std::recursive_mutex> life(g_life_m);
    {
        std::lock_guard<std::mutex> lock(g.m);
        if (!g.attached || !device || g.device.Get() != device) return false;
        for (const Record& r : g.recs) if (r.state != RecState::Free) return false;
        for (const Feature& f : g.features) if (f.handle || f.reserved) return false;
    }
    Shutdown();
    return true;
}

bool IsBoundTo(ID3D12Device* device)
{
    std::lock_guard<std::mutex> lock(g.m);
    return g.attached && device && g.device.Get() == device;
}

bool BoundDeviceRemoved()
{
    std::lock_guard<std::mutex> lock(g.m);
    return g.attached && g.device && g.device->GetDeviceRemovedReason() != S_OK;
}

Capabilities GetCapabilities()
{
    std::lock_guard<std::mutex> lock(g.m);
    return g.caps;
}

bool QueryOptimal(uint32_t out_w, uint32_t out_h, Quality q, OptimalSettings* out)
{
    if (!out) return false;
    *out = OptimalSettings{};
    std::lock_guard<std::mutex> lock(g.m);
    if (g.fsr) return fsr316::Optimal(out_w, out_h, q, out);
#if defined(NA_HAVE_NGX_SDK)
    if (!g.attached || !g.caps.available || !out_w || !out_h) return false;
    if (q == Quality::DLAA) { // native resolution by definition
        *out = OptimalSettings{true, out_w, out_h, out_w, out_h, out_w, out_h};
        return true;
    }
    std::lock_guard<NgxMutex> ngx(g_ngx);
    NVSDK_NGX_Parameter* p = CP();
    void* cb = nullptr;
    if (p->Get(NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, &cb) != NVSDK_NGX_Result_Success || !cb) return false;
    p->Set(NVSDK_NGX_Parameter_Width, out_w);
    p->Set(NVSDK_NGX_Parameter_Height, out_h);
    p->Set(NVSDK_NGX_Parameter_PerfQualityValue, static_cast<int>(q));
    p->Set(NVSDK_NGX_Parameter_RTXValue, 0);
    const NVSDK_NGX_Result r = reinterpret_cast<PFN_NVSDK_NGX_DLSS_GetOptimalSettingsCallback>(cb)(p);
    if (NA_NGX_FAILED(r)) return false;
    unsigned int w = 0, h = 0;
    p->Get(NVSDK_NGX_Parameter_OutWidth, &w);
    p->Get(NVSDK_NGX_Parameter_OutHeight, &h);
    if (!w || !h) return false; // mode not offered at this size
    OptimalSettings s{true, w, h, w, h, w, h};
    p->Get(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Width, &s.min_w);
    p->Get(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Height, &s.min_h);
    p->Get(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Width, &s.max_w);
    p->Get(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Height, &s.max_h);
    *out = s;
    return true;
#else
    (void)out_w;
    (void)out_h;
    (void)q;
    return false;
#endif
}

#if defined(NA_HAVE_NGX_SDK)
static void* create_ngx_locked(ID3D12GraphicsCommandList* list, const EvalDesc& d, uint32_t create_w, uint32_t create_h, uint32_t flags)
{
    auto* p = EP();
    p->Reset();
    // Without this NVIDIA keeps a released feature's memory for the next one (its programming guide, 3.14), and every
    // change of level or window size asks for another size: hundreds of MB more after a few switches, until the game ends.
    p->Set(NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1);
    p->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
    p->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
    p->Set(NVSDK_NGX_Parameter_Width, create_w);
    p->Set(NVSDK_NGX_Parameter_Height, create_h);
    p->Set(NVSDK_NGX_Parameter_OutWidth, d.out_w);
    p->Set(NVSDK_NGX_Parameter_OutHeight, d.out_h);
    p->Set(NVSDK_NGX_Parameter_PerfQualityValue, static_cast<int>(d.quality));
    p->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, static_cast<int>(flags));
    p->Set(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, 0);
    {   // Every mode's hint: NGX reads the one matching PerfQualityValue.
        const unsigned int pr = d.preset ? d.preset : static_cast<unsigned int>(NVSDK_NGX_DLSS_Hint_Render_Preset_Default);
        p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, pr);
        p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, pr);
        p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, pr);
        p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, pr);
        p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, pr);
        p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality, pr);
    }
    NVSDK_NGX_Handle* h = nullptr;
    NVSDK_NGX_Result r;
    {
        std::lock_guard<NgxMutex> ngx(g_ngx);
        r = reinterpret_cast<PfnCreate>(g.api.create_feature)(list, NVSDK_NGX_Feature_SuperSampling, p, &h);
    }
    g.stats.last_ngx_result = static_cast<int32_t>(r);
    if (NA_NGX_FAILED(r) || !h) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "DLSS could not start at %ux%u -> %ux%u (NVIDIA code 0x%08X).", d.render_w,
                      d.render_h, d.out_w, d.out_h, static_cast<unsigned>(r));
        latch(buf, ask_of(key_of(d)));
        return nullptr;
    }
    return h;
}
static bool dispatch_ngx_locked(void* handle, ID3D12GraphicsCommandList* list, const EvalDesc& d, bool reset)
{
    auto* p = EP();
    // Every key is written every frame: the object is shared with creation and
    // stale optional resources must never leak into a later evaluation.
    p->Set(NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1); // also here: a feature made off the frame was made with another object
    p->Set(NVSDK_NGX_Parameter_Color, d.color);
    p->Set(NVSDK_NGX_Parameter_Depth, d.depth);
    p->Set(NVSDK_NGX_Parameter_MotionVectors, d.motion);
    p->Set(NVSDK_NGX_Parameter_Output, d.output);
    p->Set(NVSDK_NGX_Parameter_ExposureTexture, d.exposure);
    p->Set(NVSDK_NGX_Parameter_TransparencyMask, static_cast<ID3D12Resource*>(nullptr));
    p->Set(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask, d.bias_current_color);
    p->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, d.jitter_x);
    p->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, d.jitter_y);
    p->Set(NVSDK_NGX_Parameter_MV_Scale_X, d.mv_scale_x);
    p->Set(NVSDK_NGX_Parameter_MV_Scale_Y, d.mv_scale_y);
    p->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, d.pre_exposure);
    p->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, d.exposure_scale);
    p->Set(NVSDK_NGX_Parameter_Reset, reset ? 1 : 0);
    p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, d.render_w);
    p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, d.render_h);
    p->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, 0u);
    p->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, 0u);
    p->Set(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, 0u);
    p->Set(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, 0u);
    p->Set(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, 0u);
    p->Set(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, 0u);
    p->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X, 0u);
    p->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y, 0u);
#ifdef NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_X
    p->Set(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_X, 0u);
    p->Set(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_Y, 0u);
#endif
    NVSDK_NGX_Result r;
    {
        std::lock_guard<NgxMutex> ngx(g_ngx);
        r = reinterpret_cast<PfnEvaluate>(g.api.evaluate_feature)(list, static_cast<NVSDK_NGX_Handle*>(handle), p, nullptr);
    }
    g.stats.last_ngx_result = static_cast<int32_t>(r);
    if (NA_NGX_FAILED(r)) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "DLSS stopped while upscaling (NVIDIA code 0x%08X).", static_cast<unsigned>(r));
        // The failed call may still have recorded work: its use can't be tracked.
        latch(buf, ask_of(key_of(d)));
        return false;
    }
    return true;
}
#endif

// ---- DLSS | FSR 3.1: the switch with no restart ------------------------------------------------
static void notice_switch_request(na::upscaler::Family family)
{
    if (!g_choice_here.load(std::memory_order_acquire) || !g_facts_known.load(std::memory_order_acquire)) {
        g_switch_pending.store(false, std::memory_order_release); // not started (InitOwn reads the choice) or a game's own runtime
        return;
    }
    const na::upscaler::Family now = UsingFsr316() ? na::upscaler::Family::Fsr : na::upscaler::Family::Dlss;
    const bool change = na::upscaler::Use(family, known_facts()) != now;
    if (change && !g_switch_pending.load(std::memory_order_acquire)) {
        g_switch_asked_ms.store(GetTickCount64(), std::memory_order_release);
        g_switch_began_ms.store(GetTickCount64(), std::memory_order_release);
        g_switch_said_ms.store(GetTickCount64(), std::memory_order_release);
        na::eventlog::Emit("upscaler", "switch asked: %s -> %s (no restart: waiting for the graphics card to finish %s's frames)",
                           na::upscaler::Name(now), na::upscaler::Name(family), na::upscaler::Name(now));
    }
    g_switch_pending.store(change, std::memory_order_release);
}
void SetUpscalerWanted(na::upscaler::Family family)
{
    std::lock_guard<std::mutex> request(g_switch_request_m);
    g_wanted.store(na::upscaler::ToStored(family), std::memory_order_release);
    if (!g_switch_committing.load(std::memory_order_acquire)) notice_switch_request(family);
}
bool UpscalerSwitchPending()
{
    if (g_switch_pending.load(std::memory_order_acquire)) return true;
    const uint64_t asked = g_leaving_ms.load(std::memory_order_acquire);
    return asked && GetTickCount64() - asked < 1000; // another graphics device: the same letting go as for a switch
}
bool NvidiaProductsHeld() { return UsingFsr316() || UpscalerSwitchPending(); }
void SetUpscalerHoldProbe(bool (*holds)()) { g_hold_probe.store(holds, std::memory_order_release); }
void SetUpscalerFactsForTests(const na::upscaler::Facts* facts) { g_test_facts.store(facts, std::memory_order_release); }
UpscalerMenu GetUpscalerMenu()
{
    UpscalerMenu m;
    const na::upscaler::Facts facts = known_facts();
    m.family = UsingFsr316() ? na::upscaler::Family::Fsr : na::upscaler::Family::Dlss;
    m.pending = UpscalerSwitchPending();
    m.offered = g_facts_known.load(std::memory_order_acquire) && g_choice_here.load(std::memory_order_acquire) && !facts.software_card;
    m.dlss_offered = na::upscaler::Offered(na::upscaler::Family::Dlss, facts);
    m.fsr_offered = na::upscaler::Offered(na::upscaler::Family::Fsr, facts);
    m.did_not_start = m.pending ? -1 : g_did_not_start.load(std::memory_order_acquire);
    return m;
}

namespace {
void g_ahead_keep_set(bool keep)
{
#if defined(NA_HAVE_NGX_SDK)
    g_ahead_keep = keep;
#else
    (void)keep;
#endif
}
// Called by Evaluate with g.m held while a switch is pending. True: carry on with the family now attached
// (the switch was made, was not needed or was called off). False: this frame is refused, nothing recorded.
bool switch_step(std::unique_lock<std::mutex>& lock)
{
    using na::upscaler::Family;
    if (!g.attached || !(g.own || g.fsr)) { g_switch_pending.store(false, std::memory_order_release); return true; }
    const Family now = g.fsr ? Family::Fsr : Family::Dlss;
    const auto requested = g_wanted.load(std::memory_order_acquire);
    const Family target = na::upscaler::Use(na::upscaler::FromStored(requested), known_facts());
    if (target == now) { g_switch_pending.store(false, std::memory_order_release); return true; }
    uint64_t waited = GetTickCount64() - g_switch_asked_ms.load(std::memory_order_acquire);
    const auto cancel_request = [&] {
        std::lock_guard<std::mutex> request(g_switch_request_m);
        auto expected = requested;
        if (g_wanted.compare_exchange_strong(expected, na::upscaler::ToStored(now)))
            g_switch_pending.store(false, std::memory_order_release);
    };
    const auto call_off = [&](const na::upscaler::Busy& busy) {
        cancel_request();
#if defined(NA_HAVE_NGX_SDK)
        ahead_drop(true); // what was got ready is let go; our NVIDIA runtime, if started, stays started
#endif
        na::eventlog::Emit("upscaler", "switch to %s CALLED OFF after %llu ms, %s stays: uses still running=%u, being made or released=%u, "
                           "Frame Generation / Neural Rendering still holding=%d", na::upscaler::Name(target),
                           static_cast<unsigned long long>(waited), na::upscaler::Name(now), busy.uses_running, busy.being_made,
                           busy.frame_generation_holds ? 1 : 0);
    };
    // One line a second while the switch has not been made: which step it is waiting for.
    const auto still_waiting = [&](const char* what, const na::upscaler::Busy& busy) {
        const uint64_t t = GetTickCount64();
        if (t - g_switch_said_ms.load(std::memory_order_acquire) < 1000) return;
        g_switch_said_ms.store(t, std::memory_order_release);
        na::eventlog::Emit("upscaler", "switch %s -> %s not made yet, %llu ms after it was asked: %s (uses still running=%u, being made or released=%u)",
                           na::upscaler::Name(now), na::upscaler::Name(target),
                           static_cast<unsigned long long>(t - g_switch_began_ms.load(std::memory_order_acquire)), what, busy.uses_running, busy.being_made);
    };
#if defined(NA_HAVE_NGX_SDK)
    if (own_built()) {
        // The family asked for is got ready ahead, off this thread (NVIDIA's runtime towards DLSS, the views'
        // first features both ways); the family in use keeps rebuilding the picture meanwhile.
        const int ahead = g_ahead.state.load(std::memory_order_acquire);
        if (ahead == 0) { ahead_start(g.device.Get(), g_data_path, target); return true; }
        if (ahead == 1) {
            still_waiting(target == Family::Dlss ? "NVIDIA's runtime and DLSS's first feature are still being got ready on their own thread, FSR 3.1 keeps rebuilding the picture"
                                                 : "FSR 3.1's first feature is still being made on its own thread, DLSS keeps rebuilding the picture",
                          na::upscaler::Busy{});
            return true;
        }
        if (ahead == 3) {
            char why_not[128];
            set_reason(why_not, g_ahead.reason);
            ahead_drop();
            g_did_not_start.store(0, std::memory_order_release);
            cancel_request();
            na::eventlog::Emit("upscaler", "DLSS did NOT start (%s); FSR 3.1 stays and was never interrupted", why_not);
            return true;
        }
        waited = GetTickCount64() - g_switch_asked_ms.load(std::memory_order_acquire); // counted from everything being ready
    }
#endif
    na::upscaler::Busy busy;
    // Frame Generation / Neural Rendering still hold work of the old family: it keeps rebuilding the picture
    // until they have let go (they are told to by UpscalerSwitchPending), so no frame goes without.
    if (const auto holds = g_hold_probe.load(std::memory_order_acquire)) busy.frame_generation_holds = holds();
    if (busy.frame_generation_holds) {
        if (waited < kUpscalerSwitchGiveUpMs) {
            still_waiting("Frame Generation / Neural Rendering still hold work of the family in use, which keeps rebuilding the picture", busy);
            return true;
        }
        call_off(busy);
        return true;
    }
    collect_locked();
    for (const Record& r : g.recs) if (r.state != RecState::Free) ++busy.uses_running;
    for (const Feature& f : g.features)
        if (f.handle && f.made_fence && f.made_fence->GetCompletedValue() < f.made_value) ++busy.being_made;
    busy.being_made += static_cast<uint32_t>(g.creating) + (g.warming ? 1u : 0u) + (g.releasing ? 1u : 0u) +
                       (g.prep.state == Prepared::Making ? 1u : 0u) + static_cast<uint32_t>(g.to_release.size());
    if (na::upscaler::NextStep(busy) == na::upscaler::Step::Wait) {
        if (waited < kUpscalerSwitchGiveUpMs) {
            still_waiting("the graphics card is still finishing the frames already given, these frames go without a rebuilt picture", busy);
            return false; // this frame is not rebuilt: the old family's last uses finish
        }
        call_off(busy);
        return true;
    }
    const ComPtr<ID3D12Device> device = g.device;
    // Try acquisition only: lifecycle callers may hold g_life_m while waiting
    // for g.m. No other evaluation may record while the old backend is retired.
    std::unique_lock<std::recursive_mutex> life(g_life_m, std::try_to_lock);
    if (!life.owns_lock()) return false;
    {
        std::lock_guard<std::mutex> request(g_switch_request_m);
        if (g_wanted.load(std::memory_order_acquire) != requested) return true;
        g_switch_committing.store(true, std::memory_order_release);
    }
    lock.unlock();
    const uint64_t began = GetTickCount64();
    bool started = false, fell_back = false, taken_ahead = false;
    double stop_ms = 0, start_ms = 0; // where the game's thread was held: stopping the old family, starting the new one
    const auto ms_since = [](std::chrono::steady_clock::time_point t0) {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    };
    char why_not[128] = {};
    {
        const std::wstring path = g_data_path;
        const auto t_stop = std::chrono::steady_clock::now();
        g_ahead_keep_set(true);
        Shutdown(); // every use finished on the graphics card (checked above); nothing new was recorded since
        g_ahead_keep_set(false);
        stop_ms = ms_since(t_stop);
        g_tried_device = device;
        const auto t_start = std::chrono::steady_clock::now();
        started = init_own(device.Get(), path.c_str(), target);
        start_ms = ms_since(t_start);
        taken_ahead = g_start_taken_ahead.load(std::memory_order_acquire);
        if (!started) {
            set_reason(why_not, GetCapabilities().reason);
            // The family asked for does not start here: the one that worked comes back, the menu says it, and the player may choose it again.
            g_did_not_start.store(target == Family::Fsr ? 1 : 0, std::memory_order_release);
            auto expected = requested;
            g_wanted.compare_exchange_strong(expected, na::upscaler::ToStored(now));
            Shutdown();
            g_tried_device = device;
            fell_back = init_own(device.Get(), path.c_str(), now);
        }
    }
    lock.lock();
    int in_place = 0;
    double made_ms = 0;
#if defined(NA_HAVE_NGX_SDK)
    if (started && g_ahead.target == target && (g.fsr ? Family::Fsr : Family::Dlss) == target)
        in_place = install_made_locked(target, &made_ms);
    // Nothing got ready is left behind; our NVIDIA runtime kept started (DLSS -> FSR 3.1) stays.
    if (g_ahead.state.load(std::memory_order_acquire) != 1) ahead_drop(true);
#endif
    const uint64_t took = GetTickCount64() - began;
    char first_said[128];
    if (in_place) std::snprintf(first_said, sizeof first_said, "; %d first feature(s) made ahead in %.1f ms off the game's thread are in place", in_place, made_ms);
    else std::snprintf(first_said, sizeof first_said, "; no first feature was made ahead, the first frame makes it");
    if (started) {
        // Counted from the ask itself (`waited` restarts once NVIDIA's runtime is ready).
        const uint64_t since_asked = GetTickCount64() - g_switch_began_ms.load(std::memory_order_acquire);
        na::eventlog::Emit("upscaler", "switched with no restart: %s -> %s, %llu ms after it was asked, the game's thread held %llu ms "
                           "(stopping %s %.1f ms, starting %s %.1f ms%s%s)",
                           na::upscaler::Name(now), na::upscaler::Name(target), static_cast<unsigned long long>(since_asked),
                           static_cast<unsigned long long>(took), na::upscaler::Name(now), stop_ms, na::upscaler::Name(target), start_ms,
                           target != Family::Dlss ? "" : taken_ahead ? ", NVIDIA's runtime was taken ready from its own thread"
                                                                     : ", NVIDIA's runtime was NOT ready and was started on the game's thread",
                           first_said);
        g_switch_first_feature.store(true, std::memory_order_release);
    } else
        na::eventlog::Emit("upscaler", "%s did NOT start (%s); %s %s (the game's thread was held %llu ms)", na::upscaler::Name(target),
                           why_not[0] ? why_not : "no reason given", na::upscaler::Name(now), fell_back ? "is back on" : "did NOT come back either",
                           static_cast<unsigned long long>(took));
    {
        std::lock_guard<std::mutex> request(g_switch_request_m);
        g_switch_committing.store(false, std::memory_order_release);
        g_switch_pending.store(false, std::memory_order_release);
        notice_switch_request(na::upscaler::FromStored(g_wanted.load(std::memory_order_acquire)));
    }
    return true;
}
} // namespace

// ---- a feature made beside the game (EvalDesc::load_beside) --------------------------------------
// VARIANT: dlss/loads-beside-the-game. The alternative, dlss/made-on-the-frame, is what every other caller gets.
// NVIDIA loads a model when the first feature with it is made: 10 to 60 ms with the driver's saved shaders at hand, seconds
// without them (13 s at one start, 2.1 s at a click on another model), and the game stood still for all of it. Now no frame
// does: the feature is made on a thread of its own, the frames that meet it wait core/load_wait.hpp's moment and are then
// left as the game drew them, and the first frame after it is made takes it up.
static Prepared prepare_locked(const Key& k); // PrepareFeature, below
static const char* const kLoading = "DLSS is loading beside the game; its frames are left as it drew them meanwhile.";
bool Loading() { return g_loading.load(std::memory_order_acquire); }
bool Resting() { return g_resting.load(std::memory_order_acquire); }

static bool refuse_loading_locked()
{
    const uint64_t now = GetTickCount64();
    g.load.Met(now);
    g.load.Passed();
    if (g.load.SaySlow(now))
        na::eventlog::Emit("dlss_load", "still loading after %llu s; the game goes on with its own picture (%s)",
                           static_cast<unsigned long long>((now - g.load.since_ms) / 1000), g.warming ? "the levels are being warmed" : "a feature is being made");
    set_reason(g.stats.reason, kLoading);
    g_loading.store(true, std::memory_order_release);
    return false;
}
// Waits for `done` (with g.m, on g_prep_cv) as long as this frame may. True: done.
template <class Done>
static bool wait_for_load_locked(std::unique_lock<std::mutex>& lock, bool picture, Done done)
{
    if (done()) return true;
    g.load.Met(GetTickCount64());
    const uint32_t may = g.load.MayHold(picture);
    if (!may) return false;
    const na::stall::Step stall("DLSS: a frame waits for NVIDIA to make a feature");
    const auto t0 = std::chrono::steady_clock::now();
    const bool ok = g_prep_cv.wait_for(lock, std::chrono::milliseconds(may), done);
    g.load.Held(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    return ok;
}
// DLSS showed its picture a moment ago, so a frame without it would be seen.
static bool picture_on_screen_locked() { return g.evaluated_ms && GetTickCount64() - g.evaluated_ms < 500; }

#if defined(NA_HAVE_NGX_SDK)
enum class Beside { Ready, OnTheFrame, Loading };
// With g.m held, for a frame none of whose features fits `k`. Ready: g.prep holds it. OnTheFrame: NVIDIA refused it there
// (the frame's own try gives the reason), or what is ready belongs to another view that is about to take it up.
static Beside load_beside_locked(std::unique_lock<std::mutex>& lock, const Key& k, bool never_hold)
{
    const bool picture = !never_hold && picture_on_screen_locked();
    // The start-up warm-up comes first: a larger feature evaluated after a smaller one was made is spoiled (warm_levels).
    if (!wait_for_load_locked(lock, picture, [] { return !g.warming; })) return Beside::Loading;
    const auto mine = [&] { return g.prep.state != Prepared::None && g.prep.key == k; };
    if (!mine() && na::memory_watch::Crowded()) return Beside::OnTheFrame; // memory_watch.hpp: made beside the frame it runs far slower there
    if (!mine() && !wait_for_load_locked(lock, picture, [] { return g.prep.state != Prepared::Making; })) return Beside::Loading;
    if (!mine()) {
        if (g.prep.state == Prepared::Ready && g.prep.key.view != k.view && GetTickCount64() - g.prep.done_ms < 1000) return Beside::OnTheFrame;
        if (prepare_locked(k) == Prepared::None) return Beside::Loading; // stopped or switching meanwhile
    }
    if (!wait_for_load_locked(lock, picture, [&] { return !mine() || g.prep.state != Prepared::Making; }) || !mine()) return Beside::Loading;
    return g.prep.state == Prepared::Ready ? Beside::Ready : Beside::OnTheFrame;
}
#endif

bool Evaluate(ID3D12GraphicsCommandList* list, const EvalDesc& d, bool* history_reset)
{
    if (history_reset) *history_reset = false;
    g_loading.store(false, std::memory_order_release);
    g_resting.store(false, std::memory_order_release);
    const na::diag::crumbs::Scope crumb(list, "NeuralAlias DLSS evaluate");
    const InjectorCallScope origin;
    LARGE_INTEGER lq0{};
    QueryPerformanceCounter(&lq0);
    std::unique_lock<std::mutex> lock(g.m);
    {   // WHY log: the game's thread waiting for the backend's lock (a creation, warm-up or release holds it).
        LARGE_INTEGER lq1{}, hz{};
        QueryPerformanceCounter(&lq1);
        QueryPerformanceFrequency(&hz);
        const double waited = double(lq1.QuadPart - lq0.QuadPart) * 1000.0 / double(hz.QuadPart);
        if (waited > 2.0) {
            char what[96];
            std::snprintf(what, sizeof what, "dlss_lock_wait (held by %s)", g.holder);
            na::diag::release_trace::Note(what, waited, GetTickCount64());
            na::eventlog::Emit("release_trace", "what=dlss_lock_wait thread=game ms=%.2f holder=%s at_tick=%llu", waited, g.holder,
                               static_cast<unsigned long long>(GetTickCount64()));
        }
    }
    if (!list) return false;
    if (g_switch_committing.load(std::memory_order_acquire)) return false;
    if (const char* bad = Validate(d)) {
        ++g.stats.rejected;
        set_reason(g.stats.reason, bad);
        return false;
    }
    if (g_switch_pending.load(std::memory_order_acquire) && !switch_step(lock)) {
        set_reason(g.stats.reason, "Changing between DLSS and FSR 3.1: waiting for the graphics card to finish the frames already given.");
        return false;
    }
#if defined(NA_HAVE_NGX_SDK)
    // A switch that was withdrawn leaves nothing got ready behind (its features hold video memory); our NVIDIA
    // runtime, if started, stays started.
    if (!g_switch_pending.load(std::memory_order_acquire)) {
        const int ahead = g_ahead.state.load(std::memory_order_acquire);
        if (ahead == 2 || ahead == 3) ahead_drop(true);
    }
#endif
    if (!g.attached) {
        set_reason(g.stats.reason, g.caps.reason[0] ? g.caps.reason : "DLSS is not connected to an NVIDIA runtime.");
        return false;
    }
    if (!open_latch_locked(ask_of(key_of(d)))) {
        g_resting.store(true, std::memory_order_release);
        return false;
    }
    if (!g.caps.available) {
        set_reason(g.stats.reason, g.caps.reason);
        return false;
    }
    collect_locked();
    const D3D12_COMMAND_LIST_TYPE type = list->GetType();
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        ++g.stats.rejected;
        set_reason(g.stats.reason, "DLSS must be recorded on a graphics or compute command list.");
        return false;
    }
    {
        ComPtr<ID3D12Device> dev;
        if (FAILED(list->GetDevice(IID_PPV_ARGS(&dev))) || dev.Get() != g.device.Get()) {
            ++g.stats.rejected;
            set_reason(g.stats.reason, "This frame comes from a different graphics device than DLSS was started on.");
            return false;
        }
    }
    if (g.fsr) {
        if (const char* why = fsr316::ValidatePlanes(g.device.Get(), d)) {
            ++g.stats.rejected;
            set_reason(g.stats.reason, why);
            return false;
        }
    }
    const int vi = find_view_locked(d.view_id, true);
    if (vi < 0) {
        ++g.stats.rejected;
        set_reason(g.stats.reason, "Too many separate views are using DLSS at once.");
        return false;
    }
    View& view = g.views[vi];
    view.used_at = GetTickCount64();
    drop_idle_views_locked(vi, view.used_at);
    const Key key = key_of(d);
    view.other = key_for(d, !g.fsr);
    view.other_known = true;
    const uint32_t flags = key.flags;
    const uint32_t preset = key.preset;
    // Dynamic resolution: a smaller render size fits the view's existing feature.
    const Feature* cur = view.feature >= 0 ? &g.features[view.feature] : nullptr;
    // REVIEW-G2-001: create at the source's maximum render size, so dynamic
    // resolution anywhere up to it keeps the same feature and history.
    const uint32_t create_w = key.w;
    const uint32_t create_h = key.h;
    bool fits = cur && !cur->tainted && !cur->recreate && cur->ordered_group == d.ordered_feature_group &&
                      cur->out_w == d.out_w && cur->out_h == d.out_h && cur->flags == flags &&
                      cur->quality == d.quality && cur->preset == preset && create_w <= cur->render_w && create_h <= cur->render_h;
    // A submitted predecessor supplies a fence dependency. A predecessor on
    // this same list is ordered by the list itself. Separate unsubmitted lists
    // may execute in either order: give the new recording independent history
    // NOW, before emitting NGX work. Resetting a future frame cannot repair a
    // concurrent use of one feature's internal resources.
    int pred = -1;
    uint64_t pred_gen = 0;
    bool same_again = false; // the feature is right, but a recording not submitted yet still uses it
    if (fits && view.last_rec >= 0) {
        const Record& pr = g.recs[view.last_rec];
        if (pr.gen == view.last_rec_gen && pr.state != RecState::Free && pr.feature == view.feature) {
            if (pr.state == RecState::Recorded && pr.list != list) {
                fits = false;
                same_again = true;
            } else {
                pred = view.last_rec;
                pred_gen = pr.gen;
            }
        }
    }
    // Reserve completion capacity before NGX can record any GPU commands.
    bool record_available = false;
    for (const Record& rec : g.recs) record_available |= rec.state == RecState::Free;
    if (!record_available) {
        ++g.stats.refused_busy;
        set_reason(g.stats.reason, "DLSS completion tracking is full; this frame uses the game's upscaler.");
        return false;
    }
    if (fits) g_switch_first_feature.store(false, std::memory_order_release); // made before this frame (ahead of a switch, or an earlier frame)
#if defined(NA_HAVE_NGX_SDK)
    if (!fits && !same_again && d.load_beside && !g.fsr && !g_inline_for_tests.load(std::memory_order_relaxed)) {
        const Beside how = load_beside_locked(lock, key, d.never_hold);
        // g.m was let go while it waited: DLSS may have been stopped, or the view forgotten.
        if (!g.attached || g.latched) return false;
        if (how == Beside::Loading || find_view_locked(d.view_id, false) != vi) return refuse_loading_locked();
    }
#endif
    if (!fits && g.prep.state == Prepared::Ready && g.prep.slot >= 0 && g.prep.key == key) {
        // Made off the frame for exactly this (PrepareFeature): adopted, nothing is made on this frame.
        const int slot = g.prep.slot;
        Feature& nf = g.features[slot];
        nf.prepared = false;
        if (nf.ordered_group) {
            for (Feature& other : g.features) {
                if (&other != &nf && other.handle && !other.retired && other.ordered_group == nf.ordered_group &&
                    (other.render_w > nf.render_w || other.render_h > nf.render_h)) other.recreate = true;
            }
        }
        retire_feature_locked(view.feature); // released once every use of it has completed
        view.feature = slot;
        view.needs_reset = true;
        view.last_rec = -1; // a new feature: nothing to order against
        view.wait_fence = g.prep.fence;
        view.wait_value = g.prep.value;
        ++g.stats.features_created;
        ++g.prep_stats.adopted;
        g_switch_first_feature.store(false, std::memory_order_release); // made off the frame: nothing of it on this thread
        g.stats.feature_render_w = nf.render_w;
        g.stats.feature_render_h = nf.render_h;
        g.stats.feature_out_w = nf.out_w;
        g.stats.feature_out_h = nf.out_h;
        g.stats.feature_flags = nf.flags;
        g.stats.feature_preset = nf.preset;
        {
            auto& c = g.stats.creates[g.stats.create_seq % 8];
            c = {++g.stats.create_seq, d.view_id, nf.flags, nf.preset, static_cast<uint32_t>(nf.quality), nf.render_w, nf.render_h, nf.out_w, nf.out_h};
        }
        g.prep = State::Prep{};
        g.prep.gen = ++g.prep_gen;
        pred = -1;
        fits = true;
        collect_locked();
    }
    if (!fits && g.warming) {
        // The start-up warm-up of the levels is still making its small features: the session's first real
        // feature is made after them (see warm_levels). Only the first frames can meet this. They wait a moment together
        // (core/load_wait.hpp); going on to make the feature then would only wait for NVIDIA's lock, which the warm-up holds,
        // for as long as it takes. So the frame is left as the game drew it.
        g.load.Met(GetTickCount64());
        if (const uint32_t may = g.load.MayHoldAtStart()) {
            const na::stall::Step stall("DLSS: a frame waits for the levels' warm-up");
            const auto t0 = std::chrono::steady_clock::now();
            g_prep_cv.wait_for(lock, std::chrono::milliseconds(may), [] { return !g.warming; });
            const double held = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            g.load.Held(held);
            g.prep_stats.warm_waited_ms += held;
        }
        // g.m was let go while it waited: DLSS may have been stopped, or the view forgotten.
        if (!g.attached || g.latched) return false;
        if (g.warming || find_view_locked(d.view_id, false) != vi) return refuse_loading_locked();
    }
    if (!fits) {
        // R-305: secure a slot BEFORE giving up the current feature, so no handle is ever lost.
        const int slot = free_feature_slot_locked();
        if (slot < 0) {
            ++g.stats.refused_busy;
            set_reason(g.stats.reason, "Older DLSS work is still on the GPU; this frame is left to the game's own upscaler.");
            return false;
        }
        void* h = nullptr;
        const auto made_t0 = std::chrono::steady_clock::now();
        if (g.fsr) {
            h = fsr316::CreateUpscale(g.device.Get(), create_w, create_h, d.out_w, d.out_h, flags);
            if (!h) latch("FSR could not create the exact 3.1.6 reconstruction context.", ask_of(key));
        }
#if defined(NA_HAVE_NGX_SDK)
        else h = create_ngx_locked(list, d, create_w, create_h, flags);
#endif
        if (g_switch_first_feature.exchange(false, std::memory_order_acq_rel))
            na::eventlog::Emit("upscaler", "first %s feature after the switch %s on the game's thread in %.1f ms (%ux%u -> %ux%u): none made ahead of the switch fitted this view's description",
                               g.fsr ? "FSR 3.1" : "DLSS", h ? "made" : "NOT made",
                               std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - made_t0).count(), create_w, create_h, d.out_w, d.out_h);
        if (!h) return false;
        Feature& nf = g.features[slot];
        nf = Feature{};
        nf.handle = h;
        nf.render_w = create_w;
        nf.render_h = create_h;
        nf.out_w = d.out_w;
        nf.out_h = d.out_h;
        nf.flags = flags;
        nf.quality = d.quality;
        nf.preset = preset;
        nf.ordered_group = d.ordered_feature_group;
        if (nf.ordered_group) {
            // Reproduced on an HDR Resistance replay with independent resources for the two views.
            // A new small feature broke the existing larger view. A newly created larger view
            // produced clean frames, and it did not change the small view's temporal output.
            // Keep recorded/submitted work alive under the normal feature retirement rules.
            for (Feature& other : g.features) {
                if (other.handle && !other.retired && other.ordered_group == nf.ordered_group &&
                    (other.render_w > create_w || other.render_h > create_h)) other.recreate = true;
            }
        }
        retire_feature_locked(view.feature); // released once every use of it has completed
        view.feature = slot;
        view.needs_reset = true;
        ++g.stats.features_created;
        g.stats.feature_render_w = create_w;
        g.stats.feature_render_h = create_h;
        g.stats.feature_out_w = d.out_w;
        g.stats.feature_out_h = d.out_h;
        g.stats.feature_flags = flags;
        g.stats.feature_preset = d.preset;
        {
            auto& c = g.stats.creates[g.stats.create_seq % 8];
            c = {++g.stats.create_seq, d.view_id, flags, preset, static_cast<uint32_t>(d.quality), create_w, create_h, d.out_w, d.out_h};
        }
        collect_locked(); // the retired feature may already be free of uses
#if defined(NA_HAVE_NGX_SDK)
        if (!g.fsr) note_dlss_vram_locked("a DLSS feature was made on the frame");
#endif
    }
#if defined(NA_HAVE_NGX_SDK)
    // NVIDIA is asked by one thread at a time: while another makes a feature (a level got ready), this frame waits its moment.
    std::unique_lock<NgxMutex> ngx(g_ngx, std::defer_lock);
    if (!g.fsr && d.load_beside && !ngx.try_lock()) {
        g.load.Met(GetTickCount64());
        const uint32_t may = g.load.MayHold(!d.never_hold && picture_on_screen_locked());
        bool got = false;
        if (may) {
            const na::stall::Step stall("DLSS: a frame waits for NVIDIA's work on another thread");
            const auto t0 = std::chrono::steady_clock::now();
            got = ngx.try_lock_for(std::chrono::milliseconds(may));
            g.load.Held(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        }
        if (!got) return refuse_loading_locked(); // nothing is recorded; the feature stays the view's
    }
#endif
    Feature& ft = g.features[view.feature];
    const bool reset = d.reset || view.needs_reset;
    bool ok = false;
    uint64_t measured = 0;
    if (g.fsr) {
        ok = fsr316::Upscale(ft.handle, list, d, reset);
        if (!ok) latch("FSR 3.1.6 rejected the reconstruction dispatch.", ask_of(key));
        else if (d.keep_scene_alpha) {
            // FSR writes 1 into every pixel's alpha; DLSS hands the game's own through.
            const char* why = "";
            const bool kept = scene_alpha::Record(list, d, &why);
            static na::eventlog::Edge edge;
            const auto out_format = d.output->GetDesc().Format;
            if (edge.Changed((int64_t(out_format) << 8) ^ (int64_t(d.view_id) << 20) ^ (kept ? 1 : 0)))
                na::eventlog::Emit("scene_alpha", "upscaler=FSR3.1 view=%llu format=%d %ux%u -> %ux%u kept=%d%s%s", static_cast<unsigned long long>(d.view_id),
                                   static_cast<int>(out_format), d.render_w, d.render_h, d.out_w, d.out_h, kept ? 1 : 0,
                                   kept ? "" : " why=", kept ? "" : why[0] ? why : "the picture has no alpha");
        }
    }
#if defined(NA_HAVE_NGX_SDK)
    else {
        const na::stall::Step recording("DLSS: NVIDIA records the picture's work");
        if (steers_exposure(d)) {
            const auto slot = static_cast<uint32_t>(std::find_if(std::begin(g.recs), std::end(g.recs), [](const Record& r) { return r.state == RecState::Free; }) - g.recs);
            if (scene_exposure::Record(list, d.color, d.render_w, d.render_h, slot, view.lit_from)) measured = g.rec_gen + 1; // this evaluation's number, below
            if (reset) view.exposure.Restarted(g.rec_gen + 1);
            EvalDesc steered = d;
            steered.exposure_scale = steered.pre_exposure = view.exposure.scale; // both: see scene_exposure.hpp
            ok = dispatch_ngx_locked(ft.handle, list, steered, reset);
        } else
            ok = dispatch_ngx_locked(ft.handle, list, d, reset);
    }
#endif
    if (!ok) {
        ft.tainted = true; // a failed SDK call may already have recorded work
        return false;
    }
    view.needs_reset = false;
    bool tracked = false;
    for (int ri = 0; ri < static_cast<int>(kRecords); ++ri) {
        Record& rec = g.recs[ri];
        if (rec.state != RecState::Free) continue;
        rec.state = RecState::Recorded;
        rec.list = list;
        rec.feature = view.feature;
        rec.view = vi;
        rec.recorded_at = g.exec_calls;
        rec.gen = ++g.rec_gen;
        rec.measured = measured;
        rec.pred = pred;
        rec.pred_gen = pred_gen;
        rec.after = std::move(view.wait_fence); // the first evaluation of an adopted feature waits for its creation
        rec.after_value = view.wait_value;
        view.wait_value = 0;
        view.last_rec = ri;
        view.last_rec_gen = rec.gen;
        ++ft.outstanding;
        tracked = true;
        break;
    }
    if (!tracked) {
        // R-301: an untracked use is never forgotten; R-303: its order can't be
        // enforced either, so the view's next frame gets a separate feature.
        ft.tainted = true;
        retire_feature_locked(view.feature);
        view.feature = -1;
        view.last_rec = -1;
        ++g.stats.untracked;
    }
    ++g.stats.evaluates;
    g.door.Good(); // a good stretch forgives an earlier failure
    if (key.w == key.ow && key.h == key.oh) { g.full = key; g.full_known = true; }
    g.evaluated_ms = GetTickCount64();
    if (g.load.Any() && !g.warming && g.prep.state != Prepared::Making) {
        const auto load = g.load.Take();
        if (load.passed || load.held_ms >= 20)
            na::eventlog::Emit("dlss_load", "%ux%u -> %ux%u quality=%s preset=%u in use %llu ms after a frame first asked: %u frames were left as the game drew them, "
                               "the game waited %u ms in all (NVIDIA took %.1f ms on its own thread)", key.w, key.h, key.ow, key.oh, QualityName(key.q), key.preset,
                               static_cast<unsigned long long>(g.evaluated_ms - load.since_ms), load.passed, load.held_ms, g.prep_stats.last_ms);
    }
    if (history_reset) *history_reset = reset;
    set_reason(g.stats.reason, "");
    return true;
}

static void on_executed_locked(ID3D12CommandQueue* queue, uint32_t count, ID3D12CommandList* const* lists);

bool ReleaseIfDeviceRemoved()
{
    if (!g_any_attached.load(std::memory_order_acquire)) return false;
    {
        std::lock_guard<std::mutex> lock(g.m);
        if (!g.attached || !g.device || g.device->GetDeviceRemovedReason() == S_OK) return false;
        na::diag::ReportIfRemoved(g.device.Get());
    }
    Shutdown(); // see OnExecuted: a removed device must not stay pinned
    return true;
}

void OnExecuted(ID3D12CommandQueue* queue, uint32_t count, ID3D12CommandList* const* lists)
{
    if (!queue || !lists || !count || !g_any_attached.load(std::memory_order_acquire)) return;
    {
        std::lock_guard<std::mutex> lock(g.m);
        if (!g.attached) return;
        if (!g.device || g.device->GetDeviceRemovedReason() == S_OK) {
            on_executed_locked(queue, count, lists);
            return;
        }
        na::diag::ReportIfRemoved(g.device.Get());
    }
    // Hardware session (G2-004): the bound device was removed. D3D12 devices
    // are per-adapter singletons, so while we (or NGX) hold it the game's
    // D3D12CreateDevice gets the SAME removed device back and can never
    // recover. Nothing can still run on a removed device: shut down now,
    // releasing NGX and every reference; EnsureOn restarts on the new device.
    Shutdown();
}

static void on_executed_locked(ID3D12CommandQueue* queue, uint32_t count, ID3D12CommandList* const* lists)
{
    ++g.exec_calls;
    for (Record& rec : g.recs) {
        if (rec.state != RecState::Recorded) continue;
        bool in_submission = false;
        for (uint32_t k = 0; k < count; ++k)
            if (lists[k] == rec.list) { in_submission = true; break; }
        if (!in_submission) continue;
        rec.queue = queue;
        const uint64_t value = ++rec.next_value;
        if (FAILED(queue->Signal(rec.fence.Get(), value))) {
            use_ended(rec.feature, false); // completion can never be proven
            free_record(rec);
            continue;
        }
        rec.value = value;
        rec.state = RecState::Submitted;
    }
    collect_locked();
}

// The graphics card waits for `value`. Where the queue cannot be told to, this thread waits instead: the work that
// follows reads what comes before it, so it never goes without. (That work is submitted; a removed device completes it.)
static void order_after(ID3D12CommandQueue* queue, ID3D12Fence* fence, uint64_t value)
{
    if (fence->GetCompletedValue() >= value) return;
    if (SUCCEEDED(queue->Wait(fence, value))) { ++g.stats.queue_waits; return; }
    if (FAILED(fence->SetEventOnCompletion(value, nullptr)))
        while (fence->GetCompletedValue() < value) Sleep(1);
}

void BeforeExecute(ID3D12CommandQueue* queue, uint32_t count, ID3D12CommandList* const* lists)
{
    if (!queue || !lists || !count || !g_any_attached.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(g.m);
    if (!g.attached) return;
    const auto index_of = [&](ID3D12CommandList* l) -> int {
        for (uint32_t k = 0; k < count; ++k)
            if (lists[k] == l) return static_cast<int>(k);
        return -1;
    };
    for (Record& rec : g.recs) {
        if (rec.state == RecState::Recorded && rec.after && index_of(rec.list) >= 0) {
            // The feature was made off the frame on our own queue: this queue waits for that on the GPU.
            order_after(queue, rec.after.Get(), rec.after_value);
            rec.after.Reset();
        }
        if (rec.state != RecState::Recorded || rec.pred < 0) continue;
        const int self = index_of(rec.list);
        if (self < 0) continue;
        const Record& pr = g.recs[rec.pred];
        const bool live = pr.gen == rec.pred_gen && pr.state != RecState::Free;
        rec.pred = -1;
        if (!live) continue; // the previous evaluation already completed
        if (pr.state == RecState::Submitted) {
            // Same queue: already ordered. Finished: nothing to wait for.
            if (pr.queue != queue) order_after(queue, pr.fence.Get(), pr.value);
            continue;
        }
        // Still unsubmitted: fine when it runs earlier in this same submission
        // (or on the same list). Otherwise the game submitted this view's
        // frames out of order; nothing recorded can be reordered now, so the
        // view's next frame restarts its history.
        const int at = index_of(pr.list);
        if (at >= 0 && at <= self) continue;
        ++g.stats.order_violations;
        if (rec.view >= 0) g.views[rec.view].needs_reset = true;
    }
}

namespace {
std::atomic<bool (*)(ID3D12Device*, const wchar_t*)> g_init_override{nullptr};
std::atomic<bool (*)(ID3D12Device*)> g_removed_probe{nullptr};
bool device_removed(ID3D12Device* d)
{
    if (auto probe = g_removed_probe.load(std::memory_order_acquire)) return probe(d);
    return d && d->GetDeviceRemovedReason() != S_OK;
}
} // namespace

void SetInitOwnOverrideForTests(bool (*init)(ID3D12Device*, const wchar_t*)) { g_init_override.store(init); }
void SetDeviceRemovedProbeForTests(bool (*removed)(ID3D12Device*)) { g_removed_probe.store(removed); }

void ForgetFailedStart()
{
    std::lock_guard<std::recursive_mutex> life(g_life_m);
    g_tried_device.Reset();
}

bool LeaveOtherDevice(ID3D12Device* next)
{
    std::unique_lock<std::recursive_mutex> life(g_life_m, std::try_to_lock);
    if (!life.owns_lock()) return false;
    ComPtr<ID3D12Device> bound;
    {
        std::lock_guard<std::mutex> lock(g.m);
        if (g.attached) bound = g.device;
    }
    if (!bound || bound.Get() == next) { g_leaving_ms.store(0, std::memory_order_release); return true; }
    if (!device_removed(bound.Get())) { // a removed device runs nothing any more: nothing to wait for
        g_leaving_ms.store(GetTickCount64(), std::memory_order_release);
        na::upscaler::Busy busy;
        if (const auto holds = g_hold_probe.load(std::memory_order_acquire)) busy.frame_generation_holds = holds();
        std::lock_guard<std::mutex> lock(g.m);
        collect_locked();
        for (const Record& r : g.recs) if (r.state != RecState::Free) ++busy.uses_running;
        for (const Feature& f : g.features)
            if (f.handle && f.made_fence && f.made_fence->GetCompletedValue() < f.made_value) ++busy.being_made;
        busy.being_made += static_cast<uint32_t>(g.creating) + (g.warming ? 1u : 0u) + (g.releasing ? 1u : 0u) +
                           (g.prep.state == Prepared::Making ? 1u : 0u);
        if (na::upscaler::NextStep(busy) == na::upscaler::Step::Wait) return false;
    }
    Shutdown();
    g_tried_device.Reset();
    g_leaving_ms.store(0, std::memory_order_release);
    na::eventlog::Emit("upscaler", "the game draws on another graphics device: let go of the old one, started again on the new one");
    return true;
}

bool EnsureOn(ID3D12Device* device, const wchar_t* data_path, char* why, size_t why_size)
{
    const auto said = [&](bool on, const char* text = nullptr) {
        if (!on && why && why_size) std::snprintf(why, why_size, "%s", text ? text : GetCapabilities().reason);
        return on;
    };
    if (!device) return said(false, "DLSS start-up was called without a device.");
    std::lock_guard<std::recursive_mutex> life(g_life_m);
    ComPtr<ID3D12Device> bound;
    bool available = false;
    {
        std::lock_guard<std::mutex> lock(g.m);
        if (g.attached) {
            bound = g.device;
            available = g.caps.available; // stopped after a failure: Evaluate tries again when it is due
        }
    }
    if (bound) {
        const bool removed = device_removed(bound.Get());
        if (bound.Get() == device && !removed) return said(available);
        if (!removed) return said(false, "DLSS is already running on another graphics device of this game."); // another live device owns DLSS
        Shutdown();                                     // nothing can be pending on a removed device
        g_tried_device.Reset();
    }
    if (g_tried_device.Get() == device) return said(false); // already failed on this device
    g_tried_device = device;
    if (auto init = g_init_override.load(std::memory_order_acquire)) return said(init(device, data_path));
    return said(InitOwn(device, data_path));
}

void SetReleaseViewHookForTests(void (*hook)()) { g_release_view_hook.store(hook); }

void SetBackgroundThreadInit(void (*init)()) { g_thread_init.store(init, std::memory_order_release); }
void SetOwnSubmit(OwnSubmitFn submit) { g_own_submit.store(submit, std::memory_order_release); }
void SubmitOwnWork(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists)
{
    const auto submit = g_own_submit.load(std::memory_order_acquire);
    if (!submit || !submit(queue, count, lists)) queue->ExecuteCommandLists(count, lists);
}
void BackgroundThreadInit() { if (auto init = g_thread_init.load(std::memory_order_acquire)) init(); }
bool InlineForTests() { return g_inline_for_tests.load(std::memory_order_relaxed); }
void SetInlineForTests(bool inline_work) { g_inline_for_tests.store(inline_work, std::memory_order_relaxed); }

bool WarmLevels(const EvalDesc& quality, const EvalDesc& performance)
{
#if defined(NA_HAVE_NGX_SDK)
    std::lock_guard<std::mutex> lock(g.m);
    if (g_switch_committing.load(std::memory_order_acquire)) return false;
    if (g.fsr || !g.attached || g.latched || !g.caps.available || !g.device || g.warming || g_inline_for_tests.load(std::memory_order_relaxed)) return false;
    const std::array<Key, 2> keys{key_of(quality), key_of(performance)};
    if (g.warmed_keys == keys) return false; // these exact features were warmed already
    if (na::dlss_order::WarmUp(order_locked(true)) != na::dlss_order::Answer::Make) return false; // it would spoil a real one
    g.warmed_keys = keys;
    g.warming = true;
    g.warm_gen = ++g.prep_gen;
    try {
        std::thread(warm_levels, g.warm_gen, g_runtime_life.load(std::memory_order_acquire), g.api, g.device, keys).detach();
    } catch (...) {
        g.warming = false;
        return false;
    }
    return true;
#else
    (void)quality; (void)performance;
    return false;
#endif
}

// The view of `k` already has a feature that serves it (nothing to make).
bool view_has_locked(const Key& k)
{
    const int vi = find_view_locked(k.view, false);
    if (vi < 0 || g.views[vi].feature < 0) return false;
    const Feature& f = g.features[g.views[vi].feature];
    return f.handle && !f.tainted && !f.recreate && f.ordered_group == k.group && f.out_w == k.ow && f.out_h == k.oh &&
           f.flags == k.flags && f.quality == k.q && f.preset == k.preset && k.w <= f.render_w && k.h <= f.render_h;
}

Prepared PreparedState(const EvalDesc& d)
{
    std::lock_guard<std::mutex> lock(g.m);
    const Key k = key_of(d);
    if (g.prep.state != Prepared::None && g.prep.key == k) return g.prep.state;
    return view_has_locked(k) ? Prepared::Ready : Prepared::None;
}

static void prepare_fsr(Key k, uint64_t gen, ComPtr<ID3D12Device> device)
{
    if (auto init = g_thread_init.load(std::memory_order_acquire)) init();
    void* context = fsr316::CreateUpscale(device.Get(), k.w, k.h, k.ow, k.oh, k.flags);
    std::unique_lock<std::mutex> lock(g.m);
    if (g.fsr && g.prep.gen == gen && g.prep.state == Prepared::Making) {
        const int slot = free_feature_slot_locked();
        if (context && slot >= 0) {
            Feature& f = g.features[slot];
            f.handle = context; f.prepared = true; f.render_w = k.w; f.render_h = k.h;
            f.out_w = k.ow; f.out_h = k.oh; f.quality = k.q; f.flags = k.flags;
            f.preset = k.preset; f.ordered_group = k.group;
            g.prep.slot = slot;
            g.prep.state = Prepared::Ready;
            context = nullptr;
        } else g.prep.state = Prepared::Failed;
    }
    lock.unlock();
    fsr316::DestroyUpscale(context);
    lock.lock();
    --g.creating;
    g_prep_cv.notify_all();
}

// PrepareFeature with g.m held.
static Prepared prepare_locked(const Key& k)
{
    if (g_switch_committing.load(std::memory_order_acquire)) return Prepared::None;
    if (!g.attached || g.latched || !g.caps.available || !g.device) return Prepared::None;
    if (g.prep.state != Prepared::None && g.prep.key == k) return g.prep.state;
    if (g.prep.state == Prepared::Making) return Prepared::Making; // another one is being made: asked again next frame
    if (view_has_locked(k)) return Prepared::Ready; // already the view's feature: nothing to make
    if (g.prep.state == Prepared::Ready && g.prep.slot >= 0) { // made for another request: given up
        g.features[g.prep.slot].prepared = false;
        retire_feature_locked(g.prep.slot);
        ++g.prep_stats.cancelled;
    }
    g.prep = State::Prep{};
    g.prep.gen = ++g.prep_gen;
    g.prep.key = k;
    if (g.fsr) {
        g.prep.state = Prepared::Making;
        ++g.creating;
        try {
            std::thread(prepare_fsr, k, g.prep.gen, g.device).detach();
        } catch (...) {
            --g.creating;
            g.prep.state = Prepared::Failed;
        }
        return g.prep.state;
    }
#if defined(NA_HAVE_NGX_SDK)
    g.prep.state = Prepared::Making;
    try {
        std::thread(make_prepared, k, g.prep.gen, g.device).detach();
    } catch (...) {
        g.prep.state = Prepared::Failed;
    }
    return g.prep.state;
#else
    return Prepared::None;
#endif
}

Prepared PrepareFeature(const EvalDesc& d)
{
    std::lock_guard<std::mutex> lock(g.m);
    return prepare_locked(key_of(d));
}

void ScreenSizeChanged(uint32_t w, uint32_t h)
{
    if (!g_any_attached.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(g.m);
    if (!g.attached || g.latched) return;
    for (int i = 0; i < static_cast<int>(kViews); ++i)
        if (g.views[i].used) forget_view_locked(i);
    collect_locked();
    if (!g.fsr && g.full_known && g.full.ow == w && g.full.oh == h && !na::memory_watch::Crowded()) prepare_locked(g.full);
}

Prepared WaitPrepared(const EvalDesc& d, double* waited_ms)
{
    if (waited_ms) *waited_ms = 0;
    const auto t0 = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> lock(g.m);
    const Key k = key_of(d);
    if (g.prep.state == Prepared::None || !(g.prep.key == k)) return view_has_locked(k) ? Prepared::Ready : Prepared::None;
    // One account of waiting with Evaluate (load_beside): a level whose model takes seconds is shown once it is there, and
    // the frames go on meanwhile (Making: asked again next frame).
    wait_for_load_locked(lock, true, [&] { return g.prep.state != Prepared::Making || !(g.prep.key == k); });
    if (waited_ms) *waited_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return g.prep.key == k ? g.prep.state : Prepared::None;
}

void CancelPrepared()
{
    std::lock_guard<std::mutex> lock(g.m);
    if (g.prep.state == Prepared::Ready && g.prep.slot >= 0) {
        g.features[g.prep.slot].prepared = false;
        retire_feature_locked(g.prep.slot);
        ++g.prep_stats.cancelled;
    }
    if (g.prep.state != Prepared::None) {
        g.prep = State::Prep{};
        g.prep.gen = ++g.prep_gen;
    }
    collect_locked();
}

PrepareStats GetPrepareStats()
{
    std::lock_guard<std::mutex> lock(g.m);
    return g.prep_stats;
}

void ReleaseView(uint64_t view_id)
{
    if (auto hook = g_release_view_hook.load()) hook();
    std::lock_guard<std::mutex> lock(g.m);
    const int vi = find_view_locked(view_id, false);
    if (vi < 0) return;
    forget_view_locked(vi);
    collect_locked();
}

Stats GetStats()
{
    std::lock_guard<std::mutex> lock(g.m);
    Stats s = g.stats;
    s.features_pending = s.features_leaked = 0;
    for (const Feature& f : g.features) {
        if (!f.handle || !f.retired) continue;
        if (f.tainted) ++s.features_leaked; else ++s.features_pending;
    }
    s.views_active = 0;
    for (const View& v : g.views) s.views_active += v.used ? 1u : 0u;
    return s;
}

} // namespace na::dlss
