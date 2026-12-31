#include "core/picture_handover.hpp"
#include "host_dx12/overlay/presenter.hpp"
#include "core/door.hpp"
#include "host_dx12/diag/dred.hpp"

#include <windows.h>
#include <timeapi.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <cmath>
#include <memory>
#include <mutex>
#include <vector>

#include "host_dx12/color/color_space.hpp"
#include "host_dx12/dlss/dlss_backend.hpp"
#include "host_dx12/fg/frame_gen.hpp"
#include "host_dx12/fg/preset_profile.hpp"
#include "host_dx12/fg/hud_paste.hpp"
#include "host_dx12/fg/hud_move.hpp"
#include "host_dx12/fg/steady_pass.hpp"
#include "host_dx12/fsr316/backend.hpp"
#include "host_dx12/nr/nr_pass.hpp"
#include "host_dx12/nr/nr_controls.hpp"
#include "host_dx12/j2/live_dlaa.hpp"
#include "host_dx12/j2/nis_scaler.hpp"
#include "host_dx12/j2/sharpen_pipeline.hpp"
#include "host_dx12/capture/capture_session.hpp"
#include "host_dx12/settings.hpp"
#include "core/live_frame_gen.hpp"
#include "core/referee_belief.hpp"
#include "core/see_through.hpp"
#include "core/stall_watch.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/memory_watch.hpp"
#include "host_dx12/diag/referee_ledger.hpp"
#include "host_dx12/diag/vram_ledger.hpp"

#include <string>

#include <dxgi1_6.h>
#include <thread>
#include "host_dx12/native_present/size_spoof.hpp"
#include "host_dx12/native_present/size_controller.hpp"
#include "host_dx12/native_present/front.hpp"
#include "host_dx12/latency/nvidia_latency.hpp"
#include "host_dx12/latency/fine_wait.hpp"

#pragma comment(lib, "winmm.lib")

using Microsoft::WRL::ComPtr;

namespace na::present {
namespace {

constexpr ULONGLONG kFullKeptMs = 30000; // the smaller window's full-size pictures stay this long after DLAA took over
constexpr uint32_t kSlots = 3;        // real frames in flight through the presenter
constexpr uint32_t kMaxGenerated = 5; // 6x
constexpr uint32_t kPresentsPerSlot = kMaxGenerated + 1;
// Per slot: [0] start, [1] end of the generate list, [2..] each present, then the live path's
// split of the generate list: after the real-frame copy, after the HUD-free copy, after evaluate,
// after the still-area steadying.
constexpr uint32_t kLiveQuery = 2 + kPresentsPerSlot;
constexpr uint32_t kQueriesPerSlot = kLiveQuery + 4;
constexpr uint32_t kJobs = 4;
constexpr uint32_t kChains = 16; // eight proxy/base pairs; GPU objects remain lazy

Originals g_orig;
std::atomic<bool> g_enabled{false};
std::atomic<uint64_t> g_presents_game{0}, g_presents_real{0}, g_generated_shown{0}, g_dropped{0}, g_late{0}, g_vetoed{0}, g_skip_cut{0};
std::atomic<uint64_t> g_generated_dropped{0};
std::atomic<uint64_t> g_superseded{0}; // subset skipped by the latest-frame pacer
std::atomic<uint64_t> g_real_slot_held{0}, g_real_slot_ended{0};
std::atomic<float> g_display_hz_override{0.f}; // A71: tests only (SetDisplayHzForTest)
std::atomic<uint32_t> g_chain_releases{0};    // A71: chains torn down because the game released its last reference
std::atomic<uint32_t> g_orphaned{0};          // A75: teardowns that timed out (chain kept alive by our reference; retried later)
std::atomic<uint32_t> g_orphans_waiting{0};  // chains the game let go of that we still keep; the next chain creation lets them go first
thread_local bool t_present_thread = false;  // this is a chain's present thread
thread_local bool t_teardown_release = false; // A75: our own Release of a chain object is in progress on this thread
std::atomic<float> g_base_fps{0.f}, g_shown_fps{0.f}, g_display_hz{0.f}, g_fg_ms{0.f}, g_fg_avg_ms{0.f};
std::atomic<uint32_t> g_thread_mode{0}, g_proxied{0};
std::atomic<DWORD> g_real_present_caller{0};
std::atomic<DWORD> g_present_thread_id{0};
std::atomic<HANDLE> g_test_worker_entered{nullptr}, g_test_worker_resume{nullptr};
char g_reason[112] = "Presenter is idle.";
std::mutex g_reason_m;
std::mutex g_metrics_m;
na::latency::Samples g_intervals, g_present_calls, g_ready_ages, g_real_ages;
na::latency::Samples g_gpu_first_copy, g_gpu_copy_interval;
std::atomic<uint32_t> g_requested_sync{0}, g_requested_flags{0};
// VARIANT: fg/our-own-screen-sync: overlay/screen_sync.hpp (one state for every hook and this presenter).
// Render-small (SetRenderScale).
std::atomic<float> g_render_scale{1.f};
std::atomic<UpscaleFn> g_upscale{nullptr};
// [present] present_dlaa=1: at full size (DLAA) the presenter still takes the game's frame and
// J2 runs DLAA at Present, exactly like the render-small path but with render == output. For
// comparing Present-time DLAA with in-frame DLAA on the same game.
std::atomic<bool> g_present_dlaa{false};
std::atomic<void*> g_upscale_user{nullptr};
std::atomic<uint64_t> g_upscaled{0}, g_upscale_failed{0}, g_stretch_menu{0}, g_miss_repeated{0};
// A miss repeats a frame: at most this many render-small frames in a row without DLSS show the last picture again;
// a longer run is no miss any more (a game not following its told size) and is shown stretched while it is judged.
constexpr uint32_t kMissRepeats = 3;
std::atomic<uint32_t> g_scaled_w{0}, g_scaled_h{0}, g_native_w{0}, g_native_h{0};
// Route B live Frame Generation (SetLiveFrameGeneration).
std::atomic<bool> g_live{false};
std::atomic<HudFreeFn> g_hudfree_fn{nullptr};
std::atomic<PictureOverFn> g_picture_over_fn{nullptr};
std::atomic<HudCoverFn> g_hudcover_fn{nullptr};
std::atomic<uint64_t> g_skip_held{0};        // pictures made and held back until the Referee lets them on screen again
std::atomic<uint64_t> g_upscale_hudfree_seen{0}; // smaller window: upscales that kept the interface out of the picture
std::atomic<uint64_t> g_skip_hud_search{0};  // frames whose generated pictures were held back while the copy point was searched for
std::atomic<uint64_t> g_live_inline{0}, g_live_worker{0}, g_skip_hudfree{0}, g_skip_menu{0}, g_skip_preparing{0};
struct Timing { std::atomic<float> last{0.f}, avg{0.f};
    void add(float ms) { last.store(ms); const float a = avg.load(); avg.store(a > 0.f ? a * 0.95f + ms * 0.05f : ms); } };
Timing g_t_off, g_t_copy, g_t_hudcopy, g_t_eval, g_t_paste, g_t_steady;
// Still-area steadying: compiled by the preparation thread with the paste; refused with a reason.
na::fg::SteadyPass g_steady;
std::atomic<bool> g_steady_ready{false};
na::fg::HudMove g_move; // hudpaste/moves-with-scene; used on the game's thread after the preparation thread made it
std::atomic<bool> g_move_ready{false};
char g_move_refused[160] = "";
char g_steady_refused[112] = "";
std::atomic<uint64_t> g_steady_frames{0}, g_steady_off{0}, g_steady_changed{0}, g_steady_counted{0};
std::atomic<uint64_t> g_drop_gap{0}, g_drop_reset{0}, g_drop_motion{0}, g_drop_relearn{0}, g_drop_resize{0}, g_drop_refused{0};
std::atomic<uint64_t> g_hud_epoch{0};
std::atomic<bool> g_hud_gameplay{false};
std::atomic<uint64_t> g_skip_display{0};
std::atomic<float> g_display_reported{0.f};
char g_display_dynamic[64] = "";
// Presented-picture capture (F8, x2 on).
std::atomic<uint32_t> g_cap_request{0};
char g_cap_text[220] = "";
std::atomic<uint64_t> g_vram_budget_mb{0}, g_vram_usage_mb{0}, g_extra_mb{0};
constexpr ULONGLONG kLiveReleaseAfterMs = 3000; // x2 Off this long: its textures and feature are given back
std::atomic<uint32_t> g_inline_owner{1}, g_live_ready{0}, g_live_preparing{0};
std::mutex g_live_text_m;
char g_prepare_text[112] = "";
char g_hudfree_text[112] = "";
void set_live_text(char* dst, const char* text, size_t n = 112) { std::lock_guard<std::mutex> lock(g_live_text_m); strncpy_s(dst, n, text ? text : "", _TRUNCATE); }
// x2 chosen since / last generated picture recorded (GetTickCount64): "on but waiting" after a second.
std::atomic<uint64_t> g_fg_on_since{0}, g_last_generated_tick{0};
// Frame Generation failed (core/live_frame_gen.hpp FailureCode): it is switched Off and cannot be chosen until
// watch_failure finds that it can run. While the interface is what was missing, the search for it goes on with Frame Generation Off.
std::atomic<uint32_t> g_fail{na::fglive::kFailNone};
std::atomic<uint64_t> g_fail_at{0}, g_fail_pictures{0}, g_fail_upscales{0};
std::atomic<uint64_t> g_sign_until{0}; // 0: no sign; 1: due when the menu next draws; else the tick it goes away
void fail_frame_generation(uint32_t code, const char* why)
{
    const auto hud = na::j2::GetLiveHudStatsAnyApi();
    na::eventlog::Emit("fg_live", "FAILED code=FG-%02u: %s | interface: learned=%u attempts=%llu %s", code, why && *why ? why : "no reason given",
                       hud.learned, static_cast<unsigned long long>(hud.learn_attempts), hud.verdict);
    g_fail_pictures.store(hud.submitted, std::memory_order_relaxed);
    g_fail_upscales.store(g_upscale_hudfree_seen.load(std::memory_order_relaxed), std::memory_order_relaxed);
    g_fail_at.store(GetTickCount64(), std::memory_order_relaxed);
    g_sign_until.store(1, std::memory_order_relaxed);
    g_fail.store(code, std::memory_order_release);
    // Off, but not the player's choice: what is saved for this game stays what they chose (Settings::fg_kept).
    na::settings::Settings& st = na::settings::Get();
    if (st.fg_enabled.load()) st.fg_kept.store(st.fg_multiplier.load() - 1, std::memory_order_relaxed);
    st.fg_enabled.store(0);
}
// Every live link logs its first success and its first failure, once each.
void live_first(const char* link, bool ok, const char* detail)
{
    static std::mutex m;
    static std::vector<std::string> seen;
    const std::string key = std::string(ok ? "+" : "-") + link;
    {
        std::lock_guard<std::mutex> lock(m);
        for (const auto& s : seen) if (s == key) return;
        if (seen.size() < 64) seen.push_back(key);
    }
    na::eventlog::Emit("fg_live", "FIRST %s %s%s%s", ok ? "SUCCESS" : "FAILURE", link, detail && *detail ? ": " : "", detail ? detail : "");
}

void set_reason(const char* t)
{
    std::lock_guard<std::mutex> lock(g_reason_m);
    strncpy_s(g_reason, t, _TRUNCATE);
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
    D3D12_RESOURCE_BARRIER br{};
    br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    br.Transition.pResource = r;
    br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    br.Transition.StateBefore = a;
    br.Transition.StateAfter = b;
    return br;
}

struct Slot {
    // An old GPU fence can be complete while a NEW job still owns this slot.
    // Ownership lasts from admission until the worker publishes its final fence.
    std::atomic<bool> owned{false};
    ComPtr<ID3D12CommandAllocator> alloc_gen;
    ComPtr<ID3D12CommandAllocator> alloc_present[kPresentsPerSlot];
    ComPtr<ID3D12Resource> real_copy;              // NPSR at rest
    ComPtr<ID3D12Resource> interp[kMaxGenerated];  // UAV at rest
    ComPtr<ID3D12Resource> veto;                   // A62: 16-byte UAV buffer the runtime writes (disable interpolation)
    ComPtr<ID3D12Resource> veto_readback;          // A62: its readback copy, read by the present thread
    ComPtr<ID3D12Resource> hud_proof;              // native separation for this slot, 8 bytes, COMMON between lists
    bool has_hud_proof = false;
    ComPtr<ID3D12Resource> cut_word;               // fg::CutWord, held until this slot's list has run
    std::atomic<UINT64> free_fence{0};             // slot reusable once the fence passed this (thread writes, hook reads)
    std::atomic<UINT64> gen_fence{0};              // generate list done (timestamps and veto readable)
    uint32_t copied_mask = 0; // worker writes; read only after ownership and free fence retire
    // Live Frame Generation: this frame's HUD-free picture (NPSR at rest), what the generate list
    // measured (the split timestamps are valid), and whether the Off path's copy was timed.
    ComPtr<ID3D12Resource> hudfree;
    bool live_split = false, hudfree_used = false;
    bool off_timed = false;
    // Still-area steadying ran on this slot's generated picture (its counter page is read once the
    // generate fence passed).
    bool steady_ran = false;
    uint32_t steady_page = 0, steady_pixels = 0;
};

// Presented-picture capture (F8): readback buffers for each captured present, filled on the
// presentation queue right after the copy into the back buffer; written to disk by its own thread
// once its fence passed.
struct CaptureShot {
    ComPtr<ID3D12Resource> buffer;   // READBACK, footprint of the presented texture
    const char* kind = "";           // previous-real / generated / next-real
    uint64_t frame_id = 0;
    HRESULT hr = S_OK;
    bool presented = false, copied = false;
    UINT sync = 0, flags = 0;
    LONGLONG qpc = 0;
};
struct Capture {
    std::atomic<uint32_t> state{0};  // 0 idle, 1 buffers being made, 2 ready (waits for a job with x2), 3 running
    uint32_t triples = 0, jobs_seen = 0, used = 0;
    std::vector<CaptureShot> shots;
    ComPtr<ID3D12Fence> fence;
    UINT64 fence_value = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT w = 0, h = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    std::thread maker;
    std::atomic<bool> made{false}, failed{false};
};

struct Job {
    na::latency::Submission reflex;
    uint32_t slot = 0;
    uint32_t count = 0;
    bool read_runtime_veto = false;
    bool check_hud = false, check_previous_hud = false;
    bool check_cut = false; // our own measurement may have found a scene cut on this picture (fg::CutWord)
    bool fixed = false;
    float work_ms = 0, slot_wait_ms = 0, gpu_reuse_ms = 0;
    uint64_t referee_resume = 0;
    uint64_t referee_generation = 0;
    LONGLONG activation = 0;
    UINT sync = 0;
    UINT flags = 0;
    LONGLONG arrival = 0;
    LONGLONG submitted = 0; // when the card had been given all of this group's work
    float frame_ms = 0;
    uint64_t frame_id = 0;
    ID3D12CommandQueue* queue = nullptr; // the chain holds a reference
    na::referee::gpu::Presentation picture;
    PictureResultFn picture_result = nullptr;
};

// The enlarging pass while a thread of its own makes it. The last owner frees it.
struct EarlyEnlarger {
    std::atomic<int> state{0}; // 0 being made, 1 ready, -1 failed
    na::j2::NisScaler pass;    // the thread's own until state says otherwise
    ~EarlyEnlarger() { pass.Reset(); }
};
struct Chain {
    std::mutex referee_mutex;
    bool referee_held_generated = false;
    uint64_t referee_resume = 0;
    uint64_t referee_generation = 1;
    uint32_t activation_count = 0;
    std::atomic<LONGLONG> activation{0}; // first eligible Present through first accepted intermediate
    std::mutex m;                       // hook-side state
    IDXGISwapChain* sc = nullptr;
    ComPtr<IDXGISwapChain3> sc3;
    DXGI_SWAP_CHAIN_DESC desc{};
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;   // the game's direct queue (from Present)
    ComPtr<ID3D12CommandQueue> presentation_queue;
    ComPtr<ID3D12Fence> presentation_fence;
    UINT64 presentation_next=1;
    std::atomic<UINT64> presentation_last{0};
    // Only the display thread reads or writes the interval counters.
    struct OutputWindow {
        LONGLONG since = 0;
        unsigned multiplier = 0;
        uint64_t groups = 0, generated = 0, accepted = 0, reals = 0;
        uint64_t replaced = 0, busy = 0, late = 0, independent = 0;
        double wait_ms = 0, gpu_ms = 0, work_ms = 0, submit_ms = 0, room_ms = 0, overslept_ms = 0;
    } stats;
    bool queues_bound=false;
    std::vector<ComPtr<ID3D12Resource>> proxies;
    std::vector<UINT64> proxy_reads; // display-queue fence for each proxy read on the direct-present path
    std::mutex buffers_m; // never held across callbacks or while acquiring m
    std::vector<ComPtr<ID3D12Resource>> resize_proxies;
    UINT resize_index=0;
    bool resize_scaled=false; UINT resize_pw=0, resize_ph=0; // the saved proxies' size (a failed resize restores them)
    std::atomic<UINT> virtual_index{0},proxy_count{0};
    ComPtr<ID3D12GraphicsCommandList> list_gen, list_present;
    Slot slots[kSlots];
    ComPtr<ID3D12Fence> fence;
    UINT64 fence_next = 1;
    std::mutex signal_mutex;
    std::atomic<UINT64> last_signal{0};
    HANDLE fence_event = nullptr;
    ComPtr<ID3D12QueryHeap> queries;
    ComPtr<ID3D12Resource> query_readback;   // written by the game's queue
    ComPtr<ID3D12Resource> shown_readback;   // written by the presentation queue: one writer each, or one resource is in use on two queues at once
    bool ready = false;
    bool worker_owner = false; // once FG starts, real presentation stays on this worker (live: until it is off and drained)
    // Live Frame Generation: textures prepared off the game's thread; Off-path copy timing.
    std::atomic<bool> live_ready{false};
    std::atomic<bool> live_failed{false};     // the preparation thread ended without making the textures (set as its last act)
    std::thread live_prep;
    na::fglive::FailureWatch failure;         // Frame Generation is on and makes nothing: when to say it failed
    uint64_t seen_offered = 0, seen_shown = 0, seen_waits = 0, made_before = 0, fail_check_at = 0; // made_before: pictures made when the wait began
    uint32_t unavailable = 0;                 // checks in a row, five seconds apart, that said it cannot run here
    ULONGLONG live_retry_after = 0;           // a refused preparation (memory budget) is asked again after this tick
    uint32_t live_interps = 0;                // generated pictures per frame the live textures hold (x2: 1, x3: 2)
    ULONGLONG live_off_since = 0;
    ULONGLONG full_kept_since = 0;            // DLAA took over from the smaller window at this tick and its full-size pictures are still here (0: not)
    UINT64 live_last_render = 0, live_last_display = 0;
    ULONGLONG regrow_since = 0;               // another count or model was chosen at this tick and the release is still waiting (0: not)
    bool regrow_said = false;                 // the log already said what that release waits for
    ComPtr<ID3D12QueryHeap> off_queries;      // 2 per slot: before / after the Off path's copy (presentation queue)
    ComPtr<ID3D12Resource> off_readback;
    HANDLE queried_latency_handle = nullptr; // diagnostics: query only, never wait/signal
    bool uav_ok = false;
    bool scaled = false;  // render-small: proxies are pw x ph, the real chain desc size
    bool shown_full = false;     // a full-size picture is on screen from this chain (a miss can repeat it)
    uint32_t miss_repeats = 0;   // render-small frames in a row without DLSS that repeated the last picture
    na::j2::NisScaler spatial_fallback;       // of no size: kept from one level to the next
    std::shared_ptr<EarlyEnlarger> enlarger;  // the same, while a thread makes it (make_enlarger_early)
    bool enlarger_asked = false, enlarger_refused = false; // refused: made anew after the next change of size
    na::j2::sharpen::Picture stretched_sharpening;
    UINT pw = 0, ph = 0;  // proxy size (== desc size when not scaled)
    uint64_t frame_id = 0;
    LARGE_INTEGER last_arrival{}, last_shown{}, qpc{};
    float frame_ms = 0.f, shown_ms = 0.f;
    na::fglive::RealSlot real_slot;     // where the real picture of a frame is shown (present thread only)
    float avail_ms = 0.f;               // A73: smoothed time from the game's present to its pictures being ready (present thread only)
    float render_ms = 0.f;              // A74 review: the game's own interval EXCLUDING time it spent blocked inside our Present (Frame Generation's base rate)
    float last_blocked_ms = 0.f;        // time the previous Present spent waiting on our slot ring / job queue
    std::atomic<bool> orphaned{false};  // A75: the game let go but our teardown timed out; retried from later presents / Shutdown
    ULONGLONG orphan_retry_at = 0;      // the next tick such a retry may run (the retry runs on a game's Present)
    uint32_t hitch_skips = 0;
    na::fglive::DisplayCeiling display_ceiling;
    std::atomic<float> display_hz{0.f};    // the screen's highest refresh (learn_display; the present thread reads it too)
    float min_luminance = 0.f, max_luminance = 1000.f;
    std::atomic<float> display_reported_hz{0.f}, display_max_hz{0.f};
    HMONITOR monitor = nullptr;            // the screen those were read from
    ULONGLONG display_look_at = 0;
    // What the screen actually received while Frame Generation ran (watch_screen): the chain's own
    // statistics, read every few seconds on the present thread.
    struct ScreenWatch { LONGLONG at = 0; UINT presents = 0, refreshes = 0, shown_at = 0; LONGLONG sync_qpc = 0; uint64_t generated = 0; bool said_layout = false; } screen;
    // Still-area steadying: the frame whose HUD-free picture the previous slot holds (UINT64_MAX none),
    // the HUD epoch it was made in, and a resize since (the slot textures were made again).
    fg::HudPaste paste; // descriptor pages and coverage readback belong to this chain
    uint64_t coverage_fence = 0, coverage_epoch = 0;
    // Whether the measurement on its way still counts. It speaks for the copy point (the epoch), not for one texture: a
    // game that records pictures ahead has a picture without the interface for each, and they take turns.
    bool coverage_valid = false;
    uint32_t coverage_encoding = 0;
    uint64_t steady_prev_id = UINT64_MAX, steady_prev_epoch = 0;
    bool steady_resized = false;
    Capture cap;
    std::atomic<UINT> game_latency{0};  // A63: what the game asked for (0 = never asked)
    UINT latency_applied = 0;           // what the real chain currently has from us
    std::atomic<UINT> latency_untouched{0}; // the chain's own value, where the game waits on its queue and never set one
    std::atomic<HRESULT> last_hr{S_OK};
    // Present thread.
    std::mutex jm;
    std::condition_variable jcv;
    Job jobs[kJobs];
    uint32_t job_w = 0, job_r = 0;
    uint32_t backlog = 0;               // enqueued and not yet fully presented
    bool stop = false;
    HANDLE thread = nullptr;
};
Chain g_chains[kChains];
std::atomic<ID3D12CommandQueue*> g_private_queues[kChains]{};
std::mutex g_chains_m;

void hold_generated(Chain& chain)
{
    std::lock_guard lock(chain.referee_mutex);
    // Revoke even candidates waiting for their GPU result. They have no trial yet.
    ++chain.referee_generation;
    if (chain.referee_held_generated && !chain.referee_resume) return;
    chain.referee_resume = 0;
    chain.referee_held_generated = true;
    na::referee_ledger::JudgeShared(na::referee::Control::FrameGen, 0, false, false);
}

// Only the presentation worker can know that a usable picture survived generation,
// the HUD paste and the driver's veto. Do not count any of those waits as failed trials.
bool admit_generated(Chain& chain, Job& job)
{
    using na::referee::Control;
    if (!job.count) return false;
    std::lock_guard lock(chain.referee_mutex);
    if (!job.referee_generation || job.referee_generation != chain.referee_generation) return false;
    if (!chain.referee_held_generated) return true;
    if (chain.referee_resume && na::referee_ledger::Expired(Control::FrameGen, na::referee::kLaneShared)) {
        chain.referee_resume = 0;
        na::referee_ledger::JudgeShared(Control::FrameGen, 0, false, false);
    }
    if (chain.referee_resume ||
        !na::referee_ledger::BeginChange(Control::FrameGen, na::referee::kLaneShared, 0,
            "the interface and a generated picture are ready; try presenting it")) return false;
    chain.referee_resume = na::referee_ledger::Decision(Control::FrameGen, na::referee::kLaneShared);
    job.referee_resume = chain.referee_resume;
    return job.referee_resume != 0;
}

bool may_show_generated(Chain& chain, const Job& job)
{
    std::lock_guard lock(chain.referee_mutex);
    const uint64_t decision = chain.referee_held_generated && chain.referee_resume &&
        na::referee_ledger::Expired(na::referee::Control::FrameGen, na::referee::kLaneShared) ? 0 : chain.referee_resume;
    return na::fglive::MayPresentGenerated(job.referee_generation, chain.referee_generation,
                                         chain.referee_held_generated, job.referee_resume, decision);
}

bool finish_generated_resume(Chain& chain, uint64_t decision, bool shown)
{
    if (!decision) return false;
    using na::referee::Control;
    std::lock_guard lock(chain.referee_mutex);
    if (chain.referee_resume != decision) return false;
    chain.referee_resume = 0;
    chain.referee_held_generated = !shown;
    na::referee_ledger::JudgeShared(Control::FrameGen, shown ? 1u : 0u, false, false);
    na::eventlog::Emit("referee_change", "control=frame_gen lane=shared decision=%llu why=\"%s\"",
        static_cast<unsigned long long>(decision), shown ? "a generated picture was accepted by the presenter" :
                                                           "the attempt to resume did not present a generated picture");
    return shown;
}

float refresh_hz_for(HWND hwnd, float* max_hz = nullptr)
{
    if (max_hz) *max_hz = 0.f;
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi)) return 0.f;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) return 0.f;
    if (max_hz) { // the highest refresh the display offers at its current size: x2's ceiling
        DWORD best = dm.dmDisplayFrequency;
        DEVMODEW m{};
        m.dmSize = sizeof(m);
        for (DWORD i = 0; EnumDisplaySettingsW(mi.szDevice, i, &m); ++i)
            if (m.dmPelsWidth == dm.dmPelsWidth && m.dmPelsHeight == dm.dmPelsHeight && m.dmDisplayFrequency > best && m.dmDisplayFrequency < 1000)
                best = m.dmDisplayFrequency;
        *max_hz = static_cast<float>(best);
    }
    return static_cast<float>(dm.dmDisplayFrequency);
}

// The screen the window is on. The ceiling is the display's maximum refresh, never the reported desktop mode. Windows does
// not tell a program whether its dynamic refresh is on, so that is logged as not readable.
struct DisplayFacts {
    HMONITOR monitor = nullptr;
    float min_luminance = 0.f, max_luminance = 1000.f, reported = 0.f, most = 0.f;
};
void take_luminance(DisplayFacts& f, IDXGIOutput* output)
{
    ComPtr<IDXGIOutput6> hdr_output;
    DXGI_OUTPUT_DESC1 display{};
    if (output && SUCCEEDED(output->QueryInterface(IID_PPV_ARGS(&hdr_output))) &&
        SUCCEEDED(hdr_output->GetDesc1(&display)) && std::isfinite(display.MaxLuminance) &&
        display.MinLuminance >= 0.f && display.MaxLuminance > display.MinLuminance) {
        f.min_luminance = display.MinLuminance;
        f.max_luminance = display.MaxLuminance;
    }
}
void use_display(Chain& c, const DisplayFacts& f)
{
    c.monitor = f.monitor;
    c.min_luminance = f.min_luminance;
    c.max_luminance = f.max_luminance;
    c.display_reported_hz = f.reported;
    c.display_max_hz = f.most;
    c.display_hz = f.most > 0.f ? f.most : f.reported;
    g_display_hz.store(c.display_hz);
    g_display_reported.store(f.reported);
    set_live_text(g_display_dynamic, "not readable (Windows does not report it to programs)", sizeof g_display_dynamic);
    na::eventlog::Emit("display", "refresh reported %.0f Hz, maximum %.0f Hz (x2's ceiling), dynamic refresh: not readable; brightness %.3f to %.0f nits",
                       f.reported, f.most, f.min_luminance, f.max_luminance);
}
void learn_display(Chain& c)
{
    DisplayFacts f;
    ComPtr<IDXGIOutput> output;
    f.monitor = MonitorFromWindow(c.desc.OutputWindow, MONITOR_DEFAULTTOPRIMARY);
    if (c.sc && SUCCEEDED(c.sc->GetContainingOutput(&output))) take_luminance(f, output.Get());
    f.reported = refresh_hz_for(c.desc.OutputWindow, &f.most);
    use_display(c, f);
}

// The same, read on a thread of its own: Windows lists every mode of the screen one by one, and at a change of level the
// game stood still for it although the screen was the same one. The next Present takes the answer (follow_display).
struct DisplayReader {
    std::mutex m;
    HWND window = nullptr; // whose screen is being read, or has been (ready)
    bool busy = false, ready = false;
    DisplayFacts facts;

    void Ask(HWND w)
    {
        std::lock_guard<std::mutex> lock(m);
        if (busy) return; // asked again a second later
        busy = true; ready = false; window = w;
        try {
            std::thread([this, w] { Read(w); }).detach();
        } catch (...) {
            busy = false;
        }
    }
    void Read(HWND w)
    {
        DisplayFacts f;
        f.monitor = MonitorFromWindow(w, MONITOR_DEFAULTTOPRIMARY);
        ComPtr<IDXGIFactory1> factory; // our own: the game's window and its swap chain are not touched from here
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            ComPtr<IDXGIAdapter1> adapter;
            for (UINT a = 0; factory->EnumAdapters1(a, adapter.ReleaseAndGetAddressOf()) == S_OK; ++a) {
                ComPtr<IDXGIOutput> output;
                for (UINT o = 0; adapter->EnumOutputs(o, output.ReleaseAndGetAddressOf()) == S_OK; ++o) {
                    DXGI_OUTPUT_DESC d{};
                    if (SUCCEEDED(output->GetDesc(&d)) && d.Monitor == f.monitor) take_luminance(f, output.Get());
                }
            }
        }
        f.reported = refresh_hz_for(w, &f.most);
        std::lock_guard<std::mutex> lock(m);
        facts = f; busy = false; ready = true;
    }
    bool Take(HWND w, DisplayFacts& out)
    {
        std::lock_guard<std::mutex> lock(m);
        if (!ready || window != w) return false;
        ready = false;
        out = facts;
        return true;
    }
};
DisplayReader& display_reader() { static DisplayReader* const r = new DisplayReader; return *r; } // never destroyed: its thread may still run

// A window dragged or sent to another screen keeps its size and its chain, so nothing else says so. Looked at about once a
// second, on the game's own Present.
void follow_display(Chain& c)
{
    if (DisplayFacts f; display_reader().Take(c.desc.OutputWindow, f)) use_display(c, f);
    const ULONGLONG now = GetTickCount64();
    if (now < c.display_look_at) return;
    c.display_look_at = now + 1000;
    if (MonitorFromWindow(c.desc.OutputWindow, MONITOR_DEFAULTTOPRIMARY) != c.monitor) display_reader().Ask(c.desc.OutputWindow);
}

Chain* find_chain(IDXGISwapChain* sc)
{
    for (Chain& c : g_chains)
        if (c.sc == sc) return &c;
    return nullptr;
}

bool create_texture_on(ID3D12Device* device, UINT w, UINT h, DXGI_FORMAT fmt, bool uav, bool rt, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    if (uav) d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (rt) d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    out.Reset();
    return SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&out)));
}
bool create_texture(Chain& c, UINT w, UINT h, DXGI_FORMAT fmt, bool uav, bool rt, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out)
{
    return create_texture_on(c.device.Get(), w, h, fmt, uav, rt, state, out);
}

// The pictures the game draws into at the size it has just been asked for, made on a thread of their own while it still
// draws the size before. The game's rebuild then finds them ready, or waits for the rest of the work instead of all of it.
// Nobody comes for them (the game kept its size, or took another one): they go after a few seconds.
struct NextProxies {
    struct Set {
        ComPtr<ID3D12Device> device;
        UINT w = 0, h = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        bool uav = false, done = false, over = false; // over: taken, or another size was asked for
        std::vector<ComPtr<ID3D12Resource>> pictures;
        bool Is(ID3D12Device* d, UINT aw, UINT ah, DXGI_FORMAT f, bool u) const { return device.Get() == d && w == aw && h == ah && format == f && uav == u; }
    };
    static constexpr auto kKept = std::chrono::seconds(6); // longer than a game is given to follow (ctl::kTimeoutMs)
    std::mutex m;
    std::condition_variable cv;
    std::shared_ptr<Set> set;

    void Make(ID3D12Device* device, UINT w, UINT h, DXGI_FORMAT format, bool uav, UINT count)
    {
        {
            std::lock_guard<std::mutex> lock(m);
            if (set && !set->over && set->Is(device, w, h, format, uav) && set->pictures.size() == count) return;
            if (set) set->over = true;
            set = std::make_shared<Set>();
            set->device = device; set->w = w; set->h = h; set->format = format; set->uav = uav;
            set->pictures.resize(count);
            std::thread([this, s = set] { Work(s); }).detach();
        }
        cv.notify_all();
    }
    void Work(const std::shared_ptr<Set>& s)
    {
        // Not marked as work of our own: the game draws into these, so they are observed like any picture of its own.
        const ULONGLONG began = GetTickCount64();
        std::vector<ComPtr<ID3D12Resource>> made(s->pictures.size()); // the count never changes once the thread runs
        bool ok = true;
        for (auto& p : made) ok = ok && create_texture_on(s->device.Get(), s->w, s->h, s->format, s->uav, true, D3D12_RESOURCE_STATE_PRESENT, p);
        std::unique_lock<std::mutex> lock(m);
        if (ok && !s->over) s->pictures = std::move(made);
        else s->over = true;
        s->done = true;
        const bool kept = !s->over;
        cv.notify_all();
        if (kept) {
            lock.unlock();
            na::eventlog::Emit("fg_buffers", "next pictures ready: %u of %ux%u in %llu ms, on a thread of their own", static_cast<unsigned>(s->pictures.size()), s->w, s->h,
                               static_cast<unsigned long long>(GetTickCount64() - began));
            lock.lock();
            cv.wait_for(lock, kKept, [&] { return s->over; });
        }
        const bool unused = !s->over;
        s->over = true;
        auto rest = std::move(s->pictures); // empty when they were taken
        if (set == s) set.reset();
        lock.unlock();
        if (unused) na::eventlog::Emit("fg_buffers", "next pictures of %ux%u let go: the game did not come for them", s->w, s->h);
    }
    // The ready pictures, or none: the caller makes its own.
    std::vector<ComPtr<ID3D12Resource>> Take(ID3D12Device* device, UINT w, UINT h, DXGI_FORMAT format, bool uav, UINT count)
    {
        std::vector<ComPtr<ID3D12Resource>> out;
        {
            std::unique_lock<std::mutex> lock(m);
            const auto s = set;
            if (!s || s->over || !s->Is(device, w, h, format, uav) || s->pictures.size() != count) return out;
            cv.wait(lock, [&] { return s->done || s->over; }); // the same work is under way: never longer than making them here
            if (s->over) return out;
            out = std::move(s->pictures);
            s->pictures.clear();
            s->over = true;
        }
        cv.notify_all();
        return out;
    }
};
// Never destroyed: its thread may still run when the program ends.
NextProxies& next_proxies() { static NextProxies* const n = new NextProxies; return *n; }

// The picture already there, when it is the one that would be made. The caller knows that the card is done with it.
bool keep_or_create(Chain& c, UINT w, UINT h, DXGI_FORMAT fmt, bool uav, bool rt, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out)
{
    if (out) {
        const D3D12_RESOURCE_DESC d = out->GetDesc();
        const D3D12_RESOURCE_FLAGS flags = (uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE) |
                                           (rt ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE);
        if (d.Width == w && d.Height == h && d.Format == fmt && d.Flags == flags) return true;
    }
    return create_texture(c, w, h, fmt, uav, rt, state, out);
}

// The full-size pictures of the smaller window go (the card is done with them).
void drop_full_size_locked(Chain& c, const char* why)
{
    c.full_kept_since = 0;
    for (Slot& s : c.slots) s.real_copy.Reset();
    na::vram::Set("full_size_pictures", 0, why);
}

bool uav_supported(Chain& c, DXGI_FORMAT fmt)
{
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{};
    fs.Format = fmt;
    if (FAILED(c.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs)))) return false;
    return (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;
}

// The pass that enlarges a picture while DLSS has none is made in the first seconds, not when a level first needs it: on a
// player's first start its program took 1.4 s to compile, and until then no new picture could be shown; its pipelines then
// held the game for another 0.13 s. If it cannot be made here, it is made when first needed, as before.
void make_enlarger_early(Chain& c)
{
    if (c.enlarger_asked || !c.device) return;
    c.enlarger_asked = true;
    try {
        auto early = std::make_shared<EarlyEnlarger>();
        std::thread([early, device = c.device] {
            na::dlss::BackgroundThreadInit(); // our own D3D12 work, never the game's
            const bool ok = early->pass.MakeReady(device.Get());
            early->state.store(ok ? 1 : -1, std::memory_order_release);
        }).detach();
        c.enlarger = std::move(early);
    } catch (...) {} // no thread, no memory: made when first needed
}

// False while it is still being made: this picture cannot be enlarged yet.
bool take_enlarger(Chain& c)
{
    if (!c.enlarger) return true;
    const int state = c.enlarger->state.load(std::memory_order_acquire);
    if (!state) return false;
    if (state > 0) {
        c.spatial_fallback.Reset();
        std::swap(c.spatial_fallback, c.enlarger->pass);
    }
    c.enlarger.reset();
    return true;
}

// Proxies: created at the game's first GetBuffer (or after a resize).
bool ensure_proxies_locked(Chain& c)
{
    std::unique_lock<std::mutex> buffers_lock(c.buffers_m, std::defer_lock);
    if (!buffers_lock.try_lock()) {
        const na::stall::Step held("presenter: waiting for a change of size on another thread");
        buffers_lock.lock();
    }
    if (!c.proxies.empty()) return true;
    const na::stall::Step making("presenter: making the pictures the game draws into");
    if (FAILED(c.sc->GetDesc(&c.desc))) return false;
    if (!c.device && FAILED(c.sc->GetDevice(IID_PPV_ARGS(&c.device)))) return false;
    UINT n = c.desc.BufferCount ? c.desc.BufferCount : 2;
    c.uav_ok = uav_supported(c, c.desc.BufferDesc.Format);
    {
        const UINT W = c.desc.BufferDesc.Width, H = c.desc.BufferDesc.Height;
        // Render-small: the proxies are the size the game is TOLD (size_spoof's advertisement:
        // the delivered request while one is pending, else the committed size), never a size
        // derived from the applied mode, so a game that has not rebuilt keeps buffers that fit
        // what it draws. Native boot advertises native.
        UINT aw = W, ah = H;
        if (g_upscale.load(std::memory_order_acquire)) {
            na::native_present::Size adv = na::native_present::LevelSize();
            if (const auto late = na::native_present::ctl::LateAnswer(); !adv.w && late.w) adv = {late.w, late.h};
            if (adv.w && adv.h && adv.w <= W && adv.h <= H) { aw = adv.w; ah = adv.h; }
        }
        const bool reduced = aw < W || ah < H;
        const bool full = !reduced && g_present_dlaa.load(std::memory_order_acquire); // DLAA at Present
        c.scaled = (reduced || full) && c.uav_ok && g_upscale.load(std::memory_order_acquire) && W >= 64 && H >= 64;
        c.pw = c.scaled && reduced ? aw : W;
        c.ph = c.scaled && reduced ? ah : H;
        g_scaled_w.store(c.scaled ? c.pw : 0); g_scaled_h.store(c.scaled ? c.ph : 0);
        g_native_w.store(W); g_native_h.store(H);
        if (reduced && !c.scaled)
            set_reason(!c.uav_ok ? "Render-small is off for this picture format (no shader writes): full size."
                                 : "Render-small is off: no upscaler is attached.");
    }
    c.proxies = next_proxies().Take(c.device.Get(), c.pw, c.ph, c.desc.BufferDesc.Format, c.uav_ok, n);
    c.proxies.resize(n);
    c.proxy_reads.assign(n,0);
    for (UINT i = 0; i < n; ++i) {
        if (!c.proxies[i] && !create_texture(c, c.pw, c.ph, c.desc.BufferDesc.Format, c.uav_ok, true,
                            D3D12_RESOURCE_STATE_PRESENT, c.proxies[i])) {
            c.proxy_count.store(0,std::memory_order_release);
            c.proxies.clear();
            return false;
        }
        wchar_t name[48];
        swprintf_s(name, L"NeuralAlias proxy back buffer %u", i);
        c.proxies[i]->SetName(name);
    }
    c.virtual_index = 0;
    if (g_upscale.load(std::memory_order_acquire)) { // render-small: what the game is told follows the proxies it got
        make_enlarger_early(c);
        namespace np = na::native_present;
        const np::Size out{c.desc.BufferDesc.Width, c.desc.BufferDesc.Height}, act{c.pw, c.ph};
        const np::SizeState st = np::GetSizeState();
        // A delivered live request completes only when the controller has seen the scene follow
        // (overlay small_follow_mode); here the controller only learns the real allocation.
        // A REAL window resize (the user or the OS changed the window) is the new output itself: it
        // completes here, at the allocation, as before the controller existed.
        const bool ours = st.enabled && st.hwnd == c.desc.OutputWindow && st.request && st.request_delivered;
        if (ours && st.request_window) {
            if (!np::CompleteResize(st.request, true, act)) np::CommitBuffers(c.desc.OutputWindow, out, act);
        } else if (!ours) np::CommitBuffers(c.desc.OutputWindow, out, act);
        np::ctl::Allocated({act.w, act.h}, np::front::Now());
    }
    // The same screen as before: read again beside the game (its refresh rate or brightness may have changed with the size).
    if (c.monitor && MonitorFromWindow(c.desc.OutputWindow, MONITOR_DEFAULTTOPRIMARY) == c.monitor) display_reader().Ask(c.desc.OutputWindow);
    else learn_display(c);
    c.proxy_count.store(n,std::memory_order_release);
    g_proxied.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// Both fences share one auto-reset event. A wait that timed out leaves its registration behind, and
// that one signals later: the next wait woke at once and reported a timeout it never waited for
// (a dropped picture after a Frame Generation switch, a resize refused for no reason). So a wake is
// only a hint: the fence's own value is read again until this wait's own deadline. A look with no
// time to wait registers nothing.
bool wait_fence_until(ID3D12Fence* f, HANDLE event, UINT64 value, DWORD timeout_ms, const char* who)
{
    UINT64 done = f->GetCompletedValue();
    if (done == UINT64_MAX) return false;
    if (done >= value) return true;
    if (!timeout_ms || !event) return false;
    const ULONGLONG until = GetTickCount64() + timeout_ms;
    const na::stall::Step stall(who); // the log then says which queue was behind
    if (FAILED(f->SetEventOnCompletion(value, event))) return false;
    for (;;) {
        done = f->GetCompletedValue();
        if (done == UINT64_MAX) return false;
        if (done >= value) return true;
        const ULONGLONG now = GetTickCount64();
        if (now >= until) return false;
        // Short slices: the event is shared, so another waiter can take this wait's wake. The fence
        // value is the truth and is looked at every few milliseconds whoever was woken.
        const ULONGLONG left = until - now;
        WaitForSingleObject(event, static_cast<DWORD>(left < 4 ? left : 4));
    }
}

// Returns true when the fence has passed `value` (false = timed out).
bool wait_fence(Chain& c, UINT64 value, DWORD timeout_ms)
{
    if (!c.fence || !value) return true;
    if (value == UINT64_MAX) return false;
    return wait_fence_until(c.fence.Get(), c.fence_event, value, timeout_ms, "presenter: waiting for the GPU to finish the game's earlier pictures");
}

bool wait_presentation(Chain& c,UINT64 value,DWORD timeout_ms) {
    if(!value) return true;
    auto f=c.presentation_fence.Get();
    if(!f || value==UINT64_MAX) return false;
    return wait_fence_until(f, c.fence_event, value, timeout_ms, "presenter: waiting for the GPU to finish showing earlier pictures (generated ones too)");
}
ID3D12CommandQueue* display_queue(Chain& c) {
    return c.queues_bound ? c.presentation_queue.Get() : c.queue.Get();
}
// Allocation AND queue submission share one order; atomic fetch_add alone can
// still submit value N+1 before N and rewind a D3D12 fence.
UINT64 signal_progress(Chain& c, ID3D12CommandQueue* queue)
{
    std::lock_guard<std::mutex> lock(c.signal_mutex);
    UINT64 value = c.fence_next++;
    HRESULT hr = queue->Signal(c.fence.Get(), value);
    if (FAILED(hr)) {
        c.last_hr.store(hr);
        c.last_signal.store(UINT64_MAX, std::memory_order_release);
        return UINT64_MAX;
    }
    c.last_signal.store(value, std::memory_order_release);
    return value;
}

UINT64 signal_display(Chain& c, ID3D12CommandQueue* queue)
{
    std::lock_guard<std::mutex> lock(c.signal_mutex);
    const UINT64 value = c.presentation_next++;
    const HRESULT hr = queue->Signal(c.presentation_fence.Get(), value);
    if (FAILED(hr)) c.last_hr.store(hr);
    const UINT64 receipt = FAILED(hr) ? UINT64_MAX : value;
    c.presentation_last.store(receipt, std::memory_order_release);
    return receipt;
}

void release_slot(Chain& c, Slot& s, ID3D12CommandQueue* queue, bool no_display_work = false,
                  UINT64 last_read = 0)
{
    // Keep the post-Present marker for resize, teardown and direct proxy
    // reads. An offscreen slot and its copy allocator can be reused as soon
    // as the GPU finishes reading them, before DXGI retires the flip.
    const auto drained = no_display_work ? 0 : signal_display(c, queue);
    const auto reusable = last_read && last_read != UINT64_MAX ? last_read : drained;
    s.free_fence.store(reusable, std::memory_order_release);
    { std::lock_guard<std::mutex> lock(c.jm); s.owned.store(false, std::memory_order_release); }
    c.jcv.notify_all();
}

HRESULT protect_proxy_reuse(Chain& c, ID3D12CommandQueue* game_queue, UINT index)
{
    if (!c.queues_bound || index >= c.proxy_reads.size()) return S_OK;
    const UINT64 done = c.proxy_reads[index];
    if (done == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
    if (done && c.presentation_fence->GetCompletedValue() < done) {
        const HRESULT hr = game_queue->Wait(c.presentation_fence.Get(), done);
        if (FAILED(hr)) { c.last_hr.store(hr); return hr; }
    }
    c.proxy_reads[index] = 0;
    return S_OK;
}

HRESULT advance_proxy(Chain& c, ID3D12CommandQueue* game_queue)
{
    const UINT next=(c.virtual_index+1)%static_cast<UINT>(c.proxies.size());
    const HRESULT reuse = protect_proxy_reuse(c, game_queue, next);
    if (FAILED(reuse)) return reuse;
    c.virtual_index=next;
    return S_OK;
}

DWORD WINAPI present_thread(LPVOID p);

// Everything beyond the proxies: real buffers, lists, per-slot textures,
// fence, thread. Lazily at the first Present, again after a resize.
bool ensure_ready_locked(Chain& c)
{
    if (c.ready) return true;
    if (!ensure_proxies_locked(c)) return false;
    if (!c.sc3 && FAILED(c.sc->QueryInterface(IID_PPV_ARGS(&c.sc3)))) return false;
    if (!c.queried_latency_handle && g_orig.get_latency_object && (c.desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))
        c.queried_latency_handle = g_orig.get_latency_object(c.sc3.Get());
    if (!g_orig.get_buffer || !g_orig.get_index || !g_orig.present) return false;
    if(!c.queues_bound && g_orig.resize_queues && g_orig.execute) {
        if(!c.presentation_queue) {
            D3D12_COMMAND_QUEUE_DESC q{}; q.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
            if(FAILED(c.device->CreateCommandQueue(&q,IID_PPV_ARGS(&c.presentation_queue)))) return false;
            c.presentation_queue->SetName(L"NeuralAlias presentation");
            g_private_queues[&c-g_chains].store(c.presentation_queue.Get(),std::memory_order_release);
        }
        // Only real buffers change queue ownership. The game holds proxies.
        // Setup/resize runs with no worker jobs or retained real buffers.
        // Leave the physical buffer count and DXGI's public descriptor in
        // agreement, including for external overlays and count-zero resizes.
        std::vector<UINT> masks(c.desc.BufferCount, 1);
        std::vector<IUnknown*> queues(c.desc.BufferCount, c.presentation_queue.Get());
        const na::stall::Step stall("presenter: giving the screen's pictures to our own queue (ResizeBuffers1)");
        const HRESULT hr = g_orig.resize_queues(c.sc3.Get(), c.desc.BufferCount,
            c.desc.BufferDesc.Width, c.desc.BufferDesc.Height, c.desc.BufferDesc.Format,
            c.desc.Flags, masks.data(), queues.data());
        c.queues_bound = SUCCEEDED(hr);
        na::eventlog::Emit("fg_buffers", "game=%u physical=%u independent=%u fixed_receipt=%s",
            c.proxy_count.load(), c.desc.BufferCount, c.queues_bound ? 1u : 0u,
            c.queues_bound && c.desc.BufferCount >= 3 ? "copy" : "post_present");
    }
    // A71 (the team B-007): the real back buffers are NOT retained. DXGI keeps a
    // swap chain alive while any of its buffers is referenced, so a cached
    // buffer made the game's last Release leave the chain in place and the
    // next CreateSwapChainForHwnd on the same window fail (E_ACCESSDENIED).
    // present_texture fetches the current buffer for the duration of one copy.
    // The presenter's only reference on the chain object is `sc3` (exactly
    // one), which HeldReferences() reports so the Release detour can tell
    // "only NeuralAlias is left" apart from "the game still uses it".
    if (!c.fence || !c.presentation_fence || !c.list_gen || !c.list_present || !c.queries || !c.query_readback || !c.shown_readback || !c.fence_event) {
        if (FAILED(c.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&c.fence)))) return false;
        if(FAILED(c.device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&c.presentation_fence)))) return false;
        if (!c.fence_event) c.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!c.fence_event) return false;
        for (Slot& s : c.slots) {
            if (FAILED(c.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.alloc_gen)))) return false;
            for (auto& a : s.alloc_present)
                if (FAILED(c.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) return false;
        }
        if (FAILED(c.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, c.slots[0].alloc_gen.Get(), nullptr, IID_PPV_ARGS(&c.list_gen))) ||
            FAILED(c.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, c.slots[0].alloc_present[0].Get(), nullptr, IID_PPV_ARGS(&c.list_present))))
            return false;
        if (FAILED(c.list_gen->Close()) || FAILED(c.list_present->Close())) {
            c.list_gen.Reset();
            c.list_present.Reset();
            return false;
        }
        D3D12_QUERY_HEAP_DESC qh{};
        qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qh.Count = kQueriesPerSlot * kSlots;
        if (FAILED(c.device->CreateQueryHeap(&qh, IID_PPV_ARGS(&c.queries)))) return false;
        D3D12_HEAP_PROPERTIES rb{};
        rb.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = sizeof(UINT64) * kQueriesPerSlot * kSlots;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(c.device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&c.query_readback))) ||
            FAILED(c.device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&c.shown_readback))))
            return false;
        QueryPerformanceFrequency(&c.qpc);
    }
    if (g_live.load(std::memory_order_acquire) && !c.off_queries) {
        // The Off path's own copy, timed on the queue that runs it (failure only loses the figure).
        D3D12_QUERY_HEAP_DESC qh{};
        qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qh.Count = 2 * kSlots;
        D3D12_HEAP_PROPERTIES rb{};
        rb.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = sizeof(UINT64) * 2 * kSlots;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(c.device->CreateQueryHeap(&qh, IID_PPV_ARGS(&c.off_queries))) ||
            FAILED(c.device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&c.off_readback)))) {
            c.off_queries.Reset();
            c.off_readback.Reset();
        }
    }
    // Live Frame Generation: the per-slot textures exist only once it is switched on (prepared on
    // a background thread, see prepare_live); the Off path presents straight from the proxy.
    if (g_live.load(std::memory_order_acquire) && !c.scaled) {
        if (!c.thread) {
            c.stop = false;
            c.thread = CreateThread(nullptr, 0, &present_thread, &c, 0, nullptr);
            if (!c.thread) return false;
        }
        c.ready = true;
        c.last_arrival.QuadPart = 0;
        c.last_shown.QuadPart = 0;
        set_reason(c.uav_ok ? "Presenter is active (Frame Generation Off: frames presented on the game's thread)."
                            : "Presenter is active; this picture format allows no generated frames.");
        return true;
    }
    const na::stall::Step making("presenter: making its full-size pictures");
    c.full_kept_since = 0;
    for (Slot& s : c.slots) {
        // Render-small: the upscaler writes it (UAV) and the menu draws on it (render target). Every level uses the same
        // ones. Made anew at each change on a card short of memory, they once held the game for 16 seconds.
        if (!keep_or_create(c, c.desc.BufferDesc.Width, c.desc.BufferDesc.Height, c.desc.BufferDesc.Format, c.uav_ok, c.scaled,
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, s.real_copy))
            return false;
        if (!s.veto) { // A62: the runtime's "do not show generated pictures" flag, plus its readback
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = 16;
            bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(c.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&s.veto))))
                return false;
            D3D12_HEAP_PROPERTIES rb{};
            rb.Type = D3D12_HEAP_TYPE_READBACK;
            bd.Flags = D3D12_RESOURCE_FLAG_NONE;
            if (FAILED(c.device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s.veto_readback))))
                return false;
        }
        if (c.scaled && !s.hud_proof) {
            // A failed optional allocation must not disable the ordinary upscale.
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = 8;
            bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            c.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON,
                                              nullptr, IID_PPV_ARGS(&s.hud_proof));
        }
        for (auto& t : s.interp) {
            // Live Frame Generation makes its pictures itself, for the chosen count, once it is on (prepare_live). Made here
            // as well, a smaller window held fifteen full-size pictures nobody used (570 MB at 3440x1440 in HDR), again at
            // every change of level.
            if (!c.uav_ok || g_live.load(std::memory_order_acquire)) { t.Reset(); continue; }
            if (!create_texture(c, c.desc.BufferDesc.Width, c.desc.BufferDesc.Height, c.desc.BufferDesc.Format, true, false,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, t))
                return false;
        }
        s.free_fence = 0;
        s.gen_fence = 0;
    }
    uint64_t held = 0;
    for (const Slot& s : c.slots) {
        held += na::vram::SizeOf(s.real_copy.Get());
        for (const auto& t : s.interp) held += na::vram::SizeOf(t.Get());
    }
    na::vram::Set("full_size_pictures", held, "the smaller window is on: the full-size picture of each frame on its way to the screen");
    if (!c.thread) {
        c.stop = false;
        c.thread = CreateThread(nullptr, 0, &present_thread, &c, 0, nullptr);
        if (!c.thread) return false;
    }
    c.ready = true;
    c.last_arrival.QuadPart = 0;
    c.last_shown.QuadPart = 0;
    set_reason(c.uav_ok ? "Presenter is active." : "Presenter is active; this picture format allows no generated frames.");
    return true;
}

// Waits until the thread has shown everything queued (caller holds c.m; the
// thread never takes c.m).
bool drain_locked(Chain& c, DWORD timeout_ms)
{
    std::unique_lock<std::mutex> lock(c.jm);
    return c.jcv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return c.backlog == 0; });
}

std::atomic<bool> g_keep_no_full{false}; // KeepNoFullSize
// Returns false (and keeps everything) when the GPU or the presenter thread
// could not be drained in time: nothing size-dependent may be freed then.
bool release_size_dependent_locked(Chain& c)
{
    if (c.live_prep.joinable()) c.live_prep.join(); // it writes the slots' textures
    if (!drain_locked(c, 2000) || !wait_fence(c, c.last_signal.load(), 2000) || !wait_presentation(c,c.presentation_last.load(),2000)) return false;
    if (g_live.load(std::memory_order_acquire)) { // drained above: the next frames start on the game's thread
        c.live_ready.store(false, std::memory_order_release);
        c.live_off_since = 0;
        g_live_ready.store(0);
        c.worker_owner = false;
        g_inline_owner.store(1);
    }
    for (Slot& s : c.slots) { s.hudfree.Reset(); s.hud_proof.Reset(); s.has_hud_proof = false; s.steady_ran = false; }
    c.coverage_fence = 0;
    c.coverage_valid = false;
    c.steady_prev_id = UINT64_MAX; // the slots' HUD-free pictures are made again
    c.steady_resized = true;
    if (c.cap.state.load() >= 2) { // F8 capture: the picture size changes, so an unfinished burst is dropped
        c.cap.shots.clear(); c.cap.used = 0; c.cap.state = 0;
        set_live_text(g_cap_text, "Presented-picture capture stopped: the picture size changed.", sizeof g_cap_text);
    }
    if (c.enlarger_refused) { c.spatial_fallback.Reset(); c.enlarger_refused = false; }
    c.stretched_sharpening = {};
    if (!c.proxies.empty()) g_proxied.fetch_sub(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> buffers_lock(c.buffers_m);
        c.proxy_count.store(0,std::memory_order_release);
        c.proxies.clear();
    }
    const bool no_room = g_keep_no_full.exchange(false);
    const bool keep = c.scaled; // the next level shows its pictures through the same full-size ones (ensure_ready_locked)
    if (c.scaled) { g_scaled_w.store(0); g_scaled_h.store(0); c.scaled = false; }
    if (no_room || (!keep && !c.full_kept_since)) drop_full_size_locked(c, "the picture size changed");
    else if (!c.full_kept_since) c.full_kept_since = GetTickCount64();
    for (Slot& s : c.slots) {
        for (auto& t : s.interp) t.Reset();
        s.free_fence = 0;
        s.gen_fence = 0;
        s.owned = false;
    }
    na::vram::Set("x2_textures", 0, "Frame Generation recreates its textures at the new picture size");
    c.ready = false;
    c.queues_bound=false;
    c.proxy_reads.clear();
    c.virtual_index = 0;
    return true;
}

uint32_t bytes_per_pixel(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_UNORM: return 8;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16;
    default: return 4;
    }
}
bool video_memory(ID3D12Device* d, uint64_t* budget, uint64_t* usage)
{
    ComPtr<IDXGIFactory4> f;
    ComPtr<IDXGIAdapter3> a;
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (!d || FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) || FAILED(f->EnumAdapterByLuid(d->GetAdapterLuid(), IID_PPV_ARGS(&a))) ||
        FAILED(a->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
        return false;
    *budget = info.Budget;
    *usage = info.CurrentUsage;
    return true;
}
// "Frame Gen Models": a change waits here until its request is stored, then the feature is made again.
std::atomic<uint32_t> g_model_remake{0};  // 1: a model change is waiting to be applied
std::atomic<uint32_t> g_model_state{0};   // FrameGenModel::state
std::atomic<uint64_t> g_model_generated_then{0}, g_model_stored_at{0}; // pictures generated in total / the tick when the request was stored
// The request is stored and the old feature (if there was one) is gone. "Applied" is not said here: with Frame
// Generation on it is said by the frame on which the replacement has generated its first picture.
void model_request_stored(const char* how)
{
    const uint32_t m = na::settings::Get().fg_model.load();
    const bool on = na::settings::Get().fg_enabled.load(std::memory_order_relaxed) != 0;
    g_model_remake.store(0, std::memory_order_release);
    g_model_generated_then.store(fg::GeneratedCount());
    g_model_stored_at.store(GetTickCount64());
    g_model_state.store(na::fglive::ModelStateOnceStored(on));
    na::eventlog::Emit("fg_model", "request stored: %s (NVIDIA's model %c) asked for this game; %s. %s", na::fglive::ModelLabel(m), na::fglive::ModelLetter(m), how,
                       on ? "NOT yet applied: that is said when the replacement has generated its first picture"
                          : "Frame Generation is off: its next start uses the request");
}
// What happens to a waiting model change this frame (the request is stored on another thread).
na::fglive::ModelStep model_step()
{
    if (!g_model_remake.load(std::memory_order_acquire)) return na::fglive::ModelStep::Drop;
    const auto ps = na::fg::preset::GetStatus();
    return na::fglive::NextModelStep(ps.pending, ps.available && ps.result == 0);
}
// Generated pictures per rendered frame the menu asks for on the live route (x2: 1, x3: 2).
uint32_t live_wanted()
{
    const uint32_t m = na::settings::Get().fg_multiplier.load(std::memory_order_relaxed);
    const uint32_t g = m > 1 ? m - 1 : 1;
    return g > na::fglive::kMaxGeneratedThisBuild ? na::fglive::kMaxGeneratedThisBuild : g;
}
// The graphics memory Frame Generation needs for this picture size and count is free now.
bool live_memory_free(Chain& c, uint64_t* extra, uint64_t* usage, uint64_t* budget)
{
    const UINT w = c.desc.BufferDesc.Width, h = c.desc.BufferDesc.Height;
    const DXGI_FORMAT fmt = c.desc.BufferDesc.Format;
    const uint64_t need = uint64_t(w) * h * bytes_per_pixel(fmt) * ((c.scaled ? 1 : 2) + live_wanted()) * kSlots + (1ull << 20) * 8; // a smaller window holds its real copies already
    g_extra_mb.store(need >> 20);
    if (!video_memory(c.device.Get(), budget, usage)) return true; // unknown: try
    g_vram_budget_mb.store(*budget >> 20);
    g_vram_usage_mb.store(*usage >> 20);
    constexpr uint64_t kFallbackMargin = 256ull << 20;
    const uint64_t fsr_bytes = dlss::UsingFsr316() ? fsr316::EstimateGenerationMemory(c.device.Get(), w, h, fmt) : 0;
    *extra = need + (fsr_bytes ? fsr_bytes : kFallbackMargin);
    return *usage + *extra <= *budget;
}
// Frame Generation is on: has this start failed? (present lock held, once per game frame) Only a generated picture that the
// screen's chain accepted counts as working, and every frame DLAA offers counts as play, also one whose depth or motion
// cannot be used. Only two things are a wait: the game alone fills the display, and the interface is being told apart.
// Pictures replaced, held back or refused for this long without one shown are a failure, whoever refused them.
void watch_start(Chain& c, bool play)
{
    const uint64_t offered = fg::OfferedCount(), shown = g_generated_shown.load(), made = fg::GeneratedCount(),
                   waits = g_skip_display.load() + g_skip_hud_search.load();
    const bool scene = offered != c.seen_offered, reached = shown != c.seen_shown, waiting = waits != c.seen_waits;
    c.seen_offered = offered; c.seen_shown = shown; c.seen_waits = waits;
    const uint64_t now = GetTickCount64();
    bool available = true;
    char why[320]{};
    if (play && !fg::HasRuntime() && now >= c.fail_check_at) { // DLSS has not started, or its files or the card cannot do it
        c.fail_check_at = now + 5000;
        const bool can = fg::Available(why, sizeof why) || std::strstr(why, "waiting for DLSS");
        c.unavailable = can ? 0 : c.unavailable + 1;
        available = c.unavailable < 3; // a runtime still loading is not a failure
    }
    const bool latched = play && fg::Latched();
    if (!c.failure.Observe(true, play, scene, reached, waiting, c.frame_ms) && available && !latched) {
        if (c.failure.waited_ms <= 0.) c.made_before = made;
        return;
    }
    const bool ready = c.live_ready.load(std::memory_order_acquire);
    const fg::Stats fs = fg::GetStats(); // before the text lock: fg's own lock is never taken under it
    bool interface_missing;
    {
        std::lock_guard<std::mutex> lock(g_live_text_m);
        interface_missing = g_hudfree_text[0] != 0;
        if (available) strncpy_s(why, latched ? fs.reason : !ready ? g_prepare_text : interface_missing ? g_hudfree_text : fs.reason, _TRUNCATE);
    }
    if (available && !latched && ready && !interface_missing && made > c.made_before)
        snprintf(why, sizeof why, "%llu pictures were generated and none reached the screen (in this session: replaced by newer ones %llu, "
                 "groups refused by NVIDIA's runtime %llu, groups held by the Referee %llu, too late or refused by Present %llu)",
                 static_cast<unsigned long long>(made - c.made_before), static_cast<unsigned long long>(g_superseded.load()),
                 static_cast<unsigned long long>(g_vetoed.load()), static_cast<unsigned long long>(g_skip_held.load()),
                 static_cast<unsigned long long>(g_generated_dropped.load()));
    c.failure = {};
    c.unavailable = 0;
    fail_frame_generation(na::fglive::FailureCode(c.uav_ok, available, latched, ready, interface_missing), why);
}
// Frame Generation failed and is Off: can it run now? Then it can be chosen again. When the player
// never saw the sign, their choice is put back instead.
void watch_failure(Chain& c, bool menu_open)
{
    const uint32_t code = FrameGenFailure();
    const uint64_t now = GetTickCount64();
    if (!code || now < c.fail_check_at) return;
    c.fail_check_at = now + 1000;
    bool can;
    if (code == na::fglive::kFailInterface) { // the search went on: a picture without the interface was made
        const auto hud = na::j2::GetLiveHudStatsAnyApi();
        can = (hud.learned && hud.submitted > g_fail_pictures.load(std::memory_order_relaxed)) ||
              g_upscale_hudfree_seen.load(std::memory_order_relaxed) >= g_fail_upscales.load(std::memory_order_relaxed) + 10; // the smaller window has its own way
    } else if (code == na::fglive::kFailMemory) {
        uint64_t extra = 0, usage = 0, budget = 0;
        can = now >= g_fail_at.load(std::memory_order_relaxed) + 5000 && live_memory_free(c, &extra, &usage, &budget);
    } else { // ask the runtime again, only with the menu open: its answer can take a moment
        if (!menu_open || !c.uav_ok || now < g_fail_at.load(std::memory_order_relaxed) + 30000) return;
        if (fg::Latched()) fg::ResetLatch();
        char why[160]{};
        can = fg::Available(why, sizeof why);
    }
    if (!can) return;
    const bool unseen = g_sign_until.load(std::memory_order_relaxed) == 1;
    const uint32_t choice = na::settings::Get().fg_kept.load(std::memory_order_relaxed);
    g_fail.store(na::fglive::kFailNone, std::memory_order_release);
    g_sign_until.store(0, std::memory_order_relaxed);
    na::eventlog::Emit("fg_live", "can run again after FG-%02u: %s", code, unseen && choice ? "started, the player had not seen the failure" : "it can be chosen in the menu");
    if (unseen && choice) SetFrameGeneration(choice);
}
// Live Frame Generation is switched on: its textures (per slot: the real frame's copy, one picture per
// generated frame of the chosen count, the HUD-free picture) and the HUD paste pass are made on a background thread
// while the Off path stays on screen, so switching never stalls a frame. Refused, with the reason
// in the log and the menu, when the graphics-memory budget cannot hold them.
void prepare_live_locked(Chain& c)
{
    if (c.live_ready.load(std::memory_order_acquire)) return;
    if (c.live_prep.joinable()) return; // already running
    const UINT w = c.desc.BufferDesc.Width, h = c.desc.BufferDesc.Height;
    const DXGI_FORMAT fmt = c.desc.BufferDesc.Format;
    const uint32_t wanted = live_wanted();
    uint64_t extra = 0, budget = 0, usage = 0;
    if (!live_memory_free(c, &extra, &usage, &budget)) {
        char why[112];
        snprintf(why, sizeof why, "Frame Generation is off: it needs about %llu MB more graphics memory (%llu of %llu MB in use).",
                 static_cast<unsigned long long>(extra >> 20), static_cast<unsigned long long>(usage >> 20),
                 static_cast<unsigned long long>(budget >> 20));
        set_live_text(g_prepare_text, why);
        fg::NotePaused(why);
        return;
    }
    set_live_text(g_prepare_text, "Frame Generation preparing: making its graphics memory; the picture stays as it is meanwhile.");
    g_live_preparing.store(1);
    ID3D12Device* device = c.device.Get();
    const bool uav = c.uav_ok;
    c.live_failed.store(false, std::memory_order_release); // an earlier failure joined elsewhere (resize, close) must not look like this run's
    // Render-small: the real frame's copy is the upscaler's full-size output, made with the proxies and in use by every
    // frame meanwhile; it is kept as it is (only the generation's own textures are made here).
    const bool keep_real = c.scaled;
    if (!keep_real && c.full_kept_since) drop_full_size_locked(c, "Frame Generation makes its own at full size");
    c.live_prep = std::thread([&c, device, w, h, fmt, uav, wanted, keep_real] {
        bool ok = uav;
        for (Slot& s : c.slots) {
            if (!ok) break;
            ok = (keep_real ? s.real_copy != nullptr : create_texture(c, w, h, fmt, uav, false, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, s.real_copy)) &&
                 create_texture(c, w, h, fmt, keep_real, false, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, s.hudfree);
            // one picture per generated frame of the chosen count (x2: one, x3: two); no memory for counts not chosen
            for (uint32_t i = 0; i < kMaxGenerated; ++i) {
                if (i < wanted) ok = ok && create_texture(c, w, h, fmt, true, false, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, s.interp[i]);
                else s.interp[i].Reset();
            }
            if (ok && !s.veto) {
                D3D12_HEAP_PROPERTIES hp{};
                hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = 16;
                bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
                bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                ok = SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&s.veto)));
                D3D12_HEAP_PROPERTIES rb{};
                rb.Type = D3D12_HEAP_TYPE_READBACK;
                bd.Flags = D3D12_RESOURCE_FLAG_NONE;
                ok = ok && SUCCEEDED(device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s.veto_readback)));
            }
        }
        if (ok) ok = c.paste.Init(device, true);
        if (ok && !g_steady_ready.load(std::memory_order_acquire)) { // optional: x2 runs without it, with the reason shown
            char why[112] = {};
            const bool steady = g_steady.Init(device, fmt, why, sizeof why);
            set_live_text(g_steady_refused, steady ? "" : why);
            if (!steady) na::eventlog::Emit("fg_steady", "not available: %s", why);
            g_steady_ready.store(steady, std::memory_order_release);
        }
        if (ok && !g_move_ready.load(std::memory_order_acquire)) { // optional: without it the interface is pasted the T2 way
            const bool moved = g_move.Init(device);
            set_live_text(g_move_refused, moved ? "" : "the moving-interface pass did not build");
            if (!moved) na::eventlog::Emit("fg_hud_move", "not available: %s", g_move.Error());
            g_move_ready.store(moved, std::memory_order_release);
        }
        g_live_preparing.store(0);
        if (!ok) {
            set_live_text(g_prepare_text, uav ? "Frame Generation could not make its textures on the graphics card."
                                              : "Frame Generation is not possible with this picture format (no shader writes).");
            c.live_failed.store(true, std::memory_order_release);
            return;
        }
        set_live_text(g_prepare_text, "Frame Generation textures are ready.");
        uint64_t bytes = 0;
        for (const Slot& s : c.slots) {
            bytes += (keep_real ? 0 : na::vram::SizeOf(s.real_copy.Get())) + na::vram::SizeOf(s.hudfree.Get()); // a kept copy is in full_size_pictures
            for (const auto& t : s.interp) bytes += na::vram::SizeOf(t.Get());
        }
        g_extra_mb.store(bytes >> 20);
        na::vram::Set("x2_textures", bytes, "Frame Generation is on: per slot the real frame's copy, the generated pictures of the chosen count and the HUD-free picture");
        na::eventlog::Emit("fg_live", "textures ready for %s: %u generated picture(s) per rendered frame, %llu MB", na::fglive::ChoiceLabel(wanted), wanted,
                           static_cast<unsigned long long>(bytes >> 20));
        c.live_interps = wanted;
        g_live_ready.store(1);
        c.live_ready.store(true, std::memory_order_release);
    });
}

// x2 has been Off for kLiveReleaseAfterMs, the presenter thread is idle and the GPU finished every frame
// that used x2 (the caller checked): its textures and NVIDIA's Frame Generation feature are released.
// Turning x2 on again prepares them anew off the game's thread (prepare_live_locked) while Off stays on
// screen; the menu says "x2 preparing" meanwhile.
void release_live_locked(Chain& c, const char* why_now = nullptr)
{
    c.live_ready.store(false, std::memory_order_release);
    c.live_off_since = 0;
    c.live_interps = 0;
    c.coverage_fence = 0;
    c.coverage_valid = false;
    g_live_ready.store(0);
    c.worker_owner = false;
    g_inline_owner.store(1);
    for (Slot& s : c.slots) {
        if (!c.scaled && !c.full_kept_since) s.real_copy.Reset(); // render-small: the upscaler's output, used by every frame (released on resize)
        for (auto& t : s.interp) t.Reset();
        s.hudfree.Reset();
        s.steady_ran = false;
        s.live_split = false;
    }
    c.steady_prev_id = UINT64_MAX;
    c.steady_resized = true;
    fg::Shutdown(); // the GPU is done with it (checked by the caller); it is made again when x2 is next on
    g_extra_mb.store(0);
    set_live_text(g_prepare_text, "Frame Generation preparing: its graphics memory is being made for the chosen count.");
    na::vram::Set("x2_textures", 0, why_now ? "Frame Generation's textures are released to be made again" : "x2 has been off for a few seconds: its textures are released");
    if (why_now) na::eventlog::Emit("fg_live", "%s: textures and the Frame Generation feature released once the graphics card finished the lists using them; they are made again now", why_now);
    else na::eventlog::Emit("fg_live", "x2 off for %u s: textures and the Frame Generation feature released (they are made again when x2 is on)",
                            static_cast<unsigned>(kLiveReleaseAfterMs / 1000));
}

// Copies `tex` into the real current back buffer and presents. `state` is
// the texture's resting state. Runs on whichever thread calls it.
// `no_wait` (A71): present with DXGI_PRESENT_DO_NOT_WAIT; when the chain's
// present queue is full the call returns DXGI_ERROR_WAS_STILL_DRAWING at once
// instead of blocking this thread, and nothing is counted as presented.
HRESULT present_texture(Chain& c, ID3D12CommandQueue* queue, ID3D12Resource* tex, D3D12_RESOURCE_STATES state,
                        ID3D12CommandAllocator* alloc, UINT sync, UINT flags, bool no_wait = false,
                        UINT query = UINT_MAX, int off_slot = -1, CaptureShot* shot = nullptr,
                        const na::referee::gpu::Presentation* picture = nullptr, PictureResultFn result = nullptr,
                        const DXGI_PRESENT_PARAMETERS* pp = nullptr, const Job* work = nullptr, unsigned generated_index = 0,
                        bool* confirmed = nullptr, UINT64* last_read = nullptr,
                        LatestFrame::Copies* copies = nullptr)
{
    if (!g_orig.get_index || !g_orig.get_buffer || !g_orig.present) return DXGI_ERROR_WAS_STILL_DRAWING;
    UINT idx = g_orig.get_index(c.sc3.Get());
    if (idx >= c.desc.BufferCount) return DXGI_ERROR_INVALID_CALL;
    ComPtr<ID3D12Resource> bb_ref; // A71: held for this copy only, never across presents
    if (FAILED(g_orig.get_buffer(c.sc, idx, IID_PPV_ARGS(&bb_ref)))) return DXGI_ERROR_INVALID_CALL;
    ID3D12Resource* bb = bb_ref.Get();
    HRESULT setup_hr = alloc->Reset();
    if (FAILED(setup_hr)) return setup_hr;
    setup_hr = c.list_present->Reset(alloc, nullptr);
    if (FAILED(setup_hr)) return setup_hr;
    // Live Frame Generation Off path: the copy's own GPU time (the cost of presenting through a proxy).
    const bool off_timed = off_slot >= 0 && c.off_queries && c.off_readback;
    if (off_timed) c.list_present->EndQuery(c.off_queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(off_slot) * 2);
    D3D12_RESOURCE_BARRIER pre[2] = {transition(bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST),
                                     transition(tex, state, D3D12_RESOURCE_STATE_COPY_SOURCE)};
    c.list_present->ResourceBarrier(2, pre);
    c.list_present->CopyResource(bb, tex);
    if (shot && shot->buffer) { // F8 capture: exactly the picture copied into the back buffer
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = shot->buffer.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = c.cap.fp;
        src.pResource = tex; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        c.list_present->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        shot->copied = true;
    }
    D3D12_RESOURCE_BARRIER post[2] = {transition(bb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT),
                                      transition(tex, D3D12_RESOURCE_STATE_COPY_SOURCE, state)};
    c.list_present->ResourceBarrier(2, post);
    if (off_timed) {
        c.list_present->EndQuery(c.off_queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(off_slot) * 2 + 1);
        c.list_present->ResolveQueryData(c.off_queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(off_slot) * 2, 2,
                                         c.off_readback.Get(), sizeof(UINT64) * 2 * UINT(off_slot));
    }
    if (query != UINT_MAX) {
        c.list_present->EndQuery(c.queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, query);
        c.list_present->ResolveQueryData(c.queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, query, 1,
            c.shown_readback.Get(), sizeof(UINT64)*query);
    }
    setup_hr = c.list_present->Close();
    if (FAILED(setup_hr)) return setup_hr;
    ID3D12CommandList* lists[] = {c.list_present.Get()};
    // Count submitted copies, not polls, retries or candidates we skipped.
    if (copies && copies->last && copies->destination != idx &&
        LatestFrame::Busy(copies->last, c.presentation_fence->GetCompletedValue()))
        ++c.stats.independent;
    {
        const na::stall::Step taking("presenter: Windows and the driver taking its work");
        if(g_orig.execute) g_orig.execute(queue,1,lists); // private queue is not a game input producer
        else queue->ExecuteCommandLists(1, lists);
    }
    const UINT pflags = flags | (no_wait ? static_cast<UINT>(DXGI_PRESENT_DO_NOT_WAIT) : 0u);
    const bool full_picture = !(pflags & (DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_SEQUENCE)) &&
        (!pp || (!pp->DirtyRectsCount && !pp->pScrollRect));
    if (picture && picture->swapchain)
        na::referee::gpu::OnPresent(*picture, queue, full_picture ? bb : nullptr, g_orig.execute);
    if (last_read) {
        *last_read = signal_display(c, queue);
        if (copies) copies->Record(idx, *last_read);
    }
    g_real_present_caller.store(GetCurrentThreadId());
    LARGE_INTEGER called; QueryPerformanceCounter(&called);
    HRESULT hr = DXGI_ERROR_WAS_STILL_DRAWING;
    if (!generated_index || (work && may_show_generated(c, *work))) {
        const auto shot_id = work ? work->reflex : na::latency::TakeSubmission(c.sc);
        auto* dedicated = c.queues_bound ? queue : nullptr;
        na::latency::MarkPresentation(shot_id, dedicated, generated_index, false, S_OK, work != nullptr);
        na::stall::Step show_step("presenter: Windows and the driver taking the picture");
        hr = pp && g_orig.present1 ? g_orig.present1(c.sc3.Get(), sync, pflags, pp) : g_orig.present(c.sc, sync, pflags);
        show_step.End();
        na::latency::MarkPresentation(shot_id, dedicated, generated_index, true, hr, work != nullptr);
    }
    const bool accepted = hr == S_OK && full_picture;
    if (confirmed) *confirmed = accepted;
    if (picture && picture->swapchain) {
        na::referee::gpu::PresentResult(picture->swapchain, picture->ordinal, accepted);
        if (result) result(*picture, accepted);
    }
    if (shot) {
        shot->sync = sync;
        shot->flags = pflags;
        shot->hr = hr;
        shot->presented = accepted;
        QueryPerformanceCounter(reinterpret_cast<LARGE_INTEGER*>(&shot->qpc));
        if (shot->copied && c.cap.fence) queue->Signal(c.cap.fence.Get(), ++c.cap.fence_value);
    }
    if (no_wait && hr == DXGI_ERROR_WAS_STILL_DRAWING) return hr; // queue full: not shown, not counted
    c.last_hr.store(hr);
    if (!accepted) return hr;
    g_presents_real.fetch_add(1, std::memory_order_relaxed);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    {
        std::lock_guard<std::mutex> metrics(g_metrics_m);
        const float factor = 1000.f / static_cast<float>(c.qpc.QuadPart);
        g_present_calls.Add(static_cast<float>(now.QuadPart - called.QuadPart) * factor);
        if (SUCCEEDED(hr) && c.last_shown.QuadPart) g_intervals.Add(static_cast<float>(now.QuadPart - c.last_shown.QuadPart) * factor);
    }
    if (c.last_shown.QuadPart && c.qpc.QuadPart) {
        float ms = 1000.f * static_cast<float>(now.QuadPart - c.last_shown.QuadPart) / static_cast<float>(c.qpc.QuadPart);
        c.shown_ms = c.shown_ms > 0 ? c.shown_ms * 0.9f + ms * 0.1f : ms;
        g_shown_fps.store(c.shown_ms > 0 ? 1000.f / c.shown_ms : 0.f);
    }
    c.last_shown = now;
    return hr;
}

void wait_until(const Chain& c, LONGLONG target, na::latency::FineWait& fine)
{
    for (;;) {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        if (now.QuadPart >= target) return;
        const auto left_us = static_cast<uint64_t>((target - now.QuadPart) * 1000000 / c.qpc.QuadPart);
        if (fine.Step(left_us)) continue;
        if (left_us > 200) Sleep(0);
        else YieldProcessor();
    }
}

// F8 capture, present thread: the next shot to fill (null = not capturing this present). The burst is
// one real frame, then `triples` jobs each giving a generated picture and its real frame.
CaptureShot* capture_shot(Chain& c, const char* kind, uint64_t frame_id)
{
    if (c.cap.state != 3 || c.cap.used >= c.cap.shots.size()) return nullptr;
    CaptureShot& s = c.cap.shots[c.cap.used++];
    s.kind = kind; s.frame_id = frame_id;
    return &s;
}
void capture_write(Chain& c)
{
    // Hand the buffers to a writer thread (it waits for the capture fence, then writes and releases).
    std::vector<CaptureShot> shots;
    shots.swap(c.cap.shots);
    shots.resize(c.cap.used);
    ComPtr<ID3D12Fence> fence = c.cap.fence;
    const UINT64 last = c.cap.fence_value;
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = c.cap.fp;
    const UINT w = c.cap.w, h = c.cap.h;
    const DXGI_FORMAT format = c.cap.format;
    const double qpf = static_cast<double>(c.qpc.QuadPart);
    if (c.cap.maker.joinable()) c.cap.maker.join(); // finished (it set `made`)
    c.cap.used = 0;
    c.cap.state = 0;
    std::thread([shots = std::move(shots), fence, last, fp, w, h, format, qpf]() mutable {
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (fence && fence->GetCompletedValue() < last && ev) { fence->SetEventOnCompletion(last, ev); WaitForSingleObject(ev, 5000); }
        if (ev) CloseHandle(ev);
        if (!fence || fence->GetCompletedValue() < last) { set_live_text(g_cap_text, "Presented-picture capture failed: the graphics card did not finish the copies.", sizeof g_cap_text); return; }
        const uint32_t bpp = format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8u : 4u;
        const uint64_t expected_bytes = (uint64_t{w} * h * bpp / 2 + 4096) * shots.size() + 64 * 1024; // compressed, with room to spare
        wchar_t dir[MAX_PATH];
        if (!na::capture::MakeDir(L"fgout", dir, MAX_PATH, true, expected_bytes, na::capture::CaptureWriteMode::Recycle)) {
            set_live_text(g_cap_text, "Presented-picture capture stopped: the captures folder could not be prepared. Check free space and the log.", sizeof g_cap_text);
            return;
        }
        uint64_t bytes = 0;
        std::vector<std::wstring> views;
        size_t saved_count = 0;
        std::string json = "{\n  \"width\": " + std::to_string(w) + ", \"height\": " + std::to_string(h) + ", \"format\": " + std::to_string(static_cast<unsigned>(format)) +
                           ", \"bytes_per_pixel\": " + std::to_string(bpp) + ", \"layout\": \"compressed (.nacap), and a JPEG to look at\",\n  \"pictures\": [\n";
        for (size_t i = 0; i < shots.size(); ++i) {
            CaptureShot& s = shots[i];
            char name[64] = "";
            char why[96] = ""; // why a picture has no file (the json's "why")
            if (!s.buffer) snprintf(why, sizeof why, "no readback buffer");
            else if (!s.copied) snprintf(why, sizeof why, "not copied");
            if (s.copied && s.buffer) {
                snprintf(name, sizeof name, "%02zu-%s", i, s.kind);
                wchar_t path[MAX_PATH], wname[64];
                MultiByteToWideChar(CP_UTF8, 0, name, -1, wname, 64);
                swprintf_s(path, L"%s\\%s", dir, wname);
                void* m = nullptr;
                // the whole buffer: the last row has no padding, so RowPitch * h runs past its end when the rows are padded
                // (any width whose rows are not a multiple of 256 bytes, e.g. 3440 x 4 bytes: Map then fails E_INVALIDARG)
                D3D12_RANGE rr{0, SIZE_T(s.buffer->GetDesc().Width)};
                const HRESULT mhr = s.buffer->Map(0, &rr, &m);
                if (SUCCEEDED(mhr)) {
                    const na::capture::codec::Plane plane{static_cast<uint32_t>(format), w, h, fp.Footprint.RowPitch, rr.End - fp.Offset};
                    const auto picture = na::capture::SavePicture(dir, wname, plane, na::capture::codec::Content::Picture, static_cast<const uint8_t*>(m) + fp.Offset);
                    D3D12_RANGE none{0, 0};
                    s.buffer->Unmap(0, &none);
                    bytes += picture.bytes;
                    if (picture) {
                        ++saved_count;
                        views.push_back(path);
                        strncat_s(name, ".nacap", _TRUNCATE);
                    } else {
                        name[0] = 0;
                        snprintf(why, sizeof why, picture.refused ? "the disk could not fit it and keep its free-space reserve" : "picture write did not complete");
                    }
                } else {
                    snprintf(why, sizeof why, "readback Map 0x%08X", static_cast<unsigned>(mhr));
                    name[0] = 0;
                }
            }
            s.buffer.Reset(); // release as we go
            char line[400];
            snprintf(line, sizeof line, "    {\"index\": %zu, \"kind\": \"%s\", \"frame_id\": %llu, \"presented\": %s, \"present_result\": \"0x%08X\", \"sync_interval\": %u, \"present_flags\": %u, \"time_ms\": %.3f, \"file\": \"%s\", \"why\": \"%s\"}%s\n",
                     i, s.kind, static_cast<unsigned long long>(s.frame_id), s.presented ? "true" : "false",
                     static_cast<unsigned>(s.hr), s.sync, s.flags, qpf > 0 ? 1000.0 * static_cast<double>(s.qpc) / qpf : 0.0, name, why, i + 1 < shots.size() ? "," : "");
            json += line;
        }
        json += "  ]\n}\n";
        wchar_t jp[MAX_PATH];
        swprintf_s(jp, L"%s\\presented.json", dir);
        HANDLE f = CreateFileW(jp, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        DWORD wr = 0;
        const DWORD manifest_size = static_cast<DWORD>(json.size());
        const bool manifest_saved = f != INVALID_HANDLE_VALUE && WriteFile(f, json.data(), manifest_size, &wr, nullptr) && wr == manifest_size;
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        char dir8[MAX_PATH] = {};
        WideCharToMultiByte(CP_UTF8, 0, dir, -1, dir8, sizeof dir8, nullptr, nullptr);
        char text[220];
        snprintf(text, sizeof text, "Presented-picture capture: %zu of %zu pictures saved%s (%.0f MB), %s",
                 saved_count, shots.size(), manifest_saved ? "" : ", manifest write failed", double(bytes) / (1024.0 * 1024.0), dir8);
        set_live_text(g_cap_text, text, sizeof g_cap_text);
        na::eventlog::Emit("fg_capture", "%s", text);
        for (const auto& view : views) na::capture::SavePictureView(view);
    }).detach();
}

// The graphics device was lost under a queued picture. The picture cannot be shown, but its slot and
// its place in the queue are still handed back: a thread that left with them made every later Present
// of the game wait its whole second for a slot nobody would free, and no resize or close could drain.
// The game is told through last_hr and runs its own recovery.
void abandon_job(Chain& c, Slot& s, ID3D12CommandQueue* pq, const Job& job, const char* why)
{
    na::latency::PacerPresented(job.reflex, 0, true, 0);
    finish_generated_resume(c, job.referee_resume, false);
    c.last_hr.store(DXGI_ERROR_DEVICE_REMOVED);
    release_slot(c, s, pq);
    uint32_t left;
    {
        std::lock_guard<std::mutex> lock(c.jm);
        ++c.job_r;
        left = --c.backlog;
    }
    c.jcv.notify_all();
    static std::atomic<ULONGLONG> said_at{0};
    const ULONGLONG now = GetTickCount64();
    ULONGLONG before = said_at.load(std::memory_order_relaxed);
    if (now - before >= 1000 && said_at.compare_exchange_strong(before, now))
        na::eventlog::Emit("presenter", "a queued picture was given up: %s device_hr=0x%08X backlog=%u", why,
                           static_cast<unsigned>(c.device ? c.device->GetDeviceRemovedReason() : 0), left);
}

// Named question: does the
// screen tear, or drop pictures, while Frame Generation presents? The chain's statistics say how many
// refreshes the display really made (its true rate, whatever Windows reports for the desktop) and how
// many of our presents it took; the layout says whether tearing is possible at all (exclusive
// full screen, or a chain made to allow tearing). Read on the present thread, after a job, every 5 s.
void watch_screen(Chain& c, bool generating, bool synced)
{
    if (!c.sc || !generating) { c.screen.at = 0; return; }
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (c.screen.at && now.QuadPart - c.screen.at < 5 * c.qpc.QuadPart) return;
    if (!c.screen.said_layout) {
        c.screen.said_layout = true;
        BOOL full = FALSE; ComPtr<IDXGIOutput> target;
        const bool full_known = SUCCEEDED(c.sc->GetFullscreenState(&full, &target));
        BOOL tearing_supported = FALSE;
        ComPtr<IDXGIFactory5> factory;
        if (SUCCEEDED(c.sc->GetParent(IID_PPV_ARGS(&factory))))
            factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing_supported, sizeof tearing_supported);
        DXGI_SWAP_CHAIN_DESC d{}; c.sc->GetDesc(&d);
        na::eventlog::Emit("fg_screen", "layout: full_screen=%s swap_effect=%u buffers=%u chain_allows_tearing=%d system_supports_tearing=%d "
                           "game_sync=%u game_flags=0x%X; tearing is possible only in exclusive full screen or with a chain that allows it",
                           full_known ? (full ? "exclusive" : "windowed_or_borderless") : "unknown", static_cast<unsigned>(d.SwapEffect), d.BufferCount,
                           (d.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) ? 1 : 0, tearing_supported ? 1 : 0,
                           g_requested_sync.load(), g_requested_flags.load());
    }
    DXGI_FRAME_STATISTICS st{}; UINT last = 0;
    const HRESULT hr = c.sc->GetFrameStatistics(&st);
    c.sc->GetLastPresentCount(&last);
    const uint64_t generated = g_generated_shown.load(std::memory_order_relaxed);
    if (FAILED(hr)) {
        if (!c.screen.at) na::eventlog::Emit("fg_screen", "the chain gives no statistics (0x%08X): what reached the screen cannot be measured here", static_cast<unsigned>(hr));
        c.screen.at = now.QuadPart; c.screen.sync_qpc = 0;
        return;
    }
    if (c.screen.at && c.screen.sync_qpc && st.SyncQPCTime.QuadPart > c.screen.sync_qpc && st.SyncRefreshCount >= c.screen.refreshes) {
        const double seconds = static_cast<double>(st.SyncQPCTime.QuadPart - c.screen.sync_qpc) / static_cast<double>(c.qpc.QuadPart);
        const UINT refreshes = st.SyncRefreshCount - c.screen.refreshes;
        const UINT presents = last - c.screen.presents;
        const UINT shown = st.PresentCount - c.screen.shown_at;
        const double hz = seconds > 0 ? refreshes / seconds : 0;
        const double per_refresh = refreshes ? static_cast<double>(shown) / refreshes : 0;
        na::eventlog::Emit("fg_screen", "over %.1f s: display refreshed %u times (%.1f Hz measured; Windows reports %.0f, maximum %.0f); presents made %u (%.1f/s, generated submitted %llu), "
                           "DXGI present count advanced %u = %.2f per refresh; latest-frame sync %s (stale generated pictures skipped so far %llu)",
                           seconds, refreshes, hz, c.display_reported_hz.load(), c.display_max_hz.load(), presents, seconds > 0 ? presents / seconds : 0.0,
                           static_cast<unsigned long long>(generated - c.screen.generated), shown, per_refresh,
                           synced ? "on" : "off", static_cast<unsigned long long>(g_superseded.load(std::memory_order_relaxed)));
    }
    c.screen.at = now.QuadPart; c.screen.presents = last; c.screen.refreshes = st.SyncRefreshCount;
    c.screen.shown_at = st.PresentCount; c.screen.sync_qpc = st.SyncQPCTime.QuadPart; c.screen.generated = generated;
}

// The next slot is owned by the queue until this worker retires it. Only
// coalesce if its GPU work has finished. A pending submission isn't ready.
bool newer_group_ready(Chain& c)
{
    std::unique_lock<std::mutex> lock(c.jm, std::try_to_lock);
    if (!lock || c.job_w - c.job_r < 2) return false;
    const Job& next = c.jobs[(c.job_r + 1) % kJobs];
    const UINT64 fence = c.slots[next.slot].gen_fence.load(std::memory_order_acquire);
    const UINT64 done = c.fence->GetCompletedValue();
    return fence && done != UINT64_MAX && done >= fence;
}

// Private event, used only by the presentation worker. This never waits
// for vblank or for an unbounded fence. Only a signalled GPU value counts.
struct FlipRoom {
    na::latency::FineWait& fine;
    HANDLE event = nullptr;
    UINT64 armed = 0;
    LatestFrame::Copies copies;
    ~FlipRoom() { if (event) CloseHandle(event); }
    bool Available(Chain& c, LONGLONG deadline) {
        auto* fence = c.presentation_fence.Get();
        const auto fallback = c.presentation_last.load(std::memory_order_acquire);
        const UINT64 last = copies.last && copies.last != UINT64_MAX ? copies.last : fallback;
        if (!LatestFrame::Busy(last, fence->GetCompletedValue())) return true;
        const UINT index = g_orig.get_index ? g_orig.get_index(c.sc3.Get()) : UINT_MAX;
        const auto sent = copies.Required(index, c.desc.BufferCount, fallback);
        return LatestFrame::RoomBy(sent, deadline,
            [&] { return fence->GetCompletedValue(); },
            [] { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; },
            [&](LONGLONG left) {
                if (!event) event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (event && armed != sent && SUCCEEDED(fence->SetEventOnCompletion(sent, event))) armed = sent;
                const auto left_us = static_cast<uint64_t>(left * 1000000 / c.qpc.QuadPart);
                if (!fine.Step(left_us, armed == sent ? event : nullptr)) Sleep(0);
            });
    }
};

DWORD WINAPI present_thread(LPVOID p)
{
    Chain& c = *static_cast<Chain*>(p);
    g_present_thread_id.store(GetCurrentThreadId());
    t_present_thread = true;
    timeBeginPeriod(1);
    FramePacer pacer;
    na::latency::FineWait fine;
    FlipRoom room{fine};
    DisplayClock display;
    CardPace card;
    LONGLONG retry_stats = 0, report_clock = 0, real_stats_due = 0;
    uint64_t corrections = 0, observations = 0, consecutive = 0, refresh_gaps = 0;
    UINT last_displayed = 0, last_refresh = 0;
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(c.jm);
            c.jcv.wait(lock, [&] { return c.stop || c.job_r != c.job_w; });
            if (c.stop && c.job_r == c.job_w) break;
            job = c.jobs[c.job_r % kJobs];
        }
        Slot& s = c.slots[job.slot];
        auto pq=display_queue(c);
        if (c.cap.state == 2 && c.cap.made.load(std::memory_order_acquire) && job.count) { c.cap.state = 3; c.cap.jobs_seen = 0; }
        if (c.cap.state == 1 && c.cap.failed.load(std::memory_order_acquire)) { if (c.cap.maker.joinable()) c.cap.maker.join(); c.cap.shots.clear(); c.cap.state = 0; }
        if (c.cap.state == 2 && (!g_live.load(std::memory_order_relaxed) || c.cap.w != c.desc.BufferDesc.Width || c.cap.h != c.desc.BufferDesc.Height)) {
            c.cap.shots.clear(); c.cap.state = 0; // x2 went away or the picture size changed while the buffers were made
            set_live_text(g_cap_text, "Presented-picture capture stopped before it began (Frame Generation off or the picture size changed).", sizeof g_cap_text);
        }
        if (c.cap.state == 1 && c.cap.made.load(std::memory_order_acquire)) c.cap.state = 2;
        // Rendering does not wait for presentation. Separate fences prevent
        // an earlier value on one queue falsely completing work on the other.
        if(c.queues_bound && FAILED(pq->Wait(c.fence.Get(),s.gen_fence.load()))) {
            abandon_job(c, s, pq, job, "the presentation queue could not wait for the picture's rendering");
            continue;
        }
        if (HANDLE resume = g_test_worker_resume.load(std::memory_order_acquire)) {
            if (HANDLE entered = g_test_worker_entered.load()) SetEvent(entered);
            WaitForSingleObject(resume, 5000);
        }
        double ticks_per_ms = static_cast<double>(c.qpc.QuadPart) / 1000.0;
        // A62: the runtime may veto the generated pictures for this frame (its
        // full-screen-menu detection). The flag is readable once the generate
        // list finished; the first present cannot precede that anyway.
        bool watched = false;
        if (job.count) {
            UINT64 gf = s.gen_fence.load(std::memory_order_acquire);
            // A timeout is not GPU completion. Keep this job and its textures
            // owned; retry without reading a readback buffer still being written.
            if (gf == UINT64_MAX || c.fence->GetCompletedValue() == UINT64_MAX) {
                abandon_job(c, s, pq, job, "the graphics device was removed before generation finished");
                continue;
            }
            if (gf && c.fence->GetCompletedValue() < gf) {
                watched = true;
                HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (ev) { c.fence->SetEventOnCompletion(gf, ev); WaitForSingleObject(ev, 100); CloseHandle(ev); }
                if (c.fence->GetCompletedValue() < gf) {
                    // The graphics card has not finished this frame's generation work. Say so once a second with
                    // everything this thread knows, so a stall names itself in the log (WWII 0bd0894b, 2026-12-02:
                    // the frames stopped after a model change and the log held nothing).
                    static std::atomic<uint32_t> waits{0};
                    const uint32_t n = waits.fetch_add(1) + 1;
                    if (n % 10 == 0 && n <= 100)
                        na::eventlog::Emit("fg_stall", "generation not finished after %u00 ms: fence completed=%llu wanted=%llu last_signal=%llu presentation{completed=%llu last=%llu} "
                                           "frame=%llu slot=%u count=%u backlog=%u queues_bound=%d live_ready=%d interps=%u device_hr=0x%08X",
                                           n, static_cast<unsigned long long>(c.fence->GetCompletedValue()), static_cast<unsigned long long>(gf),
                                           static_cast<unsigned long long>(c.last_signal.load()),
                                           static_cast<unsigned long long>(c.presentation_fence ? c.presentation_fence->GetCompletedValue() : 0),
                                           static_cast<unsigned long long>(c.presentation_last.load()), static_cast<unsigned long long>(job.frame_id), job.slot, job.count,
                                           static_cast<uint32_t>(c.backlog), c.queues_bound ? 1 : 0, c.live_ready.load() ? 1 : 0, c.live_interps,
                                           static_cast<unsigned>(c.device ? c.device->GetDeviceRemovedReason() : 0));
                    continue;
                }
            }
            void* m = nullptr;
            if (job.read_runtime_veto || job.check_hud || job.check_previous_hud || job.check_cut) {
                // One readback after the existing generation fence. A generated
                // picture requires clean separation at BOTH ends of its pair.
                D3D12_RANGE rr{0, 16};
                bool allowed = false, clean = false, cut = false;
                if (s.veto_readback && SUCCEEDED(s.veto_readback->Map(0, &rr, &m))) {
                    const auto* flags = static_cast<const uint32_t*>(m);
                    allowed = m && (!job.read_runtime_veto || *static_cast<const uint8_t*>(m) == 0);
                    clean = m && (!job.check_hud || flags[1] == 1) && (!job.check_previous_hud || flags[2] == 1);
                    cut = m && job.check_cut && flags[3] != 0;
                    D3D12_RANGE none{0, 0};
                    s.veto_readback->Unmap(0, &none);
                }
                if (!clean && (job.check_hud || job.check_previous_hud)) { job.count = 0; g_skip_hudfree.fetch_add(1, std::memory_order_relaxed); }
                else if (cut) { // a picture between two scenes: the game's own is shown alone
                    job.count = 0;
                    const uint64_t n = g_skip_cut.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (n <= 8 || n % 64 == 0)
                        na::eventlog::Emit("fg_cut", "api=%s frame=%llu times=%llu why=\"the pictures show a scene cut: nothing is generated across it\"",
                                           job.picture.native11 ? "dx11" : "dx12", static_cast<unsigned long long>(job.frame_id), static_cast<unsigned long long>(n));
                }
                else if (!allowed) { job.count = 0; g_vetoed.fetch_add(1, std::memory_order_relaxed); }
            }
        }
        if (job.count && !admit_generated(c, job)) { job.count = 0; g_skip_held.fetch_add(1, std::memory_order_relaxed); }
        // A73: the schedule starts when the pictures EXIST, not when the game
        // presented. Generating takes the GPU a few milliseconds after the
        // game's present (6 ms at 3440x1440 for five pictures); anchoring at
        // the present made the first steps "late" before they could possibly
        // be shown and A71's late-drop rule then threw most pictures away
        // (session 13: 4,588 of 5,545 dropped). The whole sequence is shifted
        // by the smoothed generation time (steady, so the cadence stays even),
        // and never starts before the generate fence has actually passed.
        // Space real and generated frames across the measured interval.
        LARGE_INTEGER ready;
        QueryPerformanceCounter(&ready);
        if (job.count) card.Group(watched, ready.QuadPart, job.submitted, ticks_per_ms);
        else card.Skip();
        float lag_ms = static_cast<float>(1000.0 * static_cast<double>(ready.QuadPart - job.arrival) / static_cast<double>(c.qpc.QuadPart));
        { std::lock_guard<std::mutex> metrics(g_metrics_m);
          if (job.count) g_ready_ages.Add(lag_ms); else g_ready_ages = {}; }
        // A75 review: only a job picked up promptly measures generation time;
        // one that waited behind the previous job's presents measures queue
        // delay and would ratchet the anchor after any stall. Capped at one
        // frame interval.
        if (job.count && lag_ms >= 0.f && lag_ms <= job.frame_ms) {
            c.avail_ms = c.avail_ms > 0.f ? c.avail_ms * 0.9f + lag_ms * 0.1f : lag_ms;
        }
        if (c.avail_ms > job.frame_ms) c.avail_ms = job.frame_ms;
        // Variant fg/real-picture-keeps-its-slot: a frame whose generated pictures were skipped keeps its real
        // picture on the slot it had (eased away over a longer stop) instead of showing it half a frame early.
        UINT sync = job.sync, flags = job.flags;
        const bool synced = ApplyScreenSync(c.desc, sync, flags);
        const bool latest = synced && LatestFrame::Eligible(c.desc, job.fixed, job.count, job.sync, job.flags,
                                                             c.cap.state == 3) && c.queues_bound;
        // Fixed multiplier on a synced chain: the game is held so its groups fit the screen (0 clears it).
        na::latency::FrameGenGroupShown(latest ? job.count + 1 : 0u, latest ? c.display_hz.load() : 0.f);
        // Two buffers have no independent destination to overlap. Keep
        // copy, markers and Present together, then signal as a unit.
        // Only a spare physical buffer can use the early copy receipt.
        const bool spare = latest && c.desc.BufferCount >= 3;
        UINT64 last_read = 0;
        if (!spare) room.copies = {};
        if (!latest || c.stats.multiplier != job.count + 1) c.stats = {};
        if (latest) {
            job.frame_ms = LatestFrame::Period(job.frame_ms, (std::max)(job.work_ms, card.Current()));
            c.avail_ms = (std::min)(c.avail_ms, job.frame_ms);
        }
        const float held_before = c.real_slot.delay_ms;
        const float first_ms = c.real_slot.Anchor(job.count, job.frame_ms, c.avail_ms,
                                                  na::settings::Get().fg_real_slot.load(std::memory_order_relaxed));
        if (!job.count && first_ms > 0.f) g_real_slot_held.fetch_add(1, std::memory_order_relaxed);
        if (!job.count && held_before > 0.f && first_ms == 0.f) g_real_slot_ended.fetch_add(1, std::memory_order_relaxed);
        const LONGLONG ideal = job.arrival + static_cast<LONGLONG>(static_cast<double>(first_ms) * ticks_per_ms);
        const uint32_t steps = job.count + 1;
        const double interval_ms = static_cast<double>(job.frame_ms) / static_cast<double>(steps);
        const LONGLONG step = static_cast<LONGLONG>(interval_ms * ticks_per_ms + 0.5);
        LONGLONG anchor = (std::max)(ideal, ready.QuadPart);
        // No fixed-rate clamp. The worker can replace older candidates only
        // after waiting for all the GPU work of this group above. Real frames
        // only yield to a *newer completed* group, never to a queued promise.
        const auto gaps_before = refresh_gaps;
        unsigned generated_ok = 0, replaced = 0, busy = 0;
        bool newer_real = false, submitted = false;
        double submit_ms = 0, room_ms = 0, overslept_ms = 0;
        bool group_late = false, real_ok = false;
        const bool stale = synced && job.count && c.cap.state != 3 &&
                           !(latest && job.referee_resume) && newer_group_ready(c);
        if (synced && !stale && job.count) {
            if (ready.QuadPart >= retry_stats) {
                DXGI_FRAME_STATISTICS st{};
                const HRESULT sr = c.sc->GetFrameStatistics(&st);
                na::latency::ScreenStatistics(sr, st);
                real_stats_due = ready.QuadPart + c.qpc.QuadPart / 5;
                QueryPerformanceCounter(&ready);
                if (sr == S_OK && st.SyncQPCTime.QuadPart) {
                    display.Observe(ready.QuadPart, c.qpc.QuadPart, st.SyncQPCTime.QuadPart, st.SyncRefreshCount);
                    // Count intervals only between adjacent, distinct DXGI
                    // samples. Skipped IDs do not prove a visible gap.
                    if (st.PresentCount && st.PresentCount != last_displayed) {
                        ++observations;
                        if (last_displayed && st.PresentCount == last_displayed + 1 && st.PresentRefreshCount > last_refresh) {
                            ++consecutive;
                            if (st.PresentRefreshCount - last_refresh > 1) ++refresh_gaps;
                        }
                        last_displayed = st.PresentCount;
                        last_refresh = st.PresentRefreshCount;
                    }
                } else {
                    display = {};
                    last_displayed = 0;
                    retry_stats = ready.QuadPart + c.qpc.QuadPart / 4;
                }
            }
            anchor = pacer.Start(ideal, ready.QuadPart, step, steps);
            if (!report_clock || ready.QuadPart - report_clock >= c.qpc.QuadPart * 5) {
                report_clock = ready.QuadPart;
                na::eventlog::Emit("fg_clock", "locked=%u period_ms=%.3f earlier=%llu observed_changes=%llu adjacent=%llu multi_refresh=%llu",
                    display.stable >= 4 ? 1u : 0u, display.period / ticks_per_ms,
                    corrections, observations, consecutive, refresh_gaps);
            }
        } else {
            pacer = {};
            display = {};
            last_displayed = 0;
            // HUD vetoes, menus and other real-only jobs still use this
            // thread's swap chain. Keep measuring without reviving FG pacing.
            if ((synced || (job.sync && ScreenSync())) && ready.QuadPart >= retry_stats && ready.QuadPart >= real_stats_due) {
                DXGI_FRAME_STATISTICS st{};
                const HRESULT sr = c.sc->GetFrameStatistics(&st);
                na::latency::ScreenStatistics(sr, st);
                real_stats_due = ready.QuadPart + c.qpc.QuadPart / 5;
            }
        }
        if (stale) {
            if (latest) replaced = job.count;
            else g_generated_dropped.fetch_add(job.count, std::memory_order_relaxed);
            g_superseded.fetch_add(job.count, std::memory_order_relaxed);
        }
        for (uint32_t i = stale ? job.count : 0; i < steps; ++i) {
            bool newer = latest && !job.referee_resume && (stale || newer_group_ready(c));
            const LONGLONG planned = stale || newer ? ready.QuadPart : anchor + step * i;
            const LONGLONG target = display.Target(planned, ready.QuadPart, step, c.qpc.QuadPart);
            if (target != planned) ++corrections;
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            if (now.QuadPart < target) {
                wait_until(c, target, fine);
                QueryPerformanceCounter(&now);
                overslept_ms += double(now.QuadPart - target) / ticks_per_ms;
            }
            bool late = now.QuadPart > target + static_cast<LONGLONG>(2.0 * ticks_per_ms);
            if (late) { group_late = true; g_late.fetch_add(1, std::memory_order_relaxed); }
            bool room_now = true;
            if (latest && !newer) {
                const auto until = display.Target(planned + step, ready.QuadPart, step, c.qpc.QuadPart);
                const auto prior = now.QuadPart;
                room_now = room.Available(c, until);
                QueryPerformanceCounter(&now);
                if (!job.referee_resume && (!room_now || now.QuadPart >= until))
                    newer = newer_group_ready(c);
                // The next group may be finishing just after our estimate.
                // Keep its predecessor available instead of stacking a second
                // real copy behind a busy buffer. Bound the extra grace to
                // one production interval and wake as soon as the GPU retires.
                if (i == job.count && !job.referee_resume && !room_now && !newer) {
                    const LONGLONG limit = until + step * steps;
                    const LONGLONG slice = c.qpc.QuadPart / 1000;
                    while (now.QuadPart < limit && !room_now && !newer) {
                        room_now = room.Available(c, (std::min)(limit, now.QuadPart + slice));
                        QueryPerformanceCounter(&now);
                        newer = newer_group_ready(c);
                    }
                }
                room_ms += double(now.QuadPart - prior) / ticks_per_ms;
            }
            if (newer) {
                newer_real = true;
                replaced += job.count - i;
                g_superseded.fetch_add(job.count - i, std::memory_order_relaxed);
                if (job.picture.swapchain) {
                    na::referee::gpu::PresentResult(job.picture.swapchain, job.picture.ordinal, false);
                    if (job.picture_result) job.picture_result(job.picture, false);
                }
                break;
            }
            if (i < job.count) {
                if (!may_show_generated(c, job)) continue;
                // DO_NOT_WAIT in Present alone is too late: the preceding
                // CopyResource already queued a write to a scanout surface.
                // If the display queue is still busy, leave that buffer
                // untouched. The next image in this group is GPU complete.
                if (latest && !job.referee_resume && (!room_now || now.QuadPart >= planned + step)) {
                    ++replaced;
                    g_superseded.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                const double drop_after_ms = interval_ms > 4.0 ? interval_ms : 4.0;
                if (synced ? (!latest && FramePacer::Superseded(now.QuadPart, planned, step)) :
                             now.QuadPart > target + static_cast<LONGLONG>(drop_after_ms * ticks_per_ms)) {
                    if (synced) g_superseded.fetch_add(1, std::memory_order_relaxed);
                    g_generated_dropped.fetch_add(1, std::memory_order_relaxed);
                    if (c.cap.jobs_seen) if (CaptureShot* shot = capture_shot(c, "generated", job.frame_id)) { shot->buffer.Reset(); shot->hr = DXGI_ERROR_WAS_STILL_DRAWING; }
                    continue;
                }
                CaptureShot* shot = c.cap.jobs_seen ? capture_shot(c, "generated", job.frame_id) : nullptr;
                bool confirmed = false;
                submitted = true;
                HRESULT ghr = present_texture(c, pq, s.interp[i].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, s.alloc_present[i].Get(),
                                              sync, flags, true, job.slot*kQueriesPerSlot+2+i, -1,
                                              shot, nullptr, nullptr, nullptr, &job, i + 1, &confirmed, spare ? &last_read : nullptr,
                                              spare ? &room.copies : nullptr);
                if (latest) {
                    LARGE_INTEGER end; QueryPerformanceCounter(&end);
                    submit_ms += double(end.QuadPart - now.QuadPart) / ticks_per_ms;
                    if (ghr == DXGI_ERROR_WAS_STILL_DRAWING) ++busy;
                    // The real picture gets its post-Present receipt in
                    // release_slot. Intermediates need one before the next copy.
                    if (!spare) signal_display(c, pq);
                }
                if (confirmed) {
                    ++generated_ok;
                    auto start = job.activation;
                    if (start && c.activation.compare_exchange_strong(start, 0)) {
                        LARGE_INTEGER stamp; QueryPerformanceCounter(&stamp);
                        na::eventlog::Emit("fg_activation", "api=%s actual_x=%u first_accepted_ms=%.2f",
                            job.picture.native11 ? "dx11" : "dx12", job.count + 1,
                            double(stamp.QuadPart - start) / ticks_per_ms);
                    }
                }
                if (SUCCEEDED(ghr) || ghr==DXGI_ERROR_WAS_STILL_DRAWING) s.copied_mask |= 1u<<i;
                if (FAILED(ghr)) { g_generated_dropped.fetch_add(1, std::memory_order_relaxed); if (g_live.load(std::memory_order_relaxed)) { char d[64]; snprintf(d, sizeof d, "Present returned 0x%08X", static_cast<unsigned>(ghr)); live_first("generated picture presented", false, d); } }
                else if (ghr == S_OK) {
                    if (finish_generated_resume(c, job.referee_resume, true)) job.referee_resume = 0;
                    g_generated_shown.fetch_add(1, std::memory_order_relaxed);
                    if (g_live.load(std::memory_order_relaxed)) live_first("generated picture presented", true, nullptr);
                }
            } else {
                CaptureShot* shot = capture_shot(c, c.cap.jobs_seen ? "next-real" : "previous-real", job.frame_id);
                submitted = true;
                HRESULT rhr=present_texture(c, pq, s.real_copy.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, s.alloc_present[i].Get(),
                                sync, flags, latest, job.slot*kQueriesPerSlot+2+i, -1, shot,
                                &job.picture, job.picture_result, nullptr, &job, 0, &real_ok, spare ? &last_read : nullptr,
                                spare ? &room.copies : nullptr);
                if (latest) {
                    LARGE_INTEGER end; QueryPerformanceCounter(&end);
                    submit_ms += double(end.QuadPart - now.QuadPart) / ticks_per_ms;
                    if (rhr == DXGI_ERROR_WAS_STILL_DRAWING) ++busy;
                }
                if (SUCCEEDED(rhr) || rhr == DXGI_ERROR_WAS_STILL_DRAWING) s.copied_mask |= 1u<<i;
            }
        }
        na::latency::PacerPresented(job.reflex, generated_ok, group_late || stale || gaps_before != refresh_gaps, replaced);
        finish_generated_resume(c, job.referee_resume, false);
        if (c.cap.state == 3 && ++c.cap.jobs_seen > c.cap.triples) capture_write(c);
        watch_screen(c, job.count != 0, synced);
        LARGE_INTEGER finished; QueryPerformanceCounter(&finished);
        { std::lock_guard<std::mutex> metrics(g_metrics_m); g_real_ages.Add(static_cast<float>(1000.0 * static_cast<double>(finished.QuadPart - job.arrival) / static_cast<double>(c.qpc.QuadPart))); }
        // Separate completed offscreen production from accepted DXGI
        // handoffs. Neither counter is a claim about physical scanout.
        if (latest) {
            auto& stat = c.stats;
            stat.multiplier = steps;
            if (!stat.since) stat.since = job.arrival;
            ++stat.groups;
            stat.generated += job.count;
            stat.accepted += generated_ok;
            stat.reals += real_ok ? 1u : 0u;
            stat.replaced += replaced + (newer_real ? 1u : 0u);
            stat.busy += busy;
            stat.late += group_late ? 1u : 0u;
            stat.wait_ms += job.slot_wait_ms;
            stat.gpu_ms += job.gpu_reuse_ms;
            stat.work_ms += job.work_ms;
            stat.submit_ms += submit_ms;
            stat.room_ms += room_ms;
            stat.overslept_ms += overslept_ms;
            const auto elapsed = finished.QuadPart - stat.since;
            if (elapsed >= c.qpc.QuadPart * 2) {
                const double seconds = double(elapsed) / double(c.qpc.QuadPart);
                const double n = static_cast<double>(stat.groups);
                na::eventlog::Emit("fg_fast_sync", "api=%s real_fps=%.1f produced_fps=%.1f accepted_fps=%.1f replaced=%llu busy=%llu late=%llu "
                    "work_ms=%.2f slot_cpu_ms=%.2f slot_gpu_ms=%.2f room_ms=%.2f handoff_ms=%.2f sync=%u flags=0x%X independent_copies=%llu overslept_ms=%.2f",
                    job.picture.native11 ? "dx11" : "dx12", n / seconds, (n + double(stat.generated)) / seconds,
                    double(stat.reals + stat.accepted) / seconds, stat.replaced, stat.busy, stat.late,
                    stat.work_ms / n, (stat.wait_ms - stat.gpu_ms) / n, stat.gpu_ms / n,
                    stat.room_ms / n, stat.submit_ms / n, sync, flags | static_cast<UINT>(DXGI_PRESENT_DO_NOT_WAIT), stat.independent, stat.overslept_ms / n);
                stat = {};
                stat.since = finished.QuadPart;
            }
        }
        release_slot(c, s, pq, latest && newer_real && !submitted, last_read);
        {
            std::lock_guard<std::mutex> lock(c.jm);
            ++c.job_r;
            --c.backlog;
        }
        c.jcv.notify_all();
    }
    timeEndPeriod(1);
    return 0;
}

void read_timing_locked(Chain& c, Slot& s, uint32_t slot_index)
{
    UINT64 gf = s.gen_fence.load(std::memory_order_acquire);
    if (!gf || c.fence->GetCompletedValue() < gf) return;
    UINT64 freq = 0;
    if (!c.queue || FAILED(c.queue->GetTimestampFrequency(&freq)) || !freq) return;
    void* m = nullptr;
    const SIZE_T offset=static_cast<SIZE_T>(slot_index)*kQueriesPerSlot*sizeof(UINT64);
    D3D12_RANGE rr{offset, offset+kQueriesPerSlot*sizeof(UINT64)};
    if (FAILED(c.query_readback->Map(0, &rr, &m))) return;
    UINT64 st[kQueriesPerSlot]{};
    std::memcpy(st, static_cast<uint8_t*>(m) + offset, sizeof(st));
    D3D12_RANGE none{0, 0};
    c.query_readback->Unmap(0, &none);
    if (void* shown = nullptr; SUCCEEDED(c.shown_readback->Map(0, &rr, &shown))) {
        std::memcpy(st + 2, static_cast<uint8_t*>(shown) + offset + 2 * sizeof(UINT64), kPresentsPerSlot * sizeof(UINT64));
        c.shown_readback->Unmap(0, &none);
    } else std::memset(st + 2, 0, kPresentsPerSlot * sizeof(UINT64));
    if (st[1] > st[0] && st[0]) {
        float ms = 1000.f * static_cast<float>(st[1] - st[0]) / static_cast<float>(freq);
        g_fg_ms.store(ms);
        float avg = g_fg_avg_ms.load();
        g_fg_avg_ms.store(avg > 0 ? avg * 0.9f + ms * 0.1f : ms);
    }
    if (s.live_split) { // live x2: real-frame copy | HUD-free copy | evaluate | steadying | HUD paste
        const UINT64 a = st[0], b = st[kLiveQuery], h = st[kLiveQuery + 1], e = st[kLiveQuery + 2], d = st[kLiveQuery + 3], z = st[1];
        const auto ms = [&](UINT64 from, UINT64 to) { return to >= from && from ? 1000.f * float(to - from) / float(freq) : -1.f; };
        if (const float v = ms(a, b); v >= 0.f) g_t_copy.add(v);
        if (s.hudfree_used) {
            if (const float v = ms(b, h); v >= 0.f) g_t_hudcopy.add(v);
            if (const float v = ms(h, e); v >= 0.f) g_t_eval.add(v);
            if (const float v = ms(d, z); v >= 0.f) g_t_paste.add(v);
        }
        if (s.steady_ran) {
            if (const float v = ms(e, d); v >= 0.f) g_t_steady.add(v);
            uint32_t changed = 0;
            if (g_steady.ReadChanged(s.steady_page, &changed)) {
                g_steady_changed.fetch_add(changed, std::memory_order_relaxed);
                g_steady_counted.fetch_add(s.steady_pixels, std::memory_order_relaxed);
            }
            s.steady_ran = false;
        }
        s.live_split = false;
    }
    // GPU timestamps are independent of CPU Present cadence. No diagnostic
    // waits: the caller already retired this slot before allocator reuse.
    UINT64 previous=st[1]; bool first=true;
    UINT64 pfreq=0,ggpu=0,gcpu=0,pgpu=0,pcpu=0;
    auto pq=display_queue(c);
    const bool calibrated=pq && SUCCEEDED(pq->GetTimestampFrequency(&pfreq)) && pfreq &&
        SUCCEEDED(c.queue->GetClockCalibration(&ggpu,&gcpu)) && SUCCEEDED(pq->GetClockCalibration(&pgpu,&pcpu));
    std::lock_guard<std::mutex> metrics(g_metrics_m);
    for(UINT i=0;i<kPresentsPerSlot;++i) if(s.copied_mask & (1u<<i)) {
        const auto end=st[2+i];
        if(previous && calibrated) {
            if(first) {
                const double generated=double(gcpu)/c.qpc.QuadPart+(double(previous)-double(ggpu))/freq;
                const double copied=double(pcpu)/c.qpc.QuadPart+(double(end)-double(pgpu))/pfreq;
                g_gpu_first_copy.Add(float(1000.0*(copied-generated)));
            } else if(end>=previous) g_gpu_copy_interval.Add(float(1000.0*double(end-previous)/pfreq));
        }
        previous=end; first=false;
    }
    s.copied_mask=0;
    s.gen_fence.store(0, std::memory_order_release);
}

bool stop_thread(Chain& c, uint32_t timeout_ms)
{
    if (!c.thread) return true;
    {
        std::lock_guard<std::mutex> lock(c.jm);
        c.stop = true;
    }
    c.jcv.notify_all();
    if (WaitForSingleObject(c.thread, timeout_ms) != WAIT_OBJECT_0) return false;
    CloseHandle(c.thread);
    c.thread = nullptr;
    return true;
}

} // namespace

void SetOriginals(const Originals& o) { g_orig = o; }
bool OwnsQueue(ID3D12CommandQueue* q) {
    if(!q) return false;
    for(auto& p:g_private_queues) if(p.load(std::memory_order_acquire)==q) return true;
    return false;
}
void SetEnabled(bool enabled) { g_enabled.store(enabled, std::memory_order_release); }
void SetLiveFrameGeneration(bool on) { g_live.store(on, std::memory_order_release); }
bool LiveFrameGeneration() { return g_live.load(std::memory_order_acquire); }
void SetHudFreeProvider(HudFreeFn fn) {
    if (g_hudfree_fn.exchange(fn, std::memory_order_acq_rel) != fn) NoteHudRelearn();
}
void SetPictureOver(PictureOverFn fn) { g_picture_over_fn.store(fn, std::memory_order_release); }
void PictureOver() { if (const PictureOverFn fn = g_picture_over_fn.load(std::memory_order_acquire)) fn(); }
void SetHudCoverJudge(HudCoverFn fn) {
    if (g_hudcover_fn.exchange(fn, std::memory_order_acq_rel) != fn) NoteHudRelearn();
}

// ---- Neural Rendering on the HUD-free picture (both APIs) -------------------------------------
namespace {
// One measurement of what lies over the picture without the interface, handed to the shared judge. A layer that drew the
// world anew (a pause menu's blur) is said first: the judge then looks for a copy point past it at once, as for the smaller
// window (fg/small_hud.hpp).
struct HudSample {
    uint32_t hits = 0, there = 0, lost = 0;
    bool Read(const na::fg::HudPaste& paste) { return paste.ReadCoverage(hits, nullptr, &there, &lost); }
    bool WorldRemade() const
    {
        return na::see_through::RemakesTheWorld(hits, there, lost, na::fg::HudPaste::kCoverageSamples,
                                                na::fglive::CoverLimit(.5f, na::referee::belief::InterfaceShare()));
    }
};
uint32_t judge_sample(HudCoverFn judge, const HudSample& s)
{
    if (s.WorldRemade()) NoteHudWorldRemade();
    return judge(s.hits, na::fg::HudPaste::kCoverageSamples, 1);
}

// Neural Rendering's settled interface is measured on the card all the time (one small dispatch), but the judge hears only
// of the looks the Referee allows it, about one a second, as before: with every one of them each short flash would switch
// the effect's scope. Told at once is what cannot wait: a layer that drew the world anew, the first few measurements at a
// new copy point, and an interface that has become much smaller (the pause is over).
struct HudSampleGate {
    static constexpr uint32_t kFew = 4;
    uint64_t epoch = UINT64_MAX;
    uint32_t told = 0, more = 0;
    bool Tell(const HudSample& s, uint64_t at, bool looked)
    {
        if (at != epoch) { epoch = at; more = kFew; }
        else if (s.hits * 2 < told) more = kFew;
        if (!looked && !more && !s.WorldRemade()) return false;
        if (more) --more;
        told = s.hits;
        return true;
    }
};

struct NrSplit {
    std::mutex m;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Resource> n;   // the HUD-free picture Neural Rendering works on (COMMON at rest)
    ComPtr<ID3D12Resource> out; // that picture with the interface put back (UNORDERED_ACCESS at rest; only with Frame Generation)
    UINT w = 0, h = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    static constexpr uint32_t kRing = 8; // two short lists a frame
    ComPtr<ID3D12CommandAllocator> alloc[kRing];
    UINT64 alloc_fence[kRing] = {};
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    UINT64 fence_next = 1;
    uint32_t ring = 0, page = 0;
    ComPtr<ID3D12CommandQueue> queue;
    bool signal_failed = false;
    UINT64 coverage_fence = 0;
    std::atomic<bool> coverage_valid{false}; // for the copy point it was taken at, whichever of the game's pictures that was
    uint64_t coverage_epoch = 0;
    uint32_t coverage_encoding = 0;
    bool coverage_looked = false; // the sample in flight is one of the looks the Referee allowed
    HudSampleGate gate;
    bool judges_hud = false;
    na::fg::HudPaste paste; // its own descriptor pages: never shares one with Frame Generation's paste in flight
    bool paste_tried = false;
    uint64_t frames = 0;
    struct Old { ComPtr<ID3D12Resource> r; uint64_t until; };
    std::vector<Old> retired; // textures replaced after a size change: kept until the lists that used them are long done
    // This frame's HUD-free picture, taken from the one-shot provider here and handed to Frame Generation.
    bool taken = false;
    ID3D12Resource* frame = nullptr;
    ComPtr<ID3D12Resource> hf;
    D3D12_RESOURCE_STATES hf_state = D3D12_RESOURCE_STATE_COMMON;
    char why[112] = "";
    // The smaller window with Frame Generation off: the upscaler's full-size picture without the interface, written
    // into this texture of ours for one frame at a time (NON_PIXEL_SHADER_RESOURCE at rest). With Frame Generation
    // on, the presenter's own per-frame texture is used instead and gets the processed picture back.
    ComPtr<ID3D12Resource> small_hf;
    int scope_kind = -1;
    char scope[200] = "";
    // How often each outcome happened (question: does Neural Rendering miss frames, and why?). Logged every
    // kLogEvery frames while it is on, and whenever the reason of a missed frame changes.
    static constexpr uint64_t kLogEvery = 600;
    uint64_t n_processed = 0, n_missed = 0, n_whole = 0, n_waiting = 0, n_not_shown = 0, logged_at = 0;
    uint64_t run_missed = 0, longest_missed_run = 0; // missed frames in a row (each shows the unprocessed picture)
    char miss_why[96] = "";
};
NrSplit g_nr;
// The smaller window (render-small): set by the presenter around the full-size step of the frame being presented, on
// its thread. Neural Rendering then works on the upscaler's full-size picture without the interface (`hf`, null when
// the upscaler could not keep the interface apart) instead of the game's own, which is the size drawn. `fg`: that
// picture is Frame Generation's input for this frame, so the processed picture is written back into it.
thread_local bool t_nr_small = false, t_nr_small_fg = false;
thread_local ID3D12Resource* t_nr_small_hf = nullptr;
thread_local ID3D12Resource* t_nr_small_proof = nullptr;
thread_local bool t_nr_small_refused = false;

// The texture the upscaler writes its picture without the interface into while only Neural Rendering wants it.
ID3D12Resource* nr_small_target(ID3D12Resource* like)
{
    NrSplit& g = g_nr;
    std::lock_guard<std::mutex> lock(g.m);
    const D3D12_RESOURCE_DESC want = like->GetDesc();
    if (g.small_hf) {
        const D3D12_RESOURCE_DESC have = g.small_hf->GetDesc();
        if (have.Width == want.Width && have.Height == want.Height && have.Format == want.Format) return g.small_hf.Get();
        g.retired.push_back({g.small_hf, g.frames + 64});
        g.small_hf.Reset();
    }
    ComPtr<ID3D12Device> device;
    if (FAILED(like->GetDevice(IID_PPV_ARGS(&device)))) return nullptr;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = want.Width; d.Height = want.Height; d.DepthOrArraySize = 1; d.MipLevels = 1; d.Format = want.Format; d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                                               IID_PPV_ARGS(&g.small_hf)))) return nullptr;
    na::eventlog::Emit("nr_scope", "smaller window: picture without the interface made for Neural Rendering: %llux%u",
                       static_cast<unsigned long long>(want.Width), want.Height);
    return g.small_hf.Get();
}

// One line with every outcome's count; `force` when a missed frame's reason changed.
void nr_split_log(NrSplit& g, bool force)
{
    if (!force && g.frames - g.logged_at < NrSplit::kLogEvery) return;
    g.logged_at = g.frames;
    const na::nr::Stats st = na::nr::GetStats();
    na::eventlog::Emit("nr_split",
        "frames=%llu processed=%llu missed=%llu longest_missed_run=%llu whole_picture=%llu waiting=%llu not_shown=%llu last_miss=\"%s\" "
        "nr{active=%u evaluates=%llu skipped=%llu inputs_seen=%llu missing_inputs=%llu busy_slots=%llu cross_queue_waits=%llu gpu=%llu/%llu avg_ms=%.2f restarts=%llu why=\"%s\" reason=\"%s\"}",
        static_cast<unsigned long long>(g.frames), static_cast<unsigned long long>(g.n_processed), static_cast<unsigned long long>(g.n_missed),
        static_cast<unsigned long long>(g.longest_missed_run), static_cast<unsigned long long>(g.n_whole), static_cast<unsigned long long>(g.n_waiting),
        static_cast<unsigned long long>(g.n_not_shown), g.miss_why, st.active, static_cast<unsigned long long>(st.evaluates),
        static_cast<unsigned long long>(st.skipped), static_cast<unsigned long long>(st.inputs_seen), static_cast<unsigned long long>(st.missing_inputs),
        static_cast<unsigned long long>(st.busy_slots), static_cast<unsigned long long>(st.cross_queue_waits),
        static_cast<unsigned long long>(st.gpu_completed), static_cast<unsigned long long>(st.gpu_submitted), st.avg_ms,
        static_cast<unsigned long long>(st.restarts), st.restart_reasons, st.reason);
}

DXGI_FORMAT plain_format(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return f;
    }
}

// Says once per change what Neural Rendering works on (log: WHY, not just THAT).
void nr_scope(NrSplit& g, int kind, const char* text, const char* detail)
{
    char line[200];
    snprintf(line, sizeof line, "%s%s%s", text, detail && *detail ? ": " : "", detail && *detail ? detail : "");
    if (g.scope_kind == kind && !strcmp(g.scope, line)) return;
    g.scope_kind = kind;
    strncpy_s(g.scope, line, _TRUNCATE);
    na::eventlog::Emit("nr_scope", "%s", line);
}

// Neural Rendering on this picture; false when it left it as the game drew it. That is counted with its own reason on
// every route (the interface kept apart or the whole picture), because a missed frame between processed ones shows as a flicker.
bool nr_run(NrSplit& g, ID3D12CommandQueue* queue, ID3D12Resource* picture, DXGI_COLOR_SPACE_TYPE cs, na::nr::GameFrame game_frame, bool hud_apart = false)
{
    const uint64_t before = na::nr::Evaluates();
    na::nr::OnPresent(queue, picture, cs, game_frame, hud_apart);
    if (na::nr::Evaluates() != before) { g.run_missed = 0; return true; }
    ++g.n_missed;
    if (++g.run_missed > g.longest_missed_run) g.longest_missed_run = g.run_missed;
    const na::nr::Stats stats = na::nr::GetStats();
    const bool changed = strcmp(g.miss_why, stats.reason) != 0;
    strncpy_s(g.miss_why, stats.reason, _TRUNCATE);
    nr_split_log(g, changed);
    return false;
}

// Null when the split can run on this frame; otherwise the plain reason it cannot.
const char* nr_split_prepare(NrSplit& g, ID3D12CommandQueue* queue, ID3D12Resource* frame, ID3D12Resource* hf, bool keep)
{
    const D3D12_RESOURCE_DESC fd = frame->GetDesc(), hd = hf->GetDesc();
    if (hd.Width != fd.Width || hd.Height != fd.Height) return "the picture without the interface has another size than the shown picture";
    if (plain_format(hd.Format) != plain_format(fd.Format)) return "the picture without the interface is stored in another format than the shown picture";
    if ((fd.Flags | hd.Flags) & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) return "this game's pictures cannot be read by the paste pass";
    if (fd.SampleDesc.Count != 1 || hd.SampleDesc.Count != 1) return "the pictures are multisampled";
    ComPtr<ID3D12Device> device;
    if (FAILED(frame->GetDevice(IID_PPV_ARGS(&device)))) return "the graphics device could not be read";
    if (g.queue && g.queue.Get() != queue && g.fence && SUCCEEDED(g.device->GetDeviceRemovedReason()) &&
        (g.signal_failed || g.fence->GetCompletedValue() < g.fence_next - 1))
        return "the previous picture queue is still in use";
    if (g.queue.Get() != queue) g.coverage_valid = false;
    g.queue = queue;
    if (g.device.Get() != device.Get()) { // a new device: nothing of the old one is used again
        g.n.Reset(); g.out.Reset(); g.list.Reset(); g.fence.Reset(); g.retired.clear();
        for (auto& a : g.alloc) a.Reset();
        for (auto& v : g.alloc_fence) v = 0;
        g.paste = na::fg::HudPaste{};
        g.paste_tried = false;
        g.fence_next = 1;
        g.coverage_fence = 0;
        g.signal_failed = false;
        g.device = device;
    }
    if (g.signal_failed) return "the graphics card could not confirm the working picture";
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{};
    fs.Format = plain_format(fd.Format);
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof fs)) || !(fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))
        return "this picture format allows no shader writes";
    if (!g.fence) {
        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence)))) return "the graphics card refused a small set-up object";
        for (auto& a : g.alloc)
            if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) { g.fence.Reset(); return "the graphics card refused a small set-up object"; }
        if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.alloc[0].Get(), nullptr, IID_PPV_ARGS(&g.list)))) { g.fence.Reset(); return "the graphics card refused a small set-up object"; }
        g.list->Close();
    }
    if (!g.paste_tried && !na::fg::HudPaste::Prepared(device.Get())) return "the paste pass is being made";
    if (!g.paste_tried) { g.paste_tried = true; g.paste.Init(device.Get(), true); }
    if (!g.paste.Ready()) return "the paste pass could not be built";
    const UINT w = static_cast<UINT>(fd.Width), h = fd.Height;
    const DXGI_FORMAT fmt = plain_format(fd.Format);
    if (!g.n || g.w != w || g.h != h || g.format != fmt) {
        g.coverage_valid = false;
        if (g.n) g.retired.push_back({g.n, g.frames + 64});
        if (g.out) g.retired.push_back({g.out, g.frames + 64});
        g.n.Reset(); g.out.Reset();
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1; d.Format = fmt; d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g.n)))) return "not enough video memory for Neural Rendering's working picture";
        g.w = w; g.h = h; g.format = fmt;
        na::eventlog::Emit("nr_scope", "working picture made: %ux%u", w, h);
    }
    if (keep && !g.out) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d = g.n->GetDesc();
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&g.out)))) return "not enough video memory for Neural Rendering's second working picture";
    }
    if (!keep && g.out) { g.retired.push_back({g.out, g.frames + 64}); g.out.Reset(); } // Frame Generation is off: its extra picture is given back
    return nullptr;
}

ID3D12GraphicsCommandList* nr_split_begin(NrSplit& g, bool may_wait = true)
{
    const uint32_t i = g.ring;
    if (g.fence->GetCompletedValue() < g.alloc_fence[i]) {
        // This runs on the game's thread inside Present. The wait used to have no end (a null event
        // blocks until the fence passes): a graphics card several frames behind stalled the game, and
        // a stuck queue froze it. Give the list a few milliseconds; past that the caller goes on
        // without it for this frame and says so.
        if (!may_wait) return nullptr;
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(4);
        for (;;) {
            const UINT64 done = g.fence->GetCompletedValue();
            if (done == UINT64_MAX) return nullptr;
            if (done >= g.alloc_fence[i]) break;
            if (std::chrono::steady_clock::now() >= until) return nullptr;
            SwitchToThread();
        }
    }
    if (FAILED(g.alloc[i]->Reset()) || FAILED(g.list->Reset(g.alloc[i].Get(), nullptr))) return nullptr;
    g.ring = (i + 1) % NrSplit::kRing;
    return g.list.Get();
}

bool nr_split_submit(NrSplit& g, ID3D12CommandQueue* queue)
{
    if (FAILED(g.list->Close())) return false;
    ID3D12CommandList* lists[] = {g.list.Get()};
    if (g_orig.execute) g_orig.execute(queue, 1, lists); // our own copies: never seen as the game's work
    else queue->ExecuteCommandLists(1, lists);
    if (FAILED(queue->Signal(g.fence.Get(), g.fence_next))) { g.signal_failed = true; return false; }
    g.alloc_fence[(g.ring + NrSplit::kRing - 1) % NrSplit::kRing] = g.fence_next++;
    return true;
}

void nr_hold_split(NrSplit& g, const char* why)
{
    g.hf.Reset(); // Frame Generation must not use this trial picture either.
    strncpy_s(g.why, why, _TRUNCATE);
    nr_scope(g, 4, "Neural Rendering is waiting for the game's interface", why);
    na::nr::NoteWaiting(why);
    ++g.n_waiting;
    nr_split_log(g, false);
}
} // namespace

void NrScope(char* out, size_t capacity)
{
    if (!out || !capacity) return;
    std::lock_guard<std::mutex> lock(g_nr.m);
    strncpy_s(out, capacity, g_nr.scope, _TRUNCATE);
}

ID3D12Resource* NrHandoffForTests(D3D12_RESOURCE_STATES* state)
{
    std::lock_guard<std::mutex> lock(g_nr.m);
    if (!g_nr.taken) return nullptr;
    if (state) *state = g_nr.hf_state;
    return g_nr.hf.Get();
}

void NeuralRendering(ID3D12CommandQueue* queue, ID3D12Resource* frame, DXGI_COLOR_SPACE_TYPE cs, na::nr::GameFrame game_frame)
{
    const na::settings::Settings& st = na::settings::Get();
    const HudFreeFn provider = g_hudfree_fn.load(std::memory_order_acquire);
    const bool small_window = t_nr_small; // the smaller window: `frame` is the full-size picture after the upscale
    if (!queue || !frame || (!provider && !small_window) || !na::nr::Requested(st) || !na::settings::EffectsReady() || !na::nr::HasRuntime() ||
        dlss::NvidiaProductsHeld()) { // FSR 3.1 in use or DLSS <-> FSR 3.1 being switched: Neural Rendering counts as off
        g_nr.coverage_valid.store(false, std::memory_order_relaxed);
        na::nr::OnPresent(queue, frame, cs, game_frame); // off, not ready, or a game without our HUD-free picture: as before
        return;
    }
    NrSplit& g = g_nr;
    std::lock_guard<std::mutex> lock(g.m);
    ++g.frames;
    while (!g.retired.empty() && g.retired.front().until <= g.frames) g.retired.erase(g.retired.begin());
    const char* why = nullptr;
    D3D12_RESOURCE_STATES hf_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    ID3D12Resource* hf = nullptr;
    if (small_window) {
        // The game's own picture without the interface is the size drawn and the upscaler has used it: the full-size
        // one it made is this frame's. Frame Generation reads that one itself, so nothing is handed over here.
        hf = t_nr_small_hf;
        hf_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        if (!hf) why = "the interface could not be kept apart from the picture in the upscale at this level";
        g.taken = false;
        g.frame = nullptr;
        g.hf.Reset();
    } else {
        hf = provider(&why, &hf_state); // one-shot: Frame Generation reads it from here afterwards
        g.taken = true;
        g.frame = frame;
        g.hf = hf;
        g.hf_state = hf_state;
    }
    g.judges_hud = false;
    strncpy_s(g.why, why ? why : "", _TRUNCATE);
    const bool fg_wanted = small_window ? t_nr_small_fg && hf
                                 : g_live.load(std::memory_order_acquire) && st.fg_enabled.load(std::memory_order_relaxed) != 0;
    // The smaller window's upscaler has asked the copy point's judge already, and
    // native layers supply their own GPU proof. Otherwise ask before either effect.
    const HudCoverFn judge = !small_window && hf ? g_hudcover_fn.load(std::memory_order_acquire) : nullptr;
    const char* cannot = hf ? nr_split_prepare(g, queue, frame, hf, fg_wanted) : (why && *why ? why : "the picture without the interface is not ready");
    if (cannot) {
        g.coverage_valid = false;
        if ((small_window && (t_nr_small_refused || t_nr_small_proof)) ||
            (hf && judge && judge(0, 0, 0) != na::fglive::kCoverShow)) {
            nr_hold_split(g, cannot);
            return;
        }
        if (hf && fg_wanted) {
            // Frame Generation will use this HUD-free picture; processing only the shown picture would make the
            // whole picture look like interface to it.
            nr_scope(g, 2, "Neural Rendering waits while Frame Generation is on", cannot);
            na::nr::NoteWaiting("Neural Rendering waits while Frame Generation is on: the picture without the interface cannot be used for it.");
            ++g.n_waiting;
            nr_split_log(g, false);
            return;
        }
        nr_scope(g, 1, "Neural Rendering works on the whole picture, interface included", cannot);
        if (!nr_run(g, queue, frame, cs, game_frame)) return;
        ++g.n_whole;
        nr_split_log(g, false);
        return;
    }
    const bool hdr = na::color::IsHdr(na::color::Classify(frame->GetDesc().Format, cs));
    const uint32_t encoding = na::color::ShaderMode(na::color::ForStoredPicture(g.format, hdr));
    const uint64_t epoch = g_hud_epoch.load(std::memory_order_relaxed);
    const uint64_t completed = g.fence->GetCompletedValue();
    if (completed == UINT64_MAX) { nr_hold_split(g, "GPU completion is unavailable"); return; }
    bool consumed = false;
    uint32_t decision = na::fglive::kCoverShow;
    if (g.coverage_fence && completed >= g.coverage_fence) {
        g.coverage_fence = 0;
        HudSample sample;
        if (judge && g.coverage_valid && epoch == g.coverage_epoch &&
            encoding == g.coverage_encoding && sample.Read(g.paste) && g.gate.Tell(sample, epoch, g.coverage_looked)) {
            decision = judge_sample(judge, sample);
            consumed = true;
        }
    }
    if (judge && !consumed) decision = judge(0, 0, 0); // ask for the current split without adding an observation
    g.judges_hud = judge != nullptr;
    const bool hold = decision != na::fglive::kCoverShow;

    // The previous readback retired. During search re-arm immediately unless the
    // judge moved the copy point after this frame was recorded.
    const bool repeat = (decision == na::fglive::kCoverHold || decision == na::fglive::kCoverLeak) && epoch == g_hud_epoch.load(std::memory_order_relaxed);
    const bool measure = judge && !g.coverage_fence && (!consumed || repeat) && decision != na::fglive::kCoverDropped;
    const bool looked = measure && na::referee_ledger::MayLook(!hold);
    const char* finding = "Finding where the game's interface begins.";
    // Until the interface's place is known (or if it never is), the effect works on the whole picture, as in games whose
    // interface cannot be kept apart: a player who switched it on sees it at once and keeps it. Frame Generation makes no
    // pictures from this frame (no picture without the interface is handed on).
    const auto whole_meanwhile = [&](const char* why_whole) {
        g.hf.Reset();
        strncpy_s(g.why, why_whole, _TRUNCATE);
        nr_scope(g, 6, "Neural Rendering works on the whole picture, interface included, until the interface is found", nullptr);
        if (!nr_run(g, queue, frame, cs, game_frame)) return;
        ++g.n_whole;
        nr_split_log(g, false);
    };
    if (hold && !measure) { whole_meanwhile(finding); return; }
    ID3D12GraphicsCommandList* l = nr_split_begin(g, !hold);
    if (!l && hold) { whole_meanwhile(finding); return; }
    if (!l) { nr_hold_split(g, "The working command buffer is busy."); return; }
    auto remember_sample = [&] {
        g.coverage_fence = g.fence_next - 1;
        g.coverage_valid = true;
        g.coverage_epoch = epoch;
        g.coverage_encoding = encoding;
        g.coverage_looked = looked;
    };
    // The upscale already leaves the HUD-free picture shader-readable. A transition
    // to the same state invalidates the entire command list, including the HUD paste.
    constexpr auto readable = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const UINT read_count = hf_state == readable ? 1u : 2u;
    D3D12_RESOURCE_BARRIER read[] = {transition(frame, D3D12_RESOURCE_STATE_PRESENT, readable),
                                     transition(hf, hf_state, readable)};
    if (hold) {
        l->ResourceBarrier(read_count, read);
        const bool recorded = g.paste.MeasureCoverage(l, frame, hf, g.w, g.h, g.format, encoding);
        for (auto& barrier : read) std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        l->ResourceBarrier(read_count, read);
        const bool submitted = nr_split_submit(g, queue);
        if (submitted && recorded) remember_sample();
        whole_meanwhile(submitted && recorded ? finding : "The interface comparison is unavailable."); // measured first, on this same queue
        return;
    }
    // A native layer with a proof of its own is not measured against the picture; every other separation is, on the card, in
    // this very picture: where a layer drew the world anew (the first pictures of a pause, before the judge has heard of it),
    // the effect works on the whole drawn picture, as it does while the copy point past that layer is looked for.
    const auto paste = [&](ID3D12Resource* onto, na::fg::HudPaste::Layer layer) {
        const bool done = g.paste.Record(l, onto, frame, hf, g.w, g.h, g.format, g.page, encoding, layer);
        g.page = (g.page + 1) % na::fg::HudPaste::kPages;
        return done;
    };
    using Layer = na::fg::HudPaste::Layer;
    const bool proven_apart = small_window && t_nr_small_proof;
    // Only a qualified split reaches the model or the handoff to Frame Generation.
    {
        D3D12_RESOURCE_BARRIER pre[2] = {transition(hf, hf_state, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                         transition(g.n.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)};
        l->ResourceBarrier(2, pre);
        l->CopyResource(g.n.Get(), hf);
        D3D12_RESOURCE_BARRIER post[2] = {transition(hf, D3D12_RESOURCE_STATE_COPY_SOURCE, hf_state),
                                          transition(g.n.Get(), D3D12_RESOURCE_STATE_COPY_DEST, proven_apart ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
        l->ResourceBarrier(2, post);
        if (!proven_apart) {
            l->ResourceBarrier(read_count, read);
            paste(g.n.Get(), Layer::Whole);
            D3D12_RESOURCE_BARRIER back[] = {transition(g.n.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
                                             transition(frame, readable, D3D12_RESOURCE_STATE_PRESENT), transition(hf, readable, hf_state)};
            l->ResourceBarrier(1 + read_count, back);
        }
    }
    if (!nr_split_submit(g, queue)) { nr_hold_split(g, "The working command buffer could not be submitted."); return; }
    if (!nr_run(g, queue, g.n.Get(), cs, game_frame, true)) return; // same state, with verified HUD separation
    // 2: the frame's interface, exactly, onto the processed picture; the result becomes the shown picture.
    l = nr_split_begin(g);
    if (!l) return;
    ID3D12Resource* target = fg_wanted ? g.out.Get() : g.n.Get(); // Frame Generation needs the processed picture WITHOUT the interface too
    if (fg_wanted) {
        D3D12_RESOURCE_BARRIER b[2] = {transition(g.n.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                       transition(g.out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST)};
        l->ResourceBarrier(2, b);
        l->CopyResource(g.out.Get(), g.n.Get());
        D3D12_RESOURCE_BARRIER e[2] = {transition(g.n.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
                                       transition(g.out.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
        l->ResourceBarrier(2, e);
    } else {
        D3D12_RESOURCE_BARRIER b = transition(g.n.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        l->ResourceBarrier(1, &b);
    }
    l->ResourceBarrier(read_count, read);
    // Both originals are already shader-readable for the paste. Monitoring a settled split needs no extra image copy or transition.
    const bool recorded = measure && g.paste.MeasureCoverage(l, frame, hf, g.w, g.h, g.format, encoding);
    const bool pasted = paste(target, proven_apart ? Layer::Interface : Layer::Processed);
    if (pasted && fg_wanted && !proven_apart) {
        // Frame Generation tells by the pair what is interface: beside the whole processed picture it gets the one without
        // the layer, sees the same, and shows no picture made between the two.
        D3D12_RESOURCE_BARRIER n = transition(g.n.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        l->ResourceBarrier(1, &n);
        paste(g.n.Get(), Layer::Without);
        std::swap(n.Transition.StateBefore, n.Transition.StateAfter);
        l->ResourceBarrier(1, &n);
    }
    D3D12_RESOURCE_BARRIER write[] = {transition(target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                      transition(frame, readable, pasted ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_PRESENT),
                                      transition(hf, readable, hf_state)};
    l->ResourceBarrier(1 + read_count, write);
    if (pasted) {
        // The model can run ahead, but an unproven native split cannot replace
        // the real upscale or its pre-interface input. This buffer is in COMMON
        // between submissions and promotes to PREDICATION on first read.
        if (small_window && t_nr_small_proof)
            l->SetPredication(t_nr_small_proof, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
        l->CopyResource(frame, target);
        D3D12_RESOURCE_BARRIER shown = transition(frame, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
        l->ResourceBarrier(1, &shown);
        if (small_window && fg_wanted) {
            // The smaller window: Frame Generation reads this frame's picture without the interface from `hf` itself.
            // It gets the processed one, so real and generated pictures carry the same Neural Rendering.
            D3D12_RESOURCE_BARRIER b[2] = {transition(g.n.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                           transition(hf, hf_state, D3D12_RESOURCE_STATE_COPY_DEST)};
            l->ResourceBarrier(2, b);
            l->CopyResource(hf, g.n.Get());
            for (auto& barrier : b) std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            l->ResourceBarrier(2, b);
        }
        if (small_window && t_nr_small_proof)
            l->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    }
    D3D12_RESOURCE_BARRIER rest = transition(target, D3D12_RESOURCE_STATE_COPY_SOURCE, fg_wanted ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_COMMON);
    l->ResourceBarrier(1, &rest);
    if (!nr_split_submit(g, queue)) { nr_hold_split(g, "The interface could not be submitted."); return; }
    if (recorded) remember_sample();
    if (!pasted) { // the shown picture stays as the game drew it this frame; Frame Generation keeps the game's HUD-free picture
        nr_scope(g, 3, "Neural Rendering's picture was not shown", "the paste pass has no variant for this picture format");
        ++g.n_not_shown;
        nr_split_log(g, false);
        return;
    }
    if (small_window && t_nr_small_proof)
        nr_scope(g, 5, "Neural Rendering is shown only when the graphics card confirms the interface was separated", nullptr);
    else nr_scope(g, 0, fg_wanted ? "Neural Rendering works on the picture without the interface; the interface is put back exactly; Frame Generation gets the processed picture"
                             : "Neural Rendering works on the picture without the interface; the interface is put back exactly", nullptr);
    if (fg_wanted && !small_window) { g.hf = g.n; g.hf_state = D3D12_RESOURCE_STATE_COMMON; }
    ++g.n_processed;
    nr_split_log(g, false);
}
uint32_t FrameGenFailure() { return g_fail.load(std::memory_order_acquire); }
bool FrameGenLooking() { return FrameGenFailure() == na::fglive::kFailInterface; }
bool FrameGenSign(char* text, size_t n)
{
    if (!text || !n) return false;
    text[0] = 0;
    const uint32_t code = FrameGenFailure();
    uint64_t until = g_sign_until.load(std::memory_order_relaxed);
    if (!code || !until) return false;
    const uint64_t now = GetTickCount64();
    if (until == 1) g_sign_until.store(until = now + 6000, std::memory_order_relaxed); // counted from when it is first seen
    if (now >= until) { g_sign_until.store(0, std::memory_order_relaxed); return false; }
    snprintf(text, n, "Frame Generation failed (Error code: FG-%02u)", code);
    return true;
}
bool HudGameplayRequested() { return g_hud_gameplay.load(std::memory_order_relaxed); }
void NoteHudRelearn() { g_hud_epoch.fetch_add(1, std::memory_order_relaxed); }
uint64_t HudEpoch() { return g_hud_epoch.load(std::memory_order_relaxed); }
static std::atomic<bool> g_hud_world_remade{false};
void NoteHudWorldRemade() { g_hud_world_remade.store(true, std::memory_order_release); }
bool TakeHudWorldRemade() { return g_hud_world_remade.exchange(false, std::memory_order_acq_rel); }
uint32_t JudgeHudCover(uint64_t interface_px, uint64_t total_px, uint32_t frames)
{
    const HudCoverFn judge = g_hudcover_fn.load(std::memory_order_acquire);
    return judge ? judge(interface_px, total_px, frames) : na::fglive::kCoverShow;
}
// DLSS | FSR 3.1: what the switch waits for outside the DLSS/FSR module.
static bool family_work_held() { return fg::Holding() || na::nr::Holding(); }
void SetUpscalerFamily(uint32_t stored)
{
    const na::upscaler::Family family = na::upscaler::FromStored(stored);
    na::settings::Settings& st = na::settings::Get();
    const bool changed = st.j2_upscaler.exchange(na::upscaler::ToStored(family)) != na::upscaler::ToStored(family);
    if (changed) na::settings::Save();
    na::door::OpenAll(); // the player's own choice: whatever failed before is tried again (core/door.hpp)
    dlss::SetUpscalerHoldProbe(&family_work_held);
    dlss::SetUpscalerWanted(family);
    if (changed) na::eventlog::Emit("upscaler", "menu: %s chosen (stored for this game)", na::upscaler::Name(family));
}
void SetFrameGenModel(uint32_t model)
{
    model = na::fglive::ModelFromStored(model);
    if (!model) return;
    na::settings::Settings& st = na::settings::Get();
    const uint32_t before = st.fg_model.exchange(model);
    na::settings::Save();
    na::eventlog::Emit("fg_model", "menu: Frame Gen Models %s (NVIDIA's model %c), was %s", na::fglive::ModelLabel(model), na::fglive::ModelLetter(model), na::fglive::ModelLabel(before));
    na::fg::preset::RequestLive(model);
    g_model_state.store(1);
    g_model_remake.store(1, std::memory_order_release);
}
void SetFrameGeneration(uint32_t generated)
{
    na::settings::Settings& st = na::settings::Get();
    if (generated) {
        if (FrameGenFailure()) { g_sign_until.store(1, std::memory_order_relaxed); return; } // locked: show the sign again
        char why[160]{};
        if (!fg::Available(why, sizeof why) && !fg::Latched() && !std::strstr(why, "waiting for DLSS")) {
            na::settings::Get().fg_kept.store(generated, std::memory_order_relaxed);
            fail_frame_generation(na::fglive::kFailUnavailable, why);
            return;
        }
    }
    na::settings::Get().fg_kept.store(0, std::memory_order_relaxed); // the player's own choice from here on
    na::fg::SetLiveChoice(generated);
    const bool nvidia = na::upscaler::FromStored(st.j2_upscaler.load()) == na::upscaler::Family::Dlss;
    const uint32_t ask = na::fglive::ModelToAskWhenTurnedOn(generated, st.fg_model.load(), nvidia);
    if (ask) {
        na::eventlog::Emit("fg_model", "Frame Generation turned on with no model chosen for this game: %s selected by itself", na::fglive::ModelLabel(ask));
        SetFrameGenModel(ask);
    }
}
void SetFrameGenVsync(bool on)
{
    if (ScreenSync() == on) return;
    SetScreenSync(on, "in the Frame Generation menu");
    na::settings::Save();
}
FrameGenModel GetFrameGenModel()
{
    FrameGenModel m;
    m.chosen = na::fglive::ModelFromStored(na::settings::Get().fg_model.load());
    m.state = g_model_state.load();
    if (m.state == 1) snprintf(m.why, sizeof m.why, "Changing the Frame Generation model.");
    else if (m.state == na::fglive::kModelStateStored) snprintf(m.why, sizeof m.why, "Model chosen. Frame Generation is being made again with it; real frames are shown meanwhile.");
    else if (m.state == 3) {
        const auto ps = na::fg::preset::GetStatus();
        snprintf(m.why, sizeof m.why, !ps.available ? "The model could not be changed: the graphics driver's settings could not be opened."
                                                    : "The model could not be changed: the graphics driver has no entry for this game (code %d).", ps.result);
    }
    return m;
}
bool RequestOutputCapture(uint32_t triples, char* why, size_t n)
{
    auto say = [&](const char* t) { if (why && n) strncpy_s(why, n, t, _TRUNCATE); set_live_text(g_cap_text, t, sizeof g_cap_text); return false; };
    if (!g_live.load(std::memory_order_acquire)) return say("Presented-picture capture needs live Frame Generation.");
    if (!na::settings::Get().fg_enabled.load(std::memory_order_relaxed)) return say("Presented-picture capture: switch Frame Generation on first (it saves what it presents).");
    if (triples < 1) triples = 1;
    if (triples > 16) triples = 16;
    g_cap_request.store(triples, std::memory_order_release);
    if (why && n) why[0] = 0;
    return true;
}
LiveStats GetLiveStats()
{
    LiveStats s;
    s.live = g_live.load() ? 1u : 0u;
    s.ready = g_live_ready.load();
    s.preparing = g_live_preparing.load();
    s.inline_owner = g_inline_owner.load();
    s.frames_inline = g_live_inline.load();
    s.frames_worker = g_live_worker.load();
    s.skipped_no_hudfree = g_skip_hudfree.load();
    s.skipped_hud_search = g_skip_hud_search.load();
    s.skipped_menu = g_skip_menu.load();
    s.skipped_preparing = g_skip_preparing.load();
    s.skipped_veto = g_vetoed.load();
    s.real_slot_kept = g_real_slot_held.load(); s.real_slot_ended = g_real_slot_ended.load();
    s.off_ms = g_t_off.last.load(); s.off_avg = g_t_off.avg.load();
    s.copy_ms = g_t_copy.last.load(); s.copy_avg = g_t_copy.avg.load();
    s.hudcopy_ms = g_t_hudcopy.last.load(); s.hudcopy_avg = g_t_hudcopy.avg.load();
    s.eval_ms = g_t_eval.last.load(); s.eval_avg = g_t_eval.avg.load();
    s.paste_ms = g_t_paste.last.load(); s.paste_avg = g_t_paste.avg.load();
    s.steady_on = na::settings::Get().fg_steady.load(std::memory_order_relaxed) ? 1u : 0u;
    s.steady_ready = g_steady_ready.load() ? 1u : 0u;
    s.steady_frames = g_steady_frames.load(); s.steady_off_frames = g_steady_off.load();
    { const uint64_t counted = g_steady_counted.load(); s.steady_share = counted ? 100.f * float(double(g_steady_changed.load()) / double(counted)) : 0.f; }
    s.steady_ms = g_t_steady.last.load(); s.steady_avg = g_t_steady.avg.load();
    {
        const auto ms = g_move.Read();
        s.move_on = na::settings::Get().fg_hud_move.load(std::memory_order_relaxed) ? 1u : 0u;
        s.move_ready = g_move_ready.load() ? 1u : 0u;
        s.move_frames = ms.frames; s.move_pictures = ms.pictures;
        s.move_tiles_moving = ms.tiles_moving; s.move_tiles_fixed = ms.tiles_fixed;
        s.move_pixels_moving = ms.pixels_moving; s.move_pixels_fixed = ms.pixels_fixed;
        s.move_shift_px = ms.shift_n ? float(ms.shift_px_sum / double(ms.shift_n)) : 0.f;
        { const double px = double(ms.pixels_moving + ms.pixels_fixed);
          s.move_scene_vx = px > 0 ? float(ms.scene_vx_sum / px) : 0.f; s.move_scene_vy = px > 0 ? float(ms.scene_vy_sum / px) : 0.f;
          const double tame = px - double(ms.scene_wild);
          s.move_scene_wild = ms.scene_wild; s.move_scene_largest = float(ms.scene_largest);
          s.move_scene_tame_vx = tame > 0 ? float(ms.scene_tame_vx_sum / tame) : 0.f; s.move_scene_tame_vy = tame > 0 ? float(ms.scene_tame_vy_sum / tame) : 0.f; }
        s.move_fb_pair = ms.fallback_pair; s.move_fb_reset = ms.fallback_reset; s.move_fb_motion = ms.fallback_motion;
        s.move_fb_off = ms.fallback_off; s.move_fb_size = ms.fallback_size;
    }
    s.steady_drop_gap = g_drop_gap.load(); s.steady_drop_reset = g_drop_reset.load(); s.steady_drop_motion = g_drop_motion.load();
    s.steady_drop_relearn = g_drop_relearn.load(); s.steady_drop_resize = g_drop_resize.load(); s.steady_drop_refused = g_drop_refused.load();
    s.display_reported_hz = g_display_reported.load(); s.display_max_hz = g_display_hz.load();
    s.skipped_display = g_skip_display.load();
    s.vram_budget_mb = g_vram_budget_mb.load();
    s.vram_usage_mb = g_vram_usage_mb.load();
    s.extra_mb = g_extra_mb.load();
    const fg::Stats fs = fg::GetStats(); // before our text lock: fg's own lock is never taken under it
    {
        std::lock_guard<std::mutex> lock(g_live_text_m);
        strncpy_s(s.prepare, g_prepare_text, _TRUNCATE);
        strncpy_s(s.hudfree_why, g_hudfree_text, _TRUNCATE);
        strncpy_s(s.steady_why, g_steady_refused, _TRUNCATE);
        strncpy_s(s.display_dynamic, g_display_dynamic, _TRUNCATE);
        strncpy_s(s.capture, g_cap_text, _TRUNCATE);
    }
    // Never a silent "nothing": x2 chosen, and no generated picture for more than a second.
    const uint64_t since = g_fg_on_since.load(), last = g_last_generated_tick.load(), now = GetTickCount64();
    if (s.live && since) {
        const uint64_t from = last > since ? last : since;
        if (now > from + 1000) {
            s.waiting_ms = static_cast<uint32_t>(now - from);
            if (!s.ready) snprintf(s.waiting, sizeof s.waiting, "Frame Generation is on but waiting: %s", s.prepare[0] ? s.prepare : "the extra textures are not ready yet");
            else if (s.hudfree_why[0]) snprintf(s.waiting, sizeof s.waiting, "Frame Generation is on but waiting: the picture without the HUD could not be made (%s)", s.hudfree_why);
            else snprintf(s.waiting, sizeof s.waiting, "Frame Generation is on but waiting: %s", fs.reason);
        }
    }
    return s;
}
void SetRenderScale(float scale, UpscaleFn upscale, void* user)
{
    g_upscale_user.store(user, std::memory_order_release);
    g_upscale.store(upscale, std::memory_order_release);
    g_render_scale.store(scale > 0.f && scale < 1.f ? scale : 1.f, std::memory_order_release);
}
// Frame Generation on top of render-small: the HUD-free picture the upscaler is asked for during this thread's call.
thread_local ID3D12Resource* t_upscale_hudfree = nullptr;
thread_local ID3D12Resource* t_upscale_proof = nullptr;
thread_local bool t_upscale_native = false;
thread_local bool t_upscale_hudfree_written = false, t_upscale_hud_searching = false, t_upscale_missed = false;
thread_local uint64_t t_upscale_picture = 0;
uint64_t UpscalePicture() { return t_upscale_picture; }
ID3D12Resource* UpscaleHudFreeTarget() { return t_upscale_hudfree; }
ID3D12Resource* UpscaleHudProofTarget()
{
    t_upscale_native = true;
    return t_upscale_proof;
}
void UpscaleCompositionFailed()
{
    t_nr_small_refused = true;
    UpscaleMissed();
}
void UpscaleMissed() { t_upscale_missed = true; }
bool UpscaleWasMissed() { return t_upscale_missed; }
void UpscaleHudFreeSeen() { g_upscale_hudfree_seen.fetch_add(1, std::memory_order_relaxed); }
void UpscaleHudFreeWritten() { if (t_upscale_hudfree) t_upscale_hudfree_written = true; }
void UpscaleHudSearching() { t_upscale_hud_searching = true; }
void SetPresentDlaa(bool on) { g_present_dlaa.store(on, std::memory_order_release); }
bool PresentDlaa() { return g_present_dlaa.load(std::memory_order_acquire); }
float RenderScale() { return g_render_scale.load(std::memory_order_acquire); }
bool Scaling() { return g_scaled_w.load(std::memory_order_acquire) != 0; }
bool GameBufferSize(IDXGISwapChain* sc, UINT* w, UINT* h)
{
    if (!Enabled() || !sc) return false;
    std::lock_guard<std::mutex> lock(g_chains_m);
    Chain* c = find_chain(sc);
    if (!c || !c->proxy_count.load(std::memory_order_acquire)) return false;
    if (w) *w = c->pw;
    if (h) *h = c->ph;
    return true;
}
void TranslateResize(IDXGISwapChain* sc, UINT* w, UINT* h)
{
    if (!Enabled() || !sc || !w || !h) return;
    // Render-small: the real chain always keeps the window's physical size, whatever size the
    // game believes (also on the way back to native, where the game may pass a stale small size).
    if (!g_upscale.load(std::memory_order_acquire)) return;
    *w = 0; // DXGI: the window's client size, whatever size the game believes it has
    *h = 0;
}
void NoteGameLatency(IDXGISwapChain* sc, UINT n)
{
    if (!sc) return;
    std::lock_guard<std::mutex> lock(g_chains_m);
    Chain* c = find_chain(sc);
    if (!c) { // the game usually sets this right after creating the chain, before any GetBuffer
        for (Chain& k : g_chains) if (!k.sc) { c = &k; c->sc = sc; break; }
        if (!c) return;
    }
    c->game_latency.store(n, std::memory_order_relaxed);
    // A76: the overlay applied max(n, LatencyFloor) (never lower than ours).
    if (n > c->latency_applied) c->latency_applied = n;
}

UINT LatencyFloor(IDXGISwapChain* sc)
{
    if (!sc) return 0;
    std::lock_guard<std::mutex> lock(g_chains_m);
    Chain* c = find_chain(sc);
    return c ? c->latency_applied : 0;
}

UINT UntouchedLatency(IDXGISwapChain* sc)
{
    if (!sc) return 0;
    std::lock_guard<std::mutex> lock(g_chains_m);
    Chain* c = find_chain(sc);
    return c && !c->game_latency.load(std::memory_order_relaxed) ? c->latency_untouched.load(std::memory_order_relaxed) : 0;
}

namespace {
// A63: real chain latency = game's value + pictures generated per frame.
// A76 (session 14 freeze on Home, and very likely freeze 2 on Alt+Z): the
// value is only ever RAISED, never lowered. A game that paces itself with the
// frame-latency waitable object waits on it before
// every frame; lowering the maximum while the extra permits handed out for the
// raise are outstanding left the game waiting for a signal that never came
// (game thread in WaitForSingleObject, presents stopped the moment Frame
// Generation paused for the menu). Staying at the high-water mark costs, at
// most, a few frames of extra queue while nothing is generated.
void apply_latency_locked(Chain& c, uint32_t count)
{
    UINT game_n = c.game_latency.load(std::memory_order_relaxed);
    if (!g_orig.set_max_latency) return;
    ComPtr<IDXGISwapChain2> sc2;
    // VARIANT: fg/room-for-a-game-that-never-set-its-latency. A chain made with a waitable object starts at 1, and a game
    // that waits on it without naming a value of its own would share that one place with our pictures.
    if (!game_n && count && (c.desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)) {
        game_n = c.latency_untouched.load(std::memory_order_relaxed);
        if (!game_n && SUCCEEDED(c.sc->QueryInterface(IID_PPV_ARGS(&sc2)))) {
            if (!g_orig.get_max_latency || FAILED(g_orig.get_max_latency(sc2.Get(), &game_n)) || !game_n) game_n = 1;
            c.latency_untouched.store(game_n, std::memory_order_relaxed);
            na::eventlog::Emit("fg_latency", "the game waits on the screen's queue and never set its length: it has %u, and gets room for %u generated picture(s) more", game_n, count);
        }
    }
    const UINT desired = na::handover::QueueLength(game_n, c.latency_untouched.load(std::memory_order_relaxed),
        (c.desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0, count, c.latency_applied);
    if (!desired) return;
    if ((sc2 || SUCCEEDED(c.sc->QueryInterface(IID_PPV_ARGS(&sc2)))) && SUCCEEDED(g_orig.set_max_latency(sc2.Get(), desired)))
        c.latency_applied = desired;
}
} // namespace
bool Enabled() { return g_enabled.load(std::memory_order_acquire); }
bool IsPresentThread() { return GetCurrentThreadId() == g_present_thread_id.load(std::memory_order_relaxed); }

bool Proxied(IDXGISwapChain* sc)
{
    if (!Enabled() || !sc) return false;
    std::lock_guard<std::mutex> lock(g_chains_m);
    Chain* c = find_chain(sc);
    return c && c->proxy_count.load(std::memory_order_acquire)!=0;
}

void AfterResize(IDXGISwapChain* sc,HRESULT result) {
    Chain* c=nullptr;{std::lock_guard<std::mutex> lock(g_chains_m);c=find_chain(sc);}
    if(!c)return;std::lock_guard<std::mutex> lock(c->m);
    if(FAILED(result) && g_upscale.load(std::memory_order_acquire)){ // render-small: a pending live size did not happen
        const auto st=na::native_present::GetSizeState();
        if(st.request && st.request_delivered)na::native_present::CompleteResize(st.request,false,{});
    }
    if(FAILED(result) && c->proxies.empty() && !c->resize_proxies.empty()){
        std::lock_guard<std::mutex> buffers_lock(c->buffers_m);
        c->proxies=std::move(c->resize_proxies);c->virtual_index=c->resize_index;c->proxy_count.store(static_cast<UINT>(c->proxies.size()),std::memory_order_release);
        c->proxy_reads.assign(c->proxies.size(),0); // the previous queue work was drained for the resize
        c->scaled=c->resize_scaled;c->pw=c->resize_pw;c->ph=c->resize_ph;
        if(c->scaled){g_scaled_w.store(c->pw);g_scaled_h.store(c->ph);}
        g_proxied.fetch_add(1,std::memory_order_relaxed);
    }
    c->resize_proxies.clear();
}

bool HandleGetBuffer(IDXGISwapChain* sc, UINT index, REFIID riid, void** out, HRESULT* hr)
{
    if (!Enabled() || !sc || !out) return false;
    Chain* c = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_chains_m);
        c = find_chain(sc);
        if (!c) {
            for (Chain& k : g_chains) if (!k.sc) { c = &k; break; }
            if (!c) return false; // more chains than we track: that one keeps the old path
            c->sc = sc;
        }
    }
    // Already-acquired images never take the presenter state mutex: the caller may hold a lock of its own.
    auto acquired=[&](){
        if(c->proxies.empty())return false;
        if(index>=c->proxies.size()){*hr=DXGI_ERROR_INVALID_CALL;*out=nullptr;return true;}
        *hr=c->proxies[index]->QueryInterface(riid,out);return true;
    };
    {
        std::lock_guard<std::mutex> buffers_lock(c->buffers_m);
        if(acquired())return true;
    }
    std::lock_guard<std::mutex> lock(c->m);
    if(!ensure_proxies_locked(*c))return false;
    std::lock_guard<std::mutex> buffers_lock(c->buffers_m);
    return acquired();
}

bool HandleGetIndex(IDXGISwapChain* sc, UINT* out)
{
    if (!Enabled() || !sc || !out) return false;
    std::lock_guard<std::mutex> lock(g_chains_m);
    Chain* c = find_chain(sc);
    if (!c || !c->proxy_count.load(std::memory_order_acquire)) return false;
    *out = c->virtual_index.load(std::memory_order_relaxed);
    return true;
}

void PrepareNext(void* window, UINT w, UINT h)
{
    if (!Enabled() || !window || !w || !h || na::memory_watch::Crowded()) return; // no room for two sizes: made in turn, as before
    ComPtr<ID3D12Device> device;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT count = 0;
    bool uav = false;
    {
        std::lock_guard<std::mutex> lock(g_chains_m);
        for (Chain& c : g_chains) {
            if (!c.sc) continue;
            std::unique_lock<std::mutex> buffers_lock(c.buffers_m, std::try_to_lock);
            if (!buffers_lock.owns_lock() || c.proxies.empty() || c.desc.OutputWindow != window) continue;
            if (c.pw == w && c.ph == h) return; // it has that size
            device = c.device;
            format = c.desc.BufferDesc.Format;
            count = static_cast<UINT>(c.proxies.size());
            uav = c.uav_ok;
            break;
        }
    }
    if (device && count) next_proxies().Make(device.Get(), w, h, format, uav, count);
}

void KeepNoFullSize() { g_keep_no_full.store(true); }
bool BeforeResize(IDXGISwapChain* sc)
{
    if (!Enabled() || !sc) return true;
    Chain* c = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_chains_m);
        c = find_chain(sc);
    }
    if (!c) return true;
    std::lock_guard<std::mutex> lock(c->m);
    // The feature is bound to the old size and is re-created on the next frame,
    // but only once draining succeeded: on a timeout its GPU work may still be
    // running, so FG keeps its feature and copies (P4-3).
    // Preserve only our own textures while DXGI decides. Native buffers and
    // pending GPU work still use the existing drain/retirement path.
    auto saved=c->proxies;const auto index=c->virtual_index.load();
    const bool was_scaled=c->scaled;const UINT spw=c->pw,sph=c->ph;
    if (release_size_dependent_locked(*c)) {
        c->resize_proxies=std::move(saved);c->resize_index=index;fg::Shutdown();
        c->resize_scaled=was_scaled;c->resize_pw=spw;c->resize_ph=sph;return true;
    }
    return false; // DXGI must not resize underneath submitted presenter work
}

namespace {
std::atomic<bool> g_shown_armed{false}; // tests only (ArmShownForTest)
std::mutex g_shown_m;
ShownForTest g_shown;
void copy_shown_for_test(Chain& c, ID3D12Resource* picture)
{
    ShownForTest t;
    const D3D12_RESOURCE_DESC d = picture->GetDesc();
    UINT64 bytes = 0;
    c.device->GetCopyableFootprints(&d, 0, 1, 0, &t.layout, nullptr, nullptr, &bytes);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC b{};
    b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    b.Width = bytes; b.Height = b.DepthOrArraySize = b.MipLevels = 1;
    b.SampleDesc.Count = 1;
    b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(c.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&t.pixels)))) return;
    auto x = transition(picture, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    c.list_gen->ResourceBarrier(1, &x);
    D3D12_TEXTURE_COPY_LOCATION to{}, from{};
    to.pResource = t.pixels.Get(); to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; to.PlacedFootprint = t.layout;
    from.pResource = picture; from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    c.list_gen->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    c.list_gen->ResourceBarrier(1, &x);
    std::lock_guard<std::mutex> lock(g_shown_m);
    g_shown = std::move(t);
}
} // namespace

HRESULT Present(const PresentArgs& a)
{
    // A62: a "test" present asks about occlusion only; nothing is shown.
    if (a.flags & DXGI_PRESENT_TEST) return g_orig.present ? g_orig.present(a.sc, a.sync, a.flags) : E_FAIL;
    Chain* c = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_chains_m);
        c = find_chain(a.sc);
    }
    if (!c || !a.queue) return DXGI_ERROR_WAS_STILL_DRAWING;
    // Driver control/query must not run under the presenter chain lock.
    ComPtr<ID3D12Device> latency_device;
    DXGI_SWAP_CHAIN_DESC latency_desc{};
    if (SUCCEEDED(a.queue->GetDevice(IID_PPV_ARGS(&latency_device))) && SUCCEEDED(a.sc->GetDesc(&latency_desc)))
        na::latency::Update(latency_device.Get(), latency_desc.OutputWindow, a.menu_open);
    const bool nonblocking = (a.flags & DXGI_PRESENT_DO_NOT_WAIT) != 0;
    const bool inline_request = nonblocking || a.pp;
    std::unique_lock<std::mutex> lock(c->m, std::defer_lock);
    if (nonblocking) {
        if (!lock.try_lock()) return DXGI_ERROR_WAS_STILL_DRAWING;
    } else lock.lock();
    if (inline_request) {
        std::lock_guard<std::mutex> jobs(c->jm);
        if (c->backlog) return DXGI_ERROR_WAS_STILL_DRAWING;
    }
    g_presents_game.fetch_add(1, std::memory_order_relaxed);
    if (!c->queue) c->queue = a.queue;
    na::stall::Step ready_step("presenter: preparing its pictures and queues");
    const bool presenter_ready = ensure_ready_locked(*c);
    ready_step.End();
    if (!presenter_ready) {
        set_reason("Presenter could not prepare the current game picture; retrying on the next frame.");
        const HRESULT removed = c->device ? c->device->GetDeviceRemovedReason() : S_OK;
        if (FAILED(removed)) na::diag::ReportIfRemoved(c->device.Get()); // now: a game may not live until the status worker's next look
        return FAILED(removed) ? removed : DXGI_ERROR_WAS_STILL_DRAWING;
    }
    g_requested_sync.store(a.sync); g_requested_flags.store(a.flags);
    // Timing of the game's presents.
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (c->last_arrival.QuadPart) {
        float ms = 1000.f * static_cast<float>(now.QuadPart - c->last_arrival.QuadPart) / static_cast<float>(c->qpc.QuadPart);
        // A single hitch (loading, alt-tab, a pause) must not inflate the
        // interval that pacing and the dynamic count rely on: ignore up to
        // two consecutive intervals over three times the running value.
        bool hitch = c->frame_ms > 0.f && ms > 3.f * c->frame_ms && c->hitch_skips < 2;
        if (hitch) ++c->hitch_skips;
        else if (ms > 0.f && ms < 500.f) {
            c->frame_ms = c->frame_ms > 0 ? c->frame_ms * 0.8f + ms * 0.2f : ms; // the real cadence (pacing)
            // A74 review: Frame Generation's base rate must be the game's OWN
            // rendering time. With V-Sync the presents of a high multiplier
            // throttle the game through our slot ring; that blocked time sat
            // inside the measured interval, so Dynamic saw a slow game, kept
            // the multiplier, which kept the game slow: a one-way ratchet.
            // A delay transferred to the input boundary is still queue time.
            // Keep it in the display cadence but out of Dynamic's game cost.
            // The fixed-multiplier refresh hold (latency RefreshHold) is deliberately NOT taken out: it is the
            // real frame interval the screen allows, and the generated pictures must be spaced across it.
            float render = ms - c->last_blocked_ms - na::latency::AppliedFrameGenWait();
            if (render < 0.5f) render = 0.5f;
            c->render_ms = c->render_ms > 0 ? c->render_ms * 0.8f + render * 0.2f : render;
            c->hitch_skips = 0;
        }
    }
    c->last_blocked_ms = 0.f;
    c->last_arrival = now;
    g_base_fps.store(c->frame_ms > 0 ? 1000.f / c->frame_ms : 0.f);

    const UINT source_index = c->virtual_index;
    ID3D12Resource* src = c->proxies[source_index].Get();
    // Whatever way this Present ends, a HUD-free picture Neural Rendering took for this frame is not used by a later one.
    struct ForgetHudFree { ~ForgetHudFree() { std::lock_guard<std::mutex> l(g_nr.m); g_nr.taken = false; g_nr.frame = nullptr; g_nr.hf.Reset(); } } forget_hudfree;
    if (c->scaled) {
        if (a.reduced_input) a.reduced_input(a.queue, src, a.user);
    } else if (a.frame) a.frame(a.queue, src, a.user);
    else {
        const auto source = !a.picture.owns_temporal_inputs ? nr::FrameSource::External :
                            a.picture.native11 ? nr::FrameSource::Dx11 : nr::FrameSource::Dx12;
        const bool submitted = a.picture.swapchain == a.sc && a.picture.submitted && !a.picture.stale_recording;
        NeuralRendering(a.queue, src, a.color_space, {source, a.picture.ordinal, submitted});
    }
    // The menu belongs to this game's frame. Composite before copying to the
    // owned presentation slot; the worker never touches ImGui or its lifetime.
    // Render-small: the menu draws on the native picture after the upscale instead.
    if (a.menu && !c->scaled) a.menu(a.sc, a.queue, src, a.user);

    // Slot for this frame: wait (back-pressure) until the thread finished
    // showing the frame that used it kSlots frames ago.
    uint32_t si = static_cast<uint32_t>(c->frame_id % kSlots);
    Slot& s = c->slots[si];
    float gpu_reuse_ms = 0;
    {
        LARGE_INTEGER b0, b1;
        QueryPerformanceCounter(&b0);
        bool slot_free;
        {
            const na::stall::Step stall("presenter: waiting for a free picture slot");
            std::unique_lock<std::mutex> jl(c->jm);
            slot_free = c->jcv.wait_for(jl, std::chrono::milliseconds(nonblocking ? 0 : 1000),
                                         [&] { return !s.owned.load(std::memory_order_acquire); });
        }
        LARGE_INTEGER before_gpu;
        QueryPerformanceCounter(&before_gpu);
        if (slot_free) slot_free = wait_presentation(*c, s.free_fence.load(std::memory_order_acquire), nonblocking ? 0 : 1000);
        QueryPerformanceCounter(&b1);
        gpu_reuse_ms = 1000.f * float(b1.QuadPart - before_gpu.QuadPart) / float(c->qpc.QuadPart);
        c->last_blocked_ms += 1000.f * static_cast<float>(b1.QuadPart - b0.QuadPart) / static_cast<float>(c->qpc.QuadPart);
        if (!slot_free) {
            // A75 review: the present thread is still showing from this slot
            // (a blocking Present of an occluded window, or a GPU stall). Do
            // not touch the slot's allocator or textures: forward the game's
            // present untouched (its picture stays in the proxy this once).
            g_dropped.fetch_add(1, std::memory_order_relaxed);
            return DXGI_ERROR_WAS_STILL_DRAWING; // never race the worker's real Present
        }
    }
    s.owned.store(true, std::memory_order_release);
    read_timing_locked(*c, s, si);
    // Render-small counts too: Frame Generation runs on the full-size picture after the upscale (one owner of this
    // chain's presenting: upscale first, then generation, then the same pacing as at full size).
    const bool live = g_live.load(std::memory_order_acquire);
    if (live && s.off_timed) { // the Off path's copy that last used this slot has completed (free fence above)
        s.off_timed = false;
        UINT64 st[2]{}, freq = 0;
        void* m = nullptr;
        const SIZE_T off = SIZE_T(si) * 2 * sizeof(UINT64);
        D3D12_RANGE rr{off, off + 2 * sizeof(UINT64)};
        auto pq = display_queue(*c);
        if (pq && SUCCEEDED(pq->GetTimestampFrequency(&freq)) && freq && SUCCEEDED(c->off_readback->Map(0, &rr, &m))) {
            std::memcpy(st, static_cast<uint8_t*>(m) + off, sizeof(st));
            D3D12_RANGE none{0, 0};
            c->off_readback->Unmap(0, &none);
            if (st[0] && st[1] >= st[0]) g_t_off.add(1000.f * float(st[1] - st[0]) / float(freq));
        }
    }
    bool fg_on = na::settings::Get().fg_enabled.load(std::memory_order_relaxed) != 0;
    // DLSS <-> FSR 3.1 is being switched (More): Frame Generation counts as Off and gives back what it made with
    // the old family at once (below), so the switch can be made; it is made again with the new family afterwards.
    dlss::SetUpscalerHoldProbe(&family_work_held); // also asked when the game moves to another graphics device
    const bool family_switch = dlss::UpscalerSwitchPending();
    if (family_switch) fg_on = false;
    if (live) {
        if (fg_on) watch_start(*c, !a.menu_open && na::native_present::front::InFront(c->desc.OutputWindow));
        else if (!family_switch) { c->failure = {}; watch_failure(*c, a.menu_open); }
        if (FrameGenFailure()) fg_on = false; // failed just now
        const bool play = fg_on && !a.menu_open;
        g_hud_gameplay.store(play || ((FrameGenLooking() || c->scaled) && !a.menu_open), std::memory_order_relaxed);
        const auto requested = play ? na::settings::Get().fg_multiplier.load() : 0u;
        if (requested != c->activation_count) {
            c->activation_count = requested;
            c->activation.store(play ? now.QuadPart : 0);
        }
    }
    if (live) { // "x2 is on but waiting" is measured from the moment x2 was chosen
        if (!fg_on) g_fg_on_since.store(0, std::memory_order_relaxed);
        else if (!g_fg_on_since.load(std::memory_order_relaxed)) g_fg_on_since.store(GetTickCount64(), std::memory_order_relaxed);
    }
    uint32_t backlog_now;
    {
        std::lock_guard<std::mutex> jl(c->jm);
        backlog_now = c->backlog;
    }
    if (live) {
        // Route B: x2 needs its textures first; they are made off this thread while Off stays on screen.
        if (c->live_prep.joinable() && c->live_ready.load(std::memory_order_acquire)) c->live_prep.join();
        if (c->live_prep.joinable() && c->live_failed.load(std::memory_order_acquire)) {
            // A failed preparation used to stay "running" for ever: nothing joined it, so nothing
            // asked again and nothing that waits for it to be gone could go on. One short lack of
            // video memory at a click left Frame Generation off until a resize. The thread's last act
            // was the flag, so this join does not wait. Ask again after a pause (a picture format
            // that cannot be written by shaders will not change by itself: ask rarely).
            c->live_prep.join();
            c->live_failed.store(false, std::memory_order_release);
            c->live_retry_after = GetTickCount64() + (c->uav_ok ? 5000 : 60000);
            na::eventlog::Emit("fg_live", "texture preparation failed; asking again in %u s", c->uav_ok ? 5u : 60u);
        }
        if (fg_on && !c->live_ready.load(std::memory_order_acquire)) {
            const ULONGLONG now_ms = GetTickCount64();
            if (!c->live_prep.joinable() && now_ms >= c->live_retry_after) {
                prepare_live_locked(*c);
                if (!c->live_prep.joinable()) c->live_retry_after = now_ms + 5000; // refused (memory): ask again in 5 s
            }
            char why[112];
            { std::lock_guard<std::mutex> text_lock(g_live_text_m); strncpy_s(why, g_prepare_text, _TRUNCATE); }
            fg::NotePaused(why[0] ? why : "Preparing Frame Generation.");
            g_skip_preparing.fetch_add(1, std::memory_order_relaxed);
        }
        const bool ready = c->live_ready.load(std::memory_order_acquire);
        // Another count than the textures hold was chosen (x2 <-> x3): real frames only are shown while the
        // presenter finishes what is queued, then the textures are made again for the new count (no restart).
        // A model change ("Frame Gen Models") is applied the same way once its request is stored.
        bool model_now = false;
        if (g_model_remake.load(std::memory_order_acquire)) {
            const auto step = model_step();
            if (step == na::fglive::ModelStep::Drop) {
                const auto ps = na::fg::preset::GetStatus();
                g_model_remake.store(0, std::memory_order_release);
                g_model_state.store(3);
                na::eventlog::Emit("fg_model", "not applied: the request could not be stored (available=%u result=%d); the model in use stays", ps.available ? 1u : 0u, ps.result);
            } else if (step == na::fglive::ModelStep::Remake) {
                if (!ready) model_request_stored("nothing of Frame Generation is made yet, so it is created with the request"); // nothing to release first
                else model_now = fg_on;
            }
        }
        const bool regrow = fg_on && ready && (model_now || na::fglive::TexturesNeedRemake(live_wanted(), c->live_interps));
        // The game's side keeps recording Frame Generation's input copies while it is on. They are released below,
        // so recording is held first and the release waits until the graphics card finished the last list that
        // used them (CK3 0cd3a02b, 2026-12-01: choosing a model released them under a list still running; the
        // graphics card stopped with a memory fault and the device was removed).
        fg::HoldInputs(regrow);
        uint32_t inputs_unsubmitted = 0;
        const bool inputs_quiet = !regrow || fg::InputsQuiet(&inputs_unsubmitted);
        if (!regrow) c->regrow_since = 0;
        else {
            const ULONGLONG now_ms = GetTickCount64();
            if (!c->regrow_since) { c->regrow_since = now_ms; c->regrow_said = false; }
            else if (!inputs_quiet && !c->regrow_said && now_ms - c->regrow_since >= 2000) {
                c->regrow_said = true;
                na::eventlog::Emit("fg_live", "still waiting before Frame Generation's memory is made again: %s (unsubmitted lists=%u); real frames are shown meanwhile",
                                   inputs_unsubmitted ? "a list holding its depth and motion copies was recorded but not submitted yet"
                                                      : "the graphics card has not finished the last list using its depth and motion copies", inputs_unsubmitted);
            }
        }
        if (regrow) {
            fg::NotePaused(model_now ? "Frame Generation preparing: changing its model; real frames are shown meanwhile."
                                     : "Frame Generation preparing: graphics memory for the new count; real frames are shown meanwhile.");
            g_skip_preparing.fetch_add(1, std::memory_order_relaxed);
            fg_on = false;
        }
        const auto owner = na::fglive::NextOwner(fg_on && ready, c->worker_owner ? na::fglive::Owner::PresenterThread : na::fglive::Owner::GameThread, backlog_now);
        c->worker_owner = owner == na::fglive::Owner::PresenterThread;
        g_inline_owner.store(c->worker_owner ? 0u : 1u);
        // x2 Off: its textures and NVIDIA's feature are given back a few seconds later (switching back and forth
        // quickly does not make them again each time), once the presenter thread is idle and the GPU has finished
        // every frame that used them. Nothing waits here: if anything is still running, the next frame looks again.
        if (family_switch && !ready && !c->worker_owner && backlog_now == 0 && !c->live_prep.joinable() && fg::Holding() && fg::InputsQuiet() &&
            wait_fence(*c, c->last_signal.load(), 0) && wait_presentation(*c, c->presentation_last.load(), 0))
            fg::Shutdown(); // no textures, but the inputs' copies (or a refused earlier release) are still held
        // Back at DLAA: no frame reads the smaller window's full-size pictures any more (the change of size waited for the
        // last one that did). A player trying the levels finds them again; after that the memory is the game's.
        if (c->full_kept_since && !c->scaled && !c->live_prep.joinable() && GetTickCount64() - c->full_kept_since >= kFullKeptMs)
            drop_full_size_locked(*c, "the smaller window has been off for a while");
        if (fg_on || c->worker_owner || backlog_now || !ready) c->live_off_since = 0;
        else {
            const ULONGLONG now_ms = GetTickCount64();
            // The worker is drained. Subsequent inline frames read the game
            // proxy directly and cannot touch the retiring FG textures. Save
            // both queue positions once. Chasing every inline Present here can
            // leave x3 preparing for the entire session on a busy display.
            if (!c->live_off_since) {
                c->live_off_since = now_ms;
                c->live_last_render = c->last_signal.load(std::memory_order_acquire);
                c->live_last_display = c->presentation_last.load(std::memory_order_acquire);
            }
            if ((regrow || family_switch || now_ms - c->live_off_since >= kLiveReleaseAfterMs) &&
                fg::InputsQuiet() && !c->live_prep.joinable() &&
                wait_fence(*c, c->live_last_render, 0) && wait_presentation(*c, c->live_last_display, 0)) {
                if (regrow) na::eventlog::Emit("fg_retire", "previous_x=%u requested_x=%u drain_ms=%llu render=%llu display=%llu",
                    c->live_interps + 1, live_wanted() + 1, now_ms - c->live_off_since, c->live_last_render, c->live_last_display);
                const auto lv_before = g_model_remake.load(std::memory_order_acquire);
                release_live_locked(*c, regrow ? (model_now ? "another model was chosen" : "another count was chosen") : family_switch ? "DLSS or FSR 3.1 was chosen" : nullptr);
                c->live_off_since = 0;
                if (lv_before && model_step() == na::fglive::ModelStep::Remake) // Off counts too: the feature is gone, the next one uses the request
                    model_request_stored("the previous feature is released; the replacement is made beside the game while real frames are shown");
            }
        }
        if (g_model_state.load() == na::fglive::kModelStateStored) { // stored is not applied: wait for the replacement's first picture
            const uint64_t made = fg::GeneratedCount(), then = g_model_generated_then.load();
            const na::settings::Settings& ms = na::settings::Get();
            const bool on = ms.fg_enabled.load(std::memory_order_relaxed) != 0;
            if (na::fglive::NextModelState(na::fglive::kModelStateStored, on, made, then) == na::fglive::kModelStateApplied) {
                g_model_state.store(na::fglive::kModelStateApplied);
                const uint32_t m = ms.fg_model.load();
                if (made > then)
                    na::eventlog::Emit("fg_model", "applied with no restart: %s (NVIDIA's model %c); the replacement generated its first picture %llu ms after the request was stored. "
                                       "Which model NVIDIA's runtime runs cannot be read back: compare 'Frame Generation ms' in the log before and after.",
                                       na::fglive::ModelLabel(m), na::fglive::ModelLetter(m), static_cast<unsigned long long>(GetTickCount64() - g_model_stored_at.load()));
                else
                    na::eventlog::Emit("fg_model", "Frame Generation was turned off before the replacement generated a picture: its next start uses %s (NVIDIA's model %c)",
                                       na::fglive::ModelLabel(m), na::fglive::ModelLetter(m));
            }
        }
        if (!ready) fg_on = false; // nothing to generate with yet
        if (regrow && !c->live_ready.load(std::memory_order_acquire)) g_fg_on_since.store(GetTickCount64(), std::memory_order_relaxed); // released: the wait is counted from here
    } else if (fg_on) {
        c->worker_owner = true;
    }
    follow_display(*c);
    const bool dynamic_fg = na::settings::Get().fg_mode.load(std::memory_order_relaxed) == 1 && !dlss::UsingFsr316();
    if (c->display_ceiling.Pause(live && fg_on && !a.menu_open, dynamic_fg, c->frame_ms, c->display_hz)) {
        char why[112];
        snprintf(why, sizeof why, "Frame Generation waits: the game already renders %.0f fps, above the display's maximum of %.0f Hz.", 1000.f / c->frame_ms, c->display_hz.load());
        fg::NotePaused(why);
        g_skip_display.fetch_add(1, std::memory_order_relaxed);
        fg_on = false;
    }
    bool want_fg = !inline_request && c->uav_ok && !a.menu_open && fg_on;
    // A73: say WHY nothing is generated right now instead of leaving the last
    // message standing (session 13: "starting" stayed on screen because the
    // menu that showed it also pauses generation).
    if (fg_on && !want_fg) {
        if (!c->uav_ok) fg::NotePaused("Frame Generation is paused: this picture format allows no generated frames.");
        else fg::NotePaused("Frame Generation is paused while this menu is open; it resumes the moment you close it (Home).");
        if (live && a.menu_open) g_skip_menu.fetch_add(1, std::memory_order_relaxed);
    }
    if ((inline_request || !c->worker_owner) && !want_fg && backlog_now == 0 && !c->scaled) {
        if (live) g_live_inline.fetch_add(1, std::memory_order_relaxed);
        c->shown_full = true;
        c->miss_repeats = 0;
        // A62 fast path (nothing to generate, thread idle): present straight
        // from the game's proxy, one copy, no intermediate texture: the old
        // path's cost plus that single copy.
        apply_latency_locked(*c, 0);
        g_thread_mode.store(0, std::memory_order_relaxed);
        c->frame_id++;
        const UINT64 render_done=signal_progress(*c,a.queue);
        auto pq=display_queue(*c);
        if(render_done==UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
        if(c->queues_bound) { const HRESULT whr=pq->Wait(c->fence.Get(),render_done); if(FAILED(whr)) return whr; }
        UINT sync = a.sync, flags = a.flags;
        ApplyScreenSync(c->desc, sync, flags);
        HRESULT hr = present_texture(*c, pq, src, D3D12_RESOURCE_STATE_PRESENT, s.alloc_present[0].Get(), sync, flags, false,
                                     UINT_MAX, live && c->off_queries ? static_cast<int>(si) : -1, nullptr,
                                     &a.picture, a.picture_result, a.pp);
        if (live && c->off_queries) s.off_timed = true;
        release_slot(*c, s, pq);
        if(c->queues_bound&&source_index<c->proxy_reads.size())
            c->proxy_reads[source_index]=s.free_fence.load(std::memory_order_acquire);
        const HRESULT reuse = hr == S_OK ? advance_proxy(*c, a.queue) : protect_proxy_reuse(*c, a.queue, source_index);
        return FAILED(reuse) ? reuse : hr;
    }
    if (live) g_live_worker.fetch_add(1, std::memory_order_relaxed);
    if (const uint32_t want = g_cap_request.exchange(0, std::memory_order_acq_rel)) {
        // F8 with x2 on: readback buffers for the burst, made off this thread (one per present).
        if (c->cap.state != 0 || c->cap.maker.joinable()) set_live_text(g_cap_text, "Presented-picture capture is already running.", sizeof g_cap_text);
        else {
            c->cap.triples = want;
            const uint32_t per_job = live_wanted() + 1; // each job: its generated picture(s), then its real frame
            c->cap.used = 0;
            c->cap.w = c->desc.BufferDesc.Width; c->cap.h = c->desc.BufferDesc.Height; c->cap.format = c->desc.BufferDesc.Format;
            D3D12_RESOURCE_DESC td{};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = c->cap.w; td.Height = c->cap.h; td.DepthOrArraySize = 1; td.MipLevels = 1;
            td.Format = c->cap.format; td.SampleDesc.Count = 1;
            UINT64 total = 0;
            c->device->GetCopyableFootprints(&td, 0, 1, 0, &c->cap.fp, nullptr, nullptr, &total);
            c->cap.shots.assign(size_t(want) * per_job + 1, CaptureShot{});
            c->cap.made.store(false); c->cap.failed.store(false);
            if (!c->cap.fence && FAILED(c->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&c->cap.fence)))) c->cap.fence.Reset();
            char text[220];
            snprintf(text, sizeof text, "Presented-picture capture: preparing %u pictures (%.0f MB of memory, the same on disk).", want * per_job + 1,
                     double(total) * double(want * per_job + 1) / (1024.0 * 1024.0));
            set_live_text(g_cap_text, text, sizeof g_cap_text);
            na::eventlog::Emit("fg_capture", "%s", text);
            c->cap.state = 1;
            ID3D12Device* device = c->device.Get();
            Capture* cap = &c->cap;
            cap->maker = std::thread([cap, device, total] {
                D3D12_HEAP_PROPERTIES hp{};
                hp.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
                bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                bool ok = cap->fence != nullptr;
                for (auto& shot : cap->shots)
                    if (ok) ok = SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&shot.buffer)));
                if (!ok) {
                    for (auto& shot : cap->shots) shot.buffer.Reset();
                    set_live_text(g_cap_text, "Presented-picture capture failed: not enough memory for the readback buffers.", sizeof g_cap_text);
                    cap->failed.store(true, std::memory_order_release);
                    return;
                }
                set_live_text(g_cap_text, "Presented-picture capture: waiting for the next frame with a generated picture.", sizeof g_cap_text);
                cap->made.store(true, std::memory_order_release);
            });
        }
    }

    // Render-small: the upscaler turns the render-size picture into the native slot texture on
    // the game's queue (its own list, executed before ours), then the menu draws on it.
    auto delivered_picture = a.picture;
    struct Over { // whichever way this Present ends
        nr::GameFrame picture;
        ~Over() { fg::PictureShown(picture); PictureOver(); }
    } const over{{!delivered_picture.owns_temporal_inputs ? nr::FrameSource::External :
                  delivered_picture.native11 ? nr::FrameSource::Dx11 : nr::FrameSource::Dx12, delivered_picture.ordinal}};
    bool upscaled = false;
    bool scaled_hudfree = false; // the upscaler wrote this slot's HUD-free picture
    bool scaled_missed = false; // render-small: no DLSS on this frame (not upscaled, or stretched by the upscaler)
    ID3D12Resource* scaled_hudfree_target = nullptr; // where the upscaler was asked to write it
    bool scaled_hudfree_fg = false;                  // that is this slot's own texture, Frame Generation's input
    bool scaled_hud_searching = false; // the copy point is still being searched for: Frame Generation waits, Neural Rendering works on the whole picture meanwhile
    s.has_hud_proof = false;
    if (c->scaled) {
        // Frame Generation runs on the full-size picture after the upscale: the upscaler is asked for the same picture
        // without the game's interface (copied into this slot's HUD-free texture before the interface is laid back on).
        const UpscaleFn fn = g_upscale.load(std::memory_order_acquire);
        // Neural Rendering works on that same picture without the interface; while Frame Generation is off (or has no
        // textures yet) the upscaler writes it into a texture of Neural Rendering's own.
        const bool fg_target = live && want_fg && s.hudfree;
        const bool nr_wants = !fg_target && nr::Requested(settings::Get()) && settings::EffectsReady() && nr::HasRuntime() &&
                              !dlss::NvidiaProductsHeld();
        t_upscale_hudfree = fg_target ? s.hudfree.Get() : nr_wants ? nr_small_target(s.real_copy.Get()) : nullptr;
        scaled_hudfree_target = t_upscale_hudfree;
        scaled_hudfree_fg = fg_target;
        // Preserve the ordinary whole-picture route when no separation was
        // found, but leave a failed allocation or composition untouched.
        t_nr_small_refused = nr_wants && !t_upscale_hudfree;
        t_upscale_native = false;
        t_upscale_picture = delivered_picture.owns_temporal_inputs ? delivered_picture.ordinal : 0;
        t_upscale_proof = s.hud_proof.Get();
        t_upscale_hudfree_written = t_upscale_hud_searching = t_upscale_missed = false;
        const na::stall::Step scaling("level: making the full-size picture from the small one");
        upscaled = fn && fn(a.queue, src, c->pw, c->ph, s.real_copy.Get(), c->desc.BufferDesc.Width, c->desc.BufferDesc.Height,
                            a.hdr, g_upscale_user.load(std::memory_order_acquire));
        const bool hudfree_written = upscaled && !t_nr_small_refused && t_upscale_hudfree && t_upscale_hudfree_written &&
                                     (!t_upscale_native || t_upscale_proof);
        s.has_hud_proof = hudfree_written && t_upscale_native;
        t_upscale_proof = nullptr;
        if (!hudfree_written) scaled_hudfree_target = nullptr;
        scaled_hudfree = hudfree_written && scaled_hudfree_fg; // Frame Generation's: only its own texture counts
        scaled_hud_searching = upscaled && t_upscale_hud_searching;
        scaled_missed = !upscaled || t_upscale_missed;
        t_upscale_hudfree = nullptr;
        if (upscaled) {
            g_upscaled.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_upscale_failed.fetch_add(1, std::memory_order_relaxed);
            delivered_picture.submitted = false; // plain fallback carries no successful reconstruction
            want_fg = false;
        }
    }
    // A miss repeats a frame (render-small without DLSS on this frame: the frames around a level switch, before the
    // game's buffers or DLSS have this frame's size, depth and motion): nothing new is presented, so the last full-size
    // picture stays on screen, instead of a stretched one. The game's proxy still moves on as after any Present.
    if (c->scaled && scaled_missed && c->shown_full && c->miss_repeats < kMissRepeats) {
        ++c->miss_repeats;
        g_miss_repeated.fetch_add(1, std::memory_order_relaxed);
        // The game's picture is counted although it is not shown: Frame Generation, the steadying and the interface pass
        // pair only pictures whose numbers follow each other, and the ones on both sides of this gap are not neighbours.
        ++c->frame_id;
        const auto render_done = signal_progress(*c, a.queue);
        auto pq = display_queue(*c);
        if (render_done == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
        if (c->queues_bound) {
            const HRESULT wait = pq->Wait(c->fence.Get(), render_done);
            if (FAILED(wait)) return wait;
        }
        release_slot(*c, s, pq);
        if (c->queues_bound && source_index < c->proxy_reads.size()) c->proxy_reads[source_index] = s.free_fence.load(std::memory_order_acquire);
        if (a.picture_result) a.picture_result(a.picture, false); // not shown
        return advance_proxy(*c, a.queue);
    }
    if (!c->scaled || !scaled_missed) c->miss_repeats = 0;
    c->shown_full = true;
    if (c->scaled && upscaled) { // the full-size picture: Neural Rendering, then the menu on it
        // Neural Rendering works on the upscaler's full-size picture without the interface and the interface is put
        // back exactly; with Frame Generation on, that processed picture becomes its input, so real and generated
        // pictures carry the same Neural Rendering. The same on both APIs: the frame callback (DX12) and the direct call
        // (native DX11, whose frame work is done before Present) reach the same NeuralRendering.
        t_nr_small = true;
        t_nr_small_hf = scaled_hudfree_target;
        t_nr_small_fg = scaled_hudfree_fg;
        t_nr_small_proof = s.has_hud_proof ? s.hud_proof.Get() : nullptr;
        if (t_upscale_native && !s.has_hud_proof) t_nr_small_refused = true;
        if (a.frame) a.frame(a.queue, s.real_copy.Get(), a.user);
        else {
            const auto source = !delivered_picture.owns_temporal_inputs ? nr::FrameSource::External :
                                delivered_picture.native11 ? nr::FrameSource::Dx11 : nr::FrameSource::Dx12;
            const bool submitted = delivered_picture.swapchain == a.sc && delivered_picture.submitted &&
                                   !delivered_picture.stale_recording;
            NeuralRendering(a.queue, s.real_copy.Get(), a.color_space, {source, delivered_picture.ordinal, submitted});
        }
        t_nr_small = t_nr_small_fg = t_nr_small_refused = false;
        t_nr_small_proof = nullptr;
        t_nr_small_hf = nullptr;
        if (a.menu) a.menu(a.sc, a.queue, s.real_copy.Get(), a.user);
    }
    // A failed upscale must never enqueue the previous contents of this slot.
    const auto abandon_slot = [&](HRESULT failure) {
        const auto render_done = signal_progress(*c, a.queue);
        auto pq = display_queue(*c);
        if (render_done == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
        if (c->queues_bound) {
            const HRESULT wait = pq->Wait(c->fence.Get(), render_done);
            if (FAILED(wait)) return wait;
        }
        release_slot(*c, s, pq);
        ++c->frame_id; // not shown: the next picture is no neighbour of the last one
        return failure;
    };
    HRESULT recorded = s.alloc_gen->Reset();
    if (SUCCEEDED(recorded)) recorded = c->list_gen->Reset(s.alloc_gen.Get(), nullptr);
    if (FAILED(recorded)) return abandon_slot(recorded);
    c->list_gen->EndQuery(c->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, si * kQueriesPerSlot);
    if (c->scaled && upscaled) {
        const auto back = transition(s.real_copy.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        c->list_gen->ResourceBarrier(1, &back);
    } else if (c->scaled && (c->pw != c->desc.BufferDesc.Width || c->ph != c->desc.BufferDesc.Height)) {
        using namespace na::j2;
        auto* out = s.real_copy.Get();
        const auto format = c->desc.BufferDesc.Format;
        const D3D12_RESOURCE_BARRIER read[] = {
            transition(src, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            transition(out, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
        };
        c->list_gen->ResourceBarrier(2, read);
        if (!take_enlarger(*c) || !c->spatial_fallback.Dispatch(c->device.Get(), c->list_gen.Get(), src, format, c->pw, c->ph, out, format,
                                          c->desc.BufferDesc.Width, c->desc.BufferDesc.Height, a.hdr, 0.f, si)) {
            c->enlarger_refused = !c->enlarger;
            recorded = c->list_gen->Close(); // unsubmitted: the real picture is still in the proxy
            return abandon_slot(FAILED(recorded) ? recorded : DXGI_ERROR_WAS_STILL_DRAWING);
        }
        D3D12_RESOURCE_BARRIER written{};
        written.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        written.UAV.pResource = out;
        c->list_gen->ResourceBarrier(1, &written);
        sharpen::RecordPicture(c->device.Get(), c->stretched_sharpening, c->list_gen.Get(), out, a.hdr, si, kSlots);
        const D3D12_RESOURCE_BARRIER restore[] = {
            transition(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            transition(src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PRESENT)
        };
        c->list_gen->ResourceBarrier(2, restore);
        want_fg = false;
    } else {
        D3D12_RESOURCE_BARRIER pre[2] = {transition(src, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                         transition(s.real_copy.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST)};
        c->list_gen->ResourceBarrier(2, pre);
        c->list_gen->CopyResource(s.real_copy.Get(), src);
        D3D12_RESOURCE_BARRIER post[2] = {transition(src, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT),
                                          transition(s.real_copy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)};
        c->list_gen->ResourceBarrier(2, post);
    }
    if (g_shown_armed.exchange(false, std::memory_order_acq_rel)) copy_shown_for_test(*c, s.real_copy.Get());
    // Render-small without DLSS on this frame (the frames around a level switch, before DLSS has this frame's depth and
    // motion): the menu still draws at full size on the full-size picture. The stretched (or copied) picture is
    // submitted first, the menu draws on it on the game's queue, then this list goes on from the same allocator (its
    // first part is in flight, not reset).
    if (c->scaled && !upscaled && a.menu) {
        auto* out = s.real_copy.Get();
        const auto to_present = transition(out, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PRESENT);
        c->list_gen->ResourceBarrier(1, &to_present);
        recorded = c->list_gen->Close();
        if (FAILED(recorded)) return abandon_slot(recorded);
        ID3D12CommandList* stretched[] = {c->list_gen.Get()};
        {
            const na::stall::Step taking("presenter: Windows and the driver taking its work");
            a.queue->ExecuteCommandLists(1, stretched);
        }
        a.menu(a.sc, a.queue, out, a.user);
        g_stretch_menu.fetch_add(1, std::memory_order_relaxed);
        recorded = c->list_gen->Reset(s.alloc_gen.Get(), nullptr);
        if (FAILED(recorded)) return abandon_slot(recorded);
        const auto back = transition(out, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        c->list_gen->ResourceBarrier(1, &back);
    }
    // Live x2 (T2): Frame Generation is given this frame's HUD-free picture as its back buffer.
    // Without one there is nothing safe to generate from: this frame shows the real picture only.
    ID3D12Resource* gen_color = s.real_copy.Get();
    s.live_split = live;
    s.hudfree_used = false;
    auto frame_info = [&]() {
        fg::FrameInfo fi{};
        if (delivered_picture.owns_temporal_inputs)
            fi.picture = {delivered_picture.native11 ? nr::FrameSource::Dx11 : nr::FrameSource::Dx12, delivered_picture.ordinal};
        fi.submitted_scene = delivered_picture.swapchain == a.sc && delivered_picture.submitted &&
                             !delivered_picture.stale_recording;
        fi.queue = a.queue;
        fi.format = c->desc.BufferDesc.Format;
        fi.width = c->desc.BufferDesc.Width;
        fi.height = c->desc.BufferDesc.Height;
        fi.hdr = a.hdr;
        return fi;
    };
    const bool warm_candidate = live && want_fg;
    bool measured_coverage = false;
    bool nr_judges_hud = false;
    if (live) {
        c->list_gen->EndQuery(c->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, si * kQueriesPerSlot + kLiveQuery);
        const char* why = nullptr;
        const HudFreeFn provider = g_hudfree_fn.load(std::memory_order_acquire);
        D3D12_RESOURCE_STATES hf_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        ID3D12Resource* hf = nullptr;
        ComPtr<ID3D12Resource> hf_hold; // Neural Rendering's working picture stays alive while this list is recorded
        bool hf_from_nr = false;
        {
            // Neural Rendering already took this frame's (one-shot) HUD-free picture: the processed one when it ran,
            // the game's own otherwise.
            std::lock_guard<std::mutex> nl(g_nr.m);
            if (!c->scaled && g_nr.taken && g_nr.frame == src) {
                hf_from_nr = true;
                nr_judges_hud = g_nr.judges_hud;
                hf_hold = g_nr.hf;
                hf = hf_hold.Get();
                hf_state = g_nr.hf_state;
                why = g_nr.why[0] ? g_nr.why : nullptr;
                g_nr.taken = false;
            }
        }
        // Render-small: the game's own HUD-free picture is render size; the upscaler made the full-size one (it read the
        // one-shot picture itself), so nothing is asked of the provider here.
        if (c->scaled) {
            hf = nullptr;
            if (!scaled_hudfree)
                why = upscaled ? "the interface could not be kept apart from the picture in the upscale at this level"
                               : "this frame was not upscaled";
        } else if (!hf_from_nr) hf = provider ? provider(&why, &hf_state) : nullptr;
        if (!want_fg) set_live_text(g_hudfree_text, ""); // a menu or an Off frame: the HUD-free reason no longer applies
        if (want_fg && scaled_hud_searching) {
            set_live_text(g_hudfree_text, "");
            hold_generated(*c);
            want_fg = false;
            g_skip_hud_search.fetch_add(1, std::memory_order_relaxed);
            fg::NotePaused("Frame Generation preparing: finding where the game's interface starts; real frames are shown meanwhile.");
        }
        if (want_fg) {
            if ((hf || scaled_hudfree) && s.hudfree) {
                if (hf) {
                    D3D12_RESOURCE_BARRIER pre[2] = {transition(hf, hf_state, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                                     transition(s.hudfree.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST)};
                    c->list_gen->ResourceBarrier(2, pre);
                    c->list_gen->CopyResource(s.hudfree.Get(), hf);
                    D3D12_RESOURCE_BARRIER post[2] = {transition(hf, D3D12_RESOURCE_STATE_COPY_SOURCE, hf_state),
                                                      transition(s.hudfree.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)};
                    c->list_gen->ResourceBarrier(2, post);
                }
                gen_color = s.hudfree.Get();
                live_first("HUD-free picture used as Frame Generation's input", true, nullptr);
                s.hudfree_used = true;
                const auto judge = g_hudcover_fn.load(std::memory_order_acquire);
                // Render-small: the upscale has checked its separation itself, at the size drawn (fg/small_hud.hpp).
                if (judge && !nr_judges_hud && !c->scaled) {
                    // Judge the two real pictures before interpolation. A held frame, missing motion,
                    // or screen-fixed HUD can then supply the next observation on its own.
                    const uint64_t epoch = g_hud_epoch.load(std::memory_order_relaxed);
                    const uint32_t encoding = na::color::ShaderMode(na::color::ForStoredPicture(c->desc.BufferDesc.Format, a.hdr));
                    uint32_t decision = judge(0, 0, 0);
                    HudSample sample;
                    bool consumed = false;
                    const uint64_t completed = c->fence->GetCompletedValue();
                    if (c->coverage_fence && completed != UINT64_MAX && completed >= c->coverage_fence) {
                        c->coverage_fence = 0;
                        if (c->coverage_valid && c->coverage_epoch == epoch &&
                            c->coverage_encoding == encoding && sample.Read(c->paste)) {
                            decision = judge_sample(judge, sample);
                            consumed = true;
                        }
                        c->coverage_valid = false;
                    }
                    // An established separation can warp generated frames if it
                    // starts leaking. Keep its damage check available even when
                    // the budget for ordinary quality comparisons is in use.
                    const bool damage_check = decision == na::fglive::kCoverShow;
                    // Consecutive probes are safe only while the exact same copy point is being tested.
                    const bool repeat = (decision == na::fglive::kCoverHold || decision == na::fglive::kCoverLeak) && epoch == g_hud_epoch.load(std::memory_order_relaxed);
                    if (completed != UINT64_MAX && (!consumed || repeat) && !c->coverage_fence && decision != na::fglive::kCoverDropped &&
                        na::referee_ledger::MayLook(damage_check, damage_check)) {
                        measured_coverage = c->paste.MeasureCoverage(c->list_gen.Get(), s.real_copy.Get(), s.hudfree.Get(),
                            c->desc.BufferDesc.Width, c->desc.BufferDesc.Height, c->desc.BufferDesc.Format, encoding);
                        if (measured_coverage) {
                            c->coverage_epoch = epoch;
                            c->coverage_valid = true;
                            c->coverage_encoding = encoding;
                        }
                    }
                    if (decision != na::fglive::kCoverShow) {
                        hold_generated(*c);
                        want_fg = false;
                        g_skip_hud_search.fetch_add(1, std::memory_order_relaxed);
                        fg::NotePaused("Frame Generation preparing: finding where the game's interface starts; real frames are shown meanwhile.");
                    }
                } else {
                    // Another judge took over. Let any in-flight readback retire before reuse.
                    c->coverage_valid = false;
                }
                set_live_text(g_hudfree_text, "");
            } else {
                char text[112];
                snprintf(text, sizeof text, "No generated picture this frame: %s", why ? why : "the HUD-free picture is not ready.");
                set_live_text(g_hudfree_text, why ? why : "the picture without the HUD could not be made");
                fg::NotePaused(text);
                live_first("HUD-free picture used as Frame Generation's input", false, text);
                g_skip_hudfree.fetch_add(1, std::memory_order_relaxed);
                hold_generated(*c);
                want_fg = false;
            }
        }
        c->list_gen->EndQuery(c->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, si * kQueriesPerSlot + kLiveQuery + 1);
    }
    uint32_t count = 0;
    if (warm_candidate && !want_fg) {
        LONGLONG idle = 0;
        c->activation.compare_exchange_strong(idle, now.QuadPart);
        fg::PrepareDuringSearch(c->device.Get(), frame_info());
    }
    const bool use_fsr = want_fg && dlss::UsingFsr316();
    const bool read_runtime_veto = want_fg && !use_fsr;
    if (want_fg) {
        auto fi = frame_info();
        fi.color = gen_color;
        fi.min_luminance = c->min_luminance; fi.max_luminance = c->max_luminance;
        fi.base_frame_ms = c->render_ms > 0.f ? c->render_ms : c->frame_ms; // A74 review: the game's own time, not our blocking
        float hz_override = g_display_hz_override.load(std::memory_order_relaxed);
        fi.display_hz = hz_override > 0.f ? hz_override : c->display_hz.load();
        fi.frame_id = c->frame_id;
        fi.disable_flag = read_runtime_veto ? s.veto.Get() : nullptr;
        ID3D12Resource* outs[kMaxGenerated];
        for (uint32_t i = 0; i < kMaxGenerated; ++i) outs[i] = s.interp[i].Get();
        // NGX can veto a generated picture. The FSR provider has no such output.
        if (read_runtime_veto) {
            D3D12_RESOURCE_BARRIER b0 = transition(s.veto.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
            c->list_gen->ResourceBarrier(1, &b0);
            // One 32-bit zero written by the command list itself (no upload heap needed).
            D3D12_WRITEBUFFERIMMEDIATE_PARAMETER wp{s.veto->GetGPUVirtualAddress(), 0u};
            D3D12_WRITEBUFFERIMMEDIATE_MODE wm = D3D12_WRITEBUFFERIMMEDIATE_MODE_DEFAULT;
            ComPtr<ID3D12GraphicsCommandList2> l2;
            if (SUCCEEDED(c->list_gen.As(&l2))) l2->WriteBufferImmediate(1, &wp, &wm);
            D3D12_RESOURCE_BARRIER b2 = transition(s.veto.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            c->list_gen->ResourceBarrier(1, &b2);
        }
        const uint32_t capacity = live ? (c->live_interps < na::fglive::kMaxGeneratedThisBuild ? c->live_interps : na::fglive::kMaxGeneratedThisBuild) : kMaxGenerated;
        const auto record_start = GetTickCount64();
        na::stall::Step generate_step("Frame Generation: recording its work");
        count = fg::Generate(c->list_gen.Get(), c->device.Get(), fi, outs, capacity);
        generate_step.End();
        const auto record_ms = GetTickCount64() - record_start;
        if (record_ms >= 100)
            na::eventlog::Emit("fg_live", "recording Frame Generation took %llu ms; generated=%u",
                              static_cast<unsigned long long>(record_ms), count);
        if (live) {
            c->list_gen->EndQuery(c->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, si * kQueriesPerSlot + kLiveQuery + 2);
            // Still-area steadying: on the generated picture, before the HUD paste, from the two
            // consecutive real HUD-free frames. Only a valid pair: anything else shows the unmodified picture.
            s.steady_ran = false;
            const uint32_t picture = na::color::ShaderMode(na::color::ForStoredPicture(fi.format, fi.hdr)); // SDR / PQ / linear FP16
            if (count) {
                const fg::UsedMotion um = fg::LastUsedMotion();
                const uint64_t prev_id = c->steady_prev_id, epoch = g_hud_epoch.load(std::memory_order_relaxed);
                Slot& older = c->slots[(si + kSlots - 1) % kSlots];
                const char* drop = nullptr;
                if (!na::settings::Get().fg_steady.load(std::memory_order_relaxed)) { g_steady_off.fetch_add(1, std::memory_order_relaxed); }
                else if (!g_steady_ready.load(std::memory_order_acquire)) { g_drop_refused.fetch_add(1, std::memory_order_relaxed); drop = "refused"; }
                else if (c->steady_resized) { g_drop_resize.fetch_add(1, std::memory_order_relaxed); drop = "resize"; }
                else if (prev_id == UINT64_MAX || prev_id + 1 != c->frame_id || !older.hudfree) { g_drop_gap.fetch_add(1, std::memory_order_relaxed); drop = "gap"; }
                else if (c->steady_prev_epoch != epoch) { g_drop_relearn.fetch_add(1, std::memory_order_relaxed); drop = "HUD relearned"; }
                else if (um.reset || um.frame_id != c->frame_id) { g_drop_reset.fetch_add(1, std::memory_order_relaxed); drop = "history reset"; }
                else if (!um.filled) { g_drop_motion.fetch_add(1, std::memory_order_relaxed); drop = "no motion guide"; }
                else {
                    // Use the same display time as the HUD paste, including both x3 phases.
                    const uint32_t page = static_cast<uint32_t>((c->frame_id * na::fglive::kMaxGeneratedThisBuild) % na::fg::SteadyPass::kPages);
                    bool steadied = true;
                    for (uint32_t i = 0; i < count && steadied; ++i)
                        steadied = g_steady.Record(c->list_gen.Get(), outs[i], older.hudfree.Get(), s.hudfree.Get(), um.filled, fi.width, fi.height,
                                                   um.mv_scale_x, um.mv_scale_y, (page + i) % na::fg::SteadyPass::kPages, picture,
                                                   float(i + 1) / float(count + 1));
                    if (steadied) {
                        s.steady_ran = true;
                        s.steady_page = page;
                        s.steady_pixels = fi.width * fi.height;
                        g_steady_frames.fetch_add(1, std::memory_order_relaxed);
                        live_first("still-area steadying applied", true, nullptr);
                    }
                }
                if (drop) live_first("still-area steadying used a frame pair", false, drop);
            }
            c->list_gen->EndQuery(c->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, si * kQueriesPerSlot + kLiveQuery + 3);
            // VARIANT: hudpaste/moves-with-scene (default) | hudpaste/screen-fixed
            // Interface that moves with the scene (map names drawn after the hand-over) is placed at each
            // generated picture's time; screen-fixed interface is pasted the T2 way, exactly, on top. Without a
            // continuous pair of real frames (or with the variant off) everything is pasted the T2 way.
            bool moving_paste = false, scored = false;
            if (count) {
                const fg::UsedMotion um = fg::LastUsedMotion();
                Slot& older = c->slots[(si + kSlots - 1) % kSlots];
                const char* fallback = nullptr;
                if (!na::settings::Get().fg_hud_move.load(std::memory_order_relaxed)) fallback = "off";
                else if (!g_move_ready.load(std::memory_order_acquire)) fallback = "off";
                else if (c->steady_resized) fallback = "size";
                else if (c->steady_prev_id == UINT64_MAX || c->steady_prev_id + 1 != c->frame_id || !older.hudfree || !older.real_copy ||
                         c->steady_prev_epoch != g_hud_epoch.load(std::memory_order_relaxed)) fallback = "pair";
                else if (um.reset || um.frame_id != c->frame_id) fallback = "reset";
                else if (!um.filled) fallback = "motion";
                if (!fallback && g_move.Classify(c->list_gen.Get(), s.real_copy.Get(), s.hudfree.Get(), older.real_copy.Get(), older.hudfree.Get(),
                                                 um.filled, um.mv_scale_x, um.mv_scale_y, fi.width, fi.height, fi.format, picture, c->frame_id)) {
                    moving_paste = scored = true;
                    for (uint32_t i = 0; i < count && moving_paste; ++i)
                        moving_paste = g_move.Paste(c->list_gen.Get(), outs[i], s.real_copy.Get(), s.hudfree.Get(), um.filled, um.mv_scale_x,
                                                    um.mv_scale_y, float(i + 1) / float(count + 1), fi.width, fi.height, fi.format, picture,
                                                    older.real_copy.Get(), older.hudfree.Get());
                    // A pause's blur that is not told apart yet is no interface that moves: the drawn picture is shown, whole.
                    for (uint32_t i = 0; i < count && moving_paste; ++i)
                        c->paste.Record(c->list_gen.Get(), outs[i], s.real_copy.Get(), s.hudfree.Get(), fi.width, fi.height, fi.format,
                                        static_cast<uint32_t>((c->frame_id * kMaxGenerated + i) % na::fg::HudPaste::kPages), picture, na::fg::HudPaste::Layer::Whole);
                    if (!moving_paste) { count = 0; live_first("HUD pasted onto the generated picture", false, "the moving-interface paste failed; the picture is not shown"); }
                    else live_first("interface that moves with the scene placed at the generated picture's time", true, nullptr);
                } else {
                    g_move.Forget();
                    g_move.NoteFallback(fallback ? fallback : "size");
                }

            }
            if (!scored) g_move.Loosen(); // nothing generated (a restart): the pairs are broken
            // T2: the newer real frame's HUD, exactly, through its own HUD mask.
            // A generated picture whose HUD could not be pasted is never shown (it would carry a warped HUD).
            for (uint32_t i = 0; i < count && !moving_paste; ++i)
                if (!c->paste.Record(c->list_gen.Get(), outs[i], s.real_copy.Get(), s.hudfree.Get(), fi.width, fi.height, fi.format,
                                    static_cast<uint32_t>((c->frame_id * kMaxGenerated + i) % na::fg::HudPaste::kPages), picture)) {
                    live_first("HUD pasted onto the generated picture", false, "the paste pass is not ready; the picture is not shown");
                    count = 0;
                    break;
                }
            if (count) {
                live_first("HUD pasted onto the generated picture", true, nullptr);
                g_last_generated_tick.store(GetTickCount64(), std::memory_order_relaxed);
            }
        }
        if (count && read_runtime_veto) { // copy NGX's answer out for the present thread
            D3D12_RESOURCE_BARRIER b3 = transition(s.veto.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            c->list_gen->ResourceBarrier(1, &b3);
            c->list_gen->CopyBufferRegion(s.veto_readback.Get(), 0, s.veto.Get(), 0, 4);
            D3D12_RESOURCE_BARRIER b4 = transition(s.veto.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            c->list_gen->ResourceBarrier(1, &b4);
        }
    }
    // The render queue copies these results before either slot can be
    // overwritten. Keep byte zero for the driver's independent veto.
    const auto& previous = c->slots[(si + kSlots - 1) % kSlots];
    const bool check_hud = count && s.has_hud_proof;
    const bool check_previous_hud = count && previous.has_hud_proof &&
        c->steady_prev_id != UINT64_MAX && c->steady_prev_id + 1 == c->frame_id;
    if (check_hud) c->list_gen->CopyBufferRegion(s.veto_readback.Get(), 4, s.hud_proof.Get(), 0, 4);
    if (check_previous_hud) c->list_gen->CopyBufferRegion(s.veto_readback.Get(), 8, previous.hud_proof.Get(), 0, 4);
    s.cut_word = count ? fg::CutWord() : nullptr;
    if (s.cut_word) c->list_gen->CopyBufferRegion(s.veto_readback.Get(), 12, s.cut_word.Get(), 0, 4);
    c->list_gen->EndQuery(c->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, si * kQueriesPerSlot + 1);
    c->list_gen->ResolveQueryData(c->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, si * kQueriesPerSlot, 2, c->query_readback.Get(), si * kQueriesPerSlot*sizeof(UINT64));
    if (live) {
        if (!want_fg) { // generation was skipped: its timing marks still need values to resolve
            g_move.Forget();
            c->list_gen->EndQuery(c->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, si * kQueriesPerSlot + kLiveQuery + 2);
            c->list_gen->EndQuery(c->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, si * kQueriesPerSlot + kLiveQuery + 3);
            s.steady_ran = false;
        }
        c->list_gen->ResolveQueryData(c->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, si * kQueriesPerSlot + kLiveQuery, 4, c->query_readback.Get(),
                                      (si * kQueriesPerSlot + kLiveQuery) * sizeof(UINT64));
    }
    recorded = c->list_gen->Close();
    if (FAILED(recorded)) return abandon_slot(recorded);
    if (live) { // this slot's HUD-free picture is the next frame's older one (only when it was made this frame)
        c->steady_prev_id = s.hudfree_used ? c->frame_id : UINT64_MAX;
        c->steady_prev_epoch = g_hud_epoch.load(std::memory_order_relaxed);
        if (s.hudfree_used) c->steady_resized = false;
    }
    apply_latency_locked(*c, count);
    ID3D12CommandList* lists[] = {c->list_gen.Get()};
    {
        const na::stall::Step taking("presenter: Windows and the driver taking its work");
        a.queue->ExecuteCommandLists(1, lists);
    }
    UINT64 gen_value = signal_progress(*c, a.queue);
    if (use_fsr) fg::SubmittedGeneration(c->list_gen.Get(), c->fence.Get(), gen_value);
    if (measured_coverage) c->coverage_fence = gen_value;
    s.gen_fence.store(gen_value, std::memory_order_release);
    if (gen_value == UINT64_MAX) return c->last_hr.load();
    c->frame_id++;
    if (inline_request) {
        auto pq = display_queue(*c);
        if (c->queues_bound) {
            const HRESULT wait = pq->Wait(c->fence.Get(), gen_value);
            if (FAILED(wait)) return wait;
        }
        UINT sync = a.sync, flags = a.flags;
        ApplyScreenSync(c->desc, sync, flags);
        const HRESULT hr = present_texture(*c, pq, s.real_copy.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                           s.alloc_present[0].Get(), sync, flags, false,
                                           UINT_MAX, -1, nullptr, &delivered_picture, a.picture_result, a.pp);
        release_slot(*c, s, pq);
        if (hr != S_OK) return hr;
        return advance_proxy(*c, a.queue);
    }
    const HRESULT reuse=advance_proxy(*c,a.queue);

    // Keep one owner even for menu frames, a runtime veto, or FG being turned
    // off. Those are zero-interpolation jobs, not a thread handoff in DXGI.
    g_thread_mode.store(1, std::memory_order_relaxed);
    Job job;
    job.slot = si;
    job.count = count;
    job.read_runtime_veto = read_runtime_veto;
    job.check_hud = check_hud;
    job.check_previous_hud = check_previous_hud;
    job.check_cut = s.cut_word != nullptr;
    job.fixed = !dynamic_fg;
    job.work_ms = c->render_ms;
    job.gpu_reuse_ms = gpu_reuse_ms;
    job.sync = a.sync;
    job.flags = a.flags;
    job.arrival = now.QuadPart;
    job.frame_ms = c->frame_ms > 0 ? c->frame_ms : 16.7f;
    if (job.count) {
        std::lock_guard referee_lock(c->referee_mutex);
        job.referee_generation = c->referee_generation;
        job.activation = c->activation.load();
    }
    job.queue = a.queue;
    job.frame_id = c->frame_id - 1; // incremented above
    job.picture = delivered_picture;
    job.picture_result = a.picture_result;
    // Driver callbacks must run outside the job lock. Failed enqueueing
    // leaves the render phase closed and never invents a Present.
    job.reflex = na::latency::TakeSubmission(a.sc);
    if (job.reflex.frame && na::latency::UsesFramePacer())
        na::latency::PacerGeneration(job.reflex, c->fence.Get(), gen_value, job.count);
    unsigned queued_ahead = 0;
    {
        std::unique_lock<std::mutex> jl(c->jm);
        LARGE_INTEGER b0, b1;
        QueryPerformanceCounter(&b0);
        job.submitted = b0.QuadPart;
        {
            const na::stall::Step stall("presenter: waiting for room in the list of pictures to show");
            c->jcv.wait_for(jl, std::chrono::milliseconds(1000), [&] { return c->job_w - c->job_r < kJobs; });
        }
        QueryPerformanceCounter(&b1);
        c->last_blocked_ms += 1000.f * static_cast<float>(b1.QuadPart - b0.QuadPart) / static_cast<float>(c->qpc.QuadPart);
        if (c->job_w - c->job_r >= kJobs) {
            g_dropped.fetch_add(1, std::memory_order_relaxed);
            jl.unlock();
            auto pq=display_queue(*c);
            if(c->queues_bound) pq->Wait(c->fence.Get(),gen_value);
            release_slot(*c, s, pq);
            return DXGI_ERROR_WAS_STILL_DRAWING;
        }
        job.slot_wait_ms = c->last_blocked_ms;
        queued_ahead = c->backlog;
        c->jobs[c->job_w % kJobs] = job;
        ++c->job_w;
        ++c->backlog;
    }
    if (c->queues_bound && ScreenSync() &&
        LatestFrame::Eligible(c->desc, job.fixed, job.count, job.sync, job.flags, c->cap.state == 3))
        na::latency::LatestFrameQueued(a.sc);
    na::latency::PacerEnqueued(job.reflex, queued_ahead, c->last_blocked_ms);
    c->jcv.notify_all();
    return FAILED(reuse) ? reuse : S_OK; // this job was queued; its real result belongs to its eventual handoff
}

Stats GetStats()
{
    Stats s{};
    s.enabled = Enabled() ? 1u : 0u;
    s.proxied = g_proxied.load(std::memory_order_relaxed);
    s.thread_mode = g_thread_mode.load(std::memory_order_relaxed);
    s.real_present_thread = g_real_present_caller.load();
    uint32_t backlog = 0;
    for (Chain& c : g_chains) {
        std::lock_guard<std::mutex> lock(c.jm);
        backlog += c.backlog;
    }
    s.backlog = backlog;
    s.presents_game = g_presents_game.load(std::memory_order_relaxed);
    s.presents_real = g_presents_real.load(std::memory_order_relaxed);
    s.generated_shown = g_generated_shown.load(std::memory_order_relaxed);
    s.dropped = g_dropped.load(std::memory_order_relaxed);
    s.late = g_late.load(std::memory_order_relaxed);
    s.vetoed = g_vetoed.load(std::memory_order_relaxed);
    s.generated_dropped = g_generated_dropped.load(std::memory_order_relaxed);
    s.chain_releases = g_chain_releases.load(std::memory_order_relaxed);
    s.orphaned = g_orphaned.load(std::memory_order_relaxed);
    for (Chain& c : g_chains) // A74: diagnostics only (no lock): which kind of chain the game made
        if (c.sc && c.ready) { s.chain_flags = c.desc.Flags; break; }
    for (Chain& c : g_chains) {
        std::unique_lock<std::mutex> lock(c.m, std::try_to_lock);
        if (!lock.owns_lock() || !c.ready) continue;
        s.gpu_submitted = c.last_signal.load();
        s.gpu_completed = c.fence ? c.fence->GetCompletedValue() : 0;
        s.queried_latency_handle = reinterpret_cast<uintptr_t>(c.queried_latency_handle);
        s.independent_queue=c.queues_bound;
        s.device_hr = c.device ? c.device->GetDeviceRemovedReason() : S_OK;
        if (s.device_hr != S_OK) na::diag::ReportIfRemoved(c.device.Get());
        for (Slot& slot : c.slots) if (slot.owned.load()) ++s.slots_owned;
        break;
    }
    { std::lock_guard<std::mutex> metrics(g_metrics_m);
      s.submit_interval = g_intervals.Read(); s.present_call = g_present_calls.Read();
      s.ready_age = g_ready_ages.Read(); s.real_age = g_real_ages.Read();
      s.gpu_first_copy=g_gpu_first_copy.Read(); s.gpu_copy_interval=g_gpu_copy_interval.Read(); }
    s.requested_sync = g_requested_sync.load(); s.requested_flags = g_requested_flags.load();
    s.base_fps = g_base_fps.load();
    s.shown_fps = g_shown_fps.load();
    s.display_hz = g_display_hz.load();
    s.fg_ms = g_fg_ms.load();
    s.fg_avg_ms = g_fg_avg_ms.load();
    s.scaled_w = g_scaled_w.load(); s.scaled_h = g_scaled_h.load();
    s.native_w = g_native_w.load(); s.native_h = g_native_h.load();
    s.upscaled = g_upscaled.load(); s.upscale_failed = g_upscale_failed.load(); s.menu_on_stretched = g_stretch_menu.load();
    s.miss_repeated = g_miss_repeated.load();
    {
        std::lock_guard<std::mutex> lock(g_reason_m);
        strncpy_s(s.reason, g_reason, _TRUNCATE);
    }
    return s;
}

namespace {
void mark_orphan(Chain& c)
{
    if (c.orphaned.exchange(true)) return;
    g_orphans_waiting.fetch_add(1, std::memory_order_release);
    g_orphaned.fetch_add(1, std::memory_order_relaxed);
}
void clear_orphan(Chain& c) { if (c.orphaned.exchange(false)) g_orphans_waiting.fetch_sub(1, std::memory_order_release); }

// Releases everything of one chain (caller holds c.m). false = the present
// thread did not stop within the timeout (state retained; call again).
bool teardown_chain_locked(Chain& c, uint32_t timeout_ms)
{
    // A chain that stays with us refuses the game its next one on the same window: the log names what it waited for.
    const auto stuck = [&](const char* step) {
        if (!timeout_ms) return false; // the once-a-second second look says nothing new
        na::eventlog::Emit("presenter", "a swap chain could not be let go: %s waited_ms=%u backlog=%u fence{done=%llu last=%llu} display{done=%llu last=%llu} device_hr=0x%08X",
                           step, timeout_ms, static_cast<unsigned>(c.backlog), static_cast<unsigned long long>(c.fence ? c.fence->GetCompletedValue() : 0),
                           static_cast<unsigned long long>(c.last_signal.load()), static_cast<unsigned long long>(c.presentation_fence ? c.presentation_fence->GetCompletedValue() : 0),
                           static_cast<unsigned long long>(c.presentation_last.load()), static_cast<unsigned>(c.device ? c.device->GetDeviceRemovedReason() : 0));
        return false;
    };
    if (c.live_prep.joinable()) c.live_prep.join(); // it writes the slots' textures
    if (!drain_locked(c, timeout_ms)) return stuck("pictures still queued");
    if (!stop_thread(c, timeout_ms)) return stuck("the present thread did not end");
    if (c.cap.maker.joinable()) c.cap.maker.join(); // F8 capture: an unfinished burst is dropped
    c.cap.shots.clear();
    c.cap.used = 0;
    c.cap.state = 0;
    if (!wait_fence(c, c.last_signal.load(), timeout_ms)) return stuck("the game's queue did not finish");
    if (!wait_presentation(c,c.presentation_last.load(),timeout_ms)) return stuck("the display queue did not finish");
    if (!c.proxies.empty()) g_proxied.fetch_sub(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> buffers_lock(c.buffers_m);
        c.proxy_count.store(0,std::memory_order_release);
        c.proxies.clear();
    }
    if (c.scaled) { g_scaled_w.store(0); g_scaled_h.store(0); c.scaled = false; }
    c.resize_proxies.clear();
    c.proxy_reads.clear();
    c.uav_ok = false;
    for (Slot& s : c.slots) {
        s.real_copy.Reset();
        for (auto& t : s.interp) t.Reset();
        s.veto.Reset();
        s.veto_readback.Reset();
        s.hud_proof.Reset();
        s.has_hud_proof = false;
        s.alloc_gen.Reset();
        for (auto& a : s.alloc_present) a.Reset();
        s.free_fence = 0;
        s.gen_fence = 0;
        s.owned = false;
    }
    c.coverage_fence = 0;
    c.coverage_valid = false;
    c.paste = {};
    c.spatial_fallback.Reset();
    c.enlarger.reset(); // a thread still making it frees it at its end
    c.enlarger_asked = c.enlarger_refused = false;
    c.list_gen.Reset();
    c.list_present.Reset();
    c.queries.Reset();
    c.query_readback.Reset();
    c.shown_readback.Reset();
    c.off_queries.Reset();
    c.off_readback.Reset();
    c.live_ready.store(false);
    c.live_off_since = 0;
    c.worker_owner = false;
    for (Slot& s : c.slots) { s.hudfree.Reset(); s.off_timed = false; s.live_split = false; }
    c.fence.Reset();
    c.presentation_fence.Reset(); c.presentation_queue.Reset();
    g_private_queues[&c-g_chains].store(nullptr,std::memory_order_release);
    c.presentation_next=1; c.presentation_last=0; c.queues_bound=false; c.stats={};
    if (c.fence_event) CloseHandle(c.fence_event);
    c.fence_event = nullptr;
    c.fence_next = 1;
    c.last_signal = 0;
    c.queue.Reset();
    // A75 review: our own Release of the chain must not come back into this
    // module. The slot is unregistered FIRST (find_chain can no longer match)
    // and the thread-local guard tells the overlay's Release detour to pass
    // straight through, whatever the count does; relocking c.m here would be
    // a deadlock (Shutdown with sc3 as the last reference).
    {
        std::lock_guard<std::mutex> gl(g_chains_m);
        c.sc = nullptr;
    }
    t_teardown_release = true;
    c.sc3.Reset(); // our one reference on the chain object
    t_teardown_release = false;
    c.device.Reset();
    c.queried_latency_handle = nullptr; // borrowed native identity, no waits or signals
    c.ready = false;
    c.queues_bound=false;
    c.virtual_index = 0;
    c.frame_id = 0;
    c.worker_owner = false;
    c.game_latency = 0;
    c.latency_applied = 0;
    c.latency_untouched = 0;
    c.frame_ms = c.shown_ms = c.render_ms = c.last_blocked_ms = 0.f;
    c.display_ceiling = {};
    c.last_arrival.QuadPart = c.last_shown.QuadPart = 0;
    c.job_w = c.job_r = c.backlog = 0;
    c.activation_count = 0; c.activation.store(0);
    clear_orphan(c); // the slot's next chain is a new one
    c.referee_held_generated = false; // the hook owns the chain and its worker has drained
    {
        std::lock_guard<std::mutex> gl(g_chains_m);
        c.sc = nullptr;
    }
    return true;
}
} // namespace

// A71 (the team B-007): how many references THIS module holds on the chain
// object itself: one (`sc3`) once the presenter is set up on it, else none.
// No back buffer is retained (see ensure_ready_locked), so when the game's
// Release leaves exactly this many, only NeuralAlias keeps the chain alive.
uint32_t HeldReferences(IDXGISwapChain* sc)
{
    if (!sc) return 0;
    std::lock_guard<std::mutex> lock(g_chains_m);
    Chain* c = find_chain(sc);
    return c && c->sc3 ? 1u : 0u;
}

// The game let go of `sc` (its Release returned HeldReferences(sc)): drop our
// reference(s) so the object is destroyed now, before the game creates a
// replacement chain for the same window. Runs on the game's thread inside
// its Release; the present thread is stopped first (it may be inside a
// Present on this chain), bounded by `timeout_ms`.
bool ReleaseChain(IDXGISwapChain* sc, uint32_t timeout_ms)
{
    if (!sc) return false;
    Chain* c = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_chains_m);
        c = find_chain(sc);
    }
    if (!c) return false;
    std::lock_guard<std::mutex> lock(c->m);
    if (c->sc != sc) return false;
    bool ok = teardown_chain_locked(*c, timeout_ms);
    if (ok) g_chain_releases.fetch_add(1, std::memory_order_relaxed);
    else mark_orphan(*c); // A75: retried later
    return ok;
}

bool OnPresentThread() { return t_present_thread; }

// Windows' own Present takes a reference on the chain for the length of the call. When the game lets go during
// it, the last Release but ours happens on the present thread. That thread must not take the chain down: it would
// wait for its own end, and for the lock of a game thread that waits for it.
void NoteLetGoOnPresentThread(IDXGISwapChain* sc)
{
    std::lock_guard<std::mutex> lock(g_chains_m);
    if (Chain* c = find_chain(sc)) mark_orphan(*c);
}

// Before a game's next chain is made: Windows refuses a second chain on one window while an old one lives.
void ReleaseOrphans(uint32_t timeout_ms, void (*gone)(IDXGISwapChain*))
{
    if (!g_orphans_waiting.load(std::memory_order_acquire) || t_present_thread) return;
    for (Chain& c : g_chains) {
        if (!c.orphaned) continue;
        IDXGISwapChain* sc = nullptr;
        {
            std::lock_guard<std::mutex> lock(c.m);
            if (!c.orphaned || !c.sc) continue;
            sc = c.sc;
            if (!teardown_chain_locked(c, timeout_ms)) continue;
            g_chain_releases.fetch_add(1, std::memory_order_relaxed);
        }
        if (gone) gone(sc);
    }
}

bool InTeardownRelease() { return t_teardown_release; }

// A75 review: a chain whose teardown timed out (present thread stuck in a
// blocking Present of an occluded window, say) stayed alive through our
// reference for ever and the game's next same-window chain would be refused
// again. Retried from every later present of any chain and from Shutdown.
void RetryOrphans()
{
    for (Chain& c : g_chains) {
        if (!c.orphaned || !c.sc) continue;
        std::unique_lock<std::mutex> lock(c.m, std::try_to_lock);
        if (!lock.owns_lock()) continue;
        // This runs inside a game's Present. A stuck old chain must not cost every later picture a
        // tenth of a second: look once a second, without waiting. The first look asks the old
        // thread to stop; a later look finds it stopped.
        const ULONGLONG now = GetTickCount64();
        if (now < c.orphan_retry_at) continue;
        c.orphan_retry_at = now + 1000;
        if (teardown_chain_locked(c, 0)) {
            g_chain_releases.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

// A chain that was destroyed without us holding anything (never set up, or
// NoteGameLatency saw it first): forget the slot.
void ForgetChain(IDXGISwapChain* sc)
{
    if (!sc) return;
    Chain* c = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_chains_m);
        c = find_chain(sc);
    }
    if (!c) return;
    std::lock_guard<std::mutex> lock(c->m);
    if (c->sc != sc || c->sc3) return; // set up chains go through ReleaseChain
    teardown_chain_locked(*c, 1000);
}

void ArmShownForTest() { g_shown_armed.store(true, std::memory_order_release); }
bool TakeShownForTest(ShownForTest* out)
{
    std::lock_guard<std::mutex> lock(g_shown_m);
    if (!out || !g_shown.pixels) return false;
    *out = std::move(g_shown);
    g_shown = {};
    return true;
}
void SetDisplayHzForTest(float hz) { g_display_hz_override.store(hz, std::memory_order_relaxed); }
void SetWorkerGateForTest(HANDLE entered, HANDLE resume)
{
    g_test_worker_entered.store(entered);
    g_test_worker_resume.store(resume, std::memory_order_release);
}

bool Shutdown(uint32_t timeout_ms)
{
    bool ok = true;
    for (Chain& c : g_chains) {
        if (!c.sc) continue;
        std::lock_guard<std::mutex> lock(c.m);
        if (!teardown_chain_locked(c, timeout_ms)) { ok = false; continue; }
    }
    if (ok) {
        fg::Shutdown();
        // NVIDIA may still be making the feature beside the game: its runtime is not let go under that call.
        if (!fg::WaitIdle(timeout_ms ? timeout_ms : 6000)) ok = false;
        g_proxied.store(0, std::memory_order_relaxed);
        g_thread_mode.store(0, std::memory_order_relaxed);
    }
    return ok;
}


} // namespace na::present
