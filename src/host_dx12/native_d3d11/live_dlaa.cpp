#include "core/picture_handover.hpp"
#include "core/asked_for.hpp"
#include "host_dx12/diag/coverage_motion.hpp"
#include "live_dlaa.hpp"
#include "shared_resources.hpp"
#include "host_dx12/fsr316/projection.hpp"
#include "core/motion_arbiter_gpu.hpp"
#include "core/frame_history.hpp"
#include "core/temporal_jitter.hpp"
#include "core/referee_camera_search.hpp"
#include "core/referee_companion.hpp"
#include "core/referee_jitter.hpp"
#include "host_dx12/diag/referee_recovery.hpp"
#include "host_dx12/diag/camera_trust.hpp"
#include "host_dx12/diag/flow_pairs.hpp"
#include "host_dx12/diag/flow_ladder.hpp"
#include "host_dx12/diag/replay_auto.hpp"
#include "host_dx12/native11/viewport_jitter.hpp"
#include "host_dx12/adapters/wwii/scene_camera.hpp"
#include "host_dx12/capture/frame_capture.hpp"
#include "host_dx12/capture/j2_capture.hpp"
#include "host_dx12/depth_format.hpp"
#include "host_dx12/world_depth_pass.hpp"
#include "host_dx12/dlss/dlss_backend.hpp"
#include "host_dx12/overlay/dlss_debug.hpp"
#include <cstdlib>
#include "host_dx12/host_boot/session.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/handover_split.hpp"
#include "host_dx12/diag/referee_ledger.hpp"
#include "host_dx12/diag/gpu_breadcrumbs.hpp"
#include "host_dx12/diag/dred.hpp"
#include "host_dx12/diag/level_change.hpp"
#include "core/first_setup.hpp"
#include "core/door.hpp"
#include "host_dx12/diag/vram_ledger.hpp"
#include "host_dx12/diag/memory_watch.hpp"
#include "host_dx12/j2/live_dlaa.hpp"
#include "host_dx12/j2/sharpen_pipeline.hpp"
#include "host_dx12/j2/unseen_motion.hpp"
#include "host_dx12/j2/compute_flow.hpp"
#include "host_dx12/j2/replay_motion.hpp"
#include "host_dx12/j2/game_motion.hpp"
#include "host_dx12/j2/j2_flow.hpp"
#include "host_dx12/gpu/recordings.hpp"
#include "host_dx12/native11/camera_pick.hpp"
#include "host_dx12/native11/centred_samples.hpp"
#include "core/stall_watch.hpp"
#include "host_dx12/game_msaa.hpp"
#include "host_dx12/native11/draw_replay.hpp"
#include "host_dx12/native11/input_provider.hpp"
#include "host_dx12/native11/textures.hpp"
#include "host_dx12/observe/producers.hpp"
#include "host_dx12/settings.hpp"
#include "host_dx12/sharpen_share.hpp"
#include "dlaa_remote/client.hpp"
#include "host_dx12/fg/frame_gen.hpp"
#include "host_dx12/nr/nr_pass.hpp"
#include "host_dx12/history.hpp"
#include "host_dx12/on12/d3d11_on12.hpp"
#include "host_dx12/fold/fold_pass.hpp"
#include "core/start_failure.hpp"
#include "host_dx12/fg/hud_paste.hpp"
#include "host_dx12/fg/small_hud.hpp"
#include "host_dx12/overlay/presenter.hpp"
#include "host_dx12/native11/full_hud.hpp"
#include "host_dx12/native11/late_overlays.hpp"
#include "host_dx12/native11/hud_free.hpp"
#include "host_dx12/color/color_space.hpp"
#include "host_dx12/native_present/small_window.hpp"
#include "core/fold_shading.hpp"
#include "core/switch_gap.hpp"
#include <d3dcompiler.h>
#include "core/shader_cache.hpp"

#include <algorithm>
#include <cstring>
#include <vector>
#include <atomic>
#include <thread>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>

namespace na::native_d3d11 {
using Microsoft::WRL::ComPtr;
namespace {
constexpr UINT kSlots = 3;
constexpr uint32_t kSlotWaitMs = 100; // longest the game's thread waits for the graphics card to free a frame slot (four frames at the 40 fps floor)
constexpr auto kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr auto kWrite = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
constexpr auto kCommon = D3D12_RESOURCE_STATE_COMMON;

enum class ViewportMotion { Normal, CameraOnly, PreferMeasured };
struct Slot {
    SharedTexture color, depth, output;
    // The sharpened picture of an upscaled frame (the world drawn small): full size, where `color` is the small one.
    SharedTexture sharp;
    ComPtr<ID3D12Resource> motion, provenance;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    // Companion route only: the recording that follows DLSS. DLSS itself then runs in another
    // program between the two, so one frame's work is two lists on the same allocator.
    ComPtr<ID3D12GraphicsCommandList> after;
    ComPtr<ID3D11Texture2D> packed_depth;
    ComPtr<ID3D11ShaderResourceView> packed_view;
    ComPtr<ID3D11UnorderedAccessView> float_view;
    DXGI_FORMAT depth_format = DXGI_FORMAT_UNKNOWN;
    uint64_t native_done = 0, effects_done = 0;
    // Draw replay: this frame's replayed positions, packed by the game's context (native11/draw_replay.hpp Pack).
    SharedTexture positions;
    ComPtr<ID3D11UnorderedAccessView> positions_view;
    SharedTexture game_motion; // this frame's copy of the game's own motion picture (made when the game has one)
    // Hand-over step 4: a refused frame whose copy back was queued first gets the game's own picture into the
    // texture the copy back reads, with this list (made at the first such refusal).
    ComPtr<ID3D12CommandAllocator> refusal_allocator;
    ComPtr<ID3D12GraphicsCommandList> refusal;
    // Smaller-window upscaling: this frame's depth for DLSS at Present, copied on our queue (the shared depth is
    // written again by D3D11 once the slot retires, which can be before the Present's work has read it).
    // NON_PIXEL_SHADER_RESOURCE at rest.
    ComPtr<ID3D12Resource> deferred_depth;
};
struct Session {
    ComPtr<ID3D11Device> native;
    ComPtr<ID3D11Device> asked; // the game's device this session was started for, also when the start failed
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    SharedFences fences;
    motion::gpu::Arbiter arbiter;
    // The game's own motion picture, as on the DX12 route (API parity): used once it is proven against the picture.
    j2::game_motion::Feed game_motion;
    ComPtr<ID3D12Device> game_motion_device; // the device `game_motion` was made (or tried) for
    bool game_motion_ok = false, game_motion_logged = false;
    DXGI_FORMAT game_motion_refused = DXGI_FORMAT_UNKNOWN; // a format this device cannot share: not tried again
    ULONGLONG game_motion_wait = 0;          // the card had no room: not tried again before this
    int game_motion_used = -2;
    uint64_t game_motion_pauses = 0;
    uint64_t game_motion_frame = 0;          // the last frame whose picture the check was given (submitted)
    ComPtr<ID3D11ComputeShader> convert_depth;
    std::unique_ptr<Slot> slots[kSlots];
    struct OldSlot { std::unique_ptr<Slot> slot; ULONGLONG since = 0; };
    std::vector<OldSlot> old_slots; // of a size no longer drawn, oldest first (FreeOldSlots)
    ViewportMotion viewport_motion[kSlots]{}; // handed to the recorder with its retired slot
    camera::CameraTracker camera;
    native11::CameraPick pick;
    camera::scene::Key selected_pair{};
    uint64_t stream = 0, scene_stream = 0, last_frame = 0; // the last delivered input identities
    uint32_t since_restart = 0;           // frames since DLSS's history last restarted (jitter/ramp-after-restart)
    uint64_t requested_jitter_frame = 0;
    float requested_jitter_x = 0.f, requested_jitter_y = 0.f;
    uint8_t requested_jitter_amount = 0;
    uint32_t format_tried = 0, format_carried = 0; // picture formats tried on this device (CarriesPicture)
    // What was ACQUIRED, kept apart from what was delivered (the correction 4, 2026-11-16): a
    // frame whose DLSS step failed after its recording was submitted has still given its picture to
    // the next pair, and a frame that was never submitted has given nothing.
    bool relative_camera = false; // last accepted pose was normalized to a world origin and relative projection
    uint64_t camera_frame = 0;     // the last frame the camera tracker was fed
    // The camera as the last delivered picture left it. A picture refused after its camera was read (no free slot, DLSS, the
    // game's TAA pass) gives nothing to the next one's history, so it must not take the camera of it away either.
    struct Camera {
        camera::CameraTracker tracker;
        native11::CameraPick pick;
        camera::scene::Key selected_pair{};
        bool relative = false;
        uint64_t frame = 0;
    } delivered_camera;
    uint64_t flow_frame = 0;       // the last frame whose picture (flow recording) was really submitted
    uint64_t last_reset_frame = 0; // the newest frame delivered with a DLSS reset
    bool measured_last = false;    // the last delivered frame's motion was measured, not from a camera
    float delivered_border = 0.f;
    neural_alias::JitterMode jitter_history{}; // established by delivered DLAA history
    bool failed = false;
    na::door::Door retry;          // a failure is tried again after a wait (core/door.hpp), not kept until restart
    char failed_why[240] = {};
    char start_why[240] = {};      // the last start's failed step with its code; empty after a start that worked
    // Draw replay (native11/draw_replay.hpp): the DX12 host's rasteriser (j2/replay_motion.hpp) on
    // this device. Each frame's positions are copied out of its slot's shared texture into one of
    // these buffers, which stays as the next frame's history; a buffer is reused once the DX12 work
    // that last read it has completed.
    j2::sharpen::Pass sharpening;
    j2::replay_motion::Pass replay;
    bool replay_tried = false;
    std::atomic<HRESULT> replay_handoff_hr{S_OK};
    struct ReplayBuffer { ComPtr<ID3D12Resource> buffer; uint64_t native_done = 0, effects_done = 0; };
    ReplayBuffer replay_buffers[3];
    int replay_prev = -1;          // the buffer holding the last submitted frame's positions (-1 none)
    uint64_t replay_prev_frame = 0;
    std::vector<observe::ReplayRecord> replay_prev_draws;
    na::replay_match::Kept replay_prev_kept; // what that frame's draws lack
    float replay_prev_border = 0.f;
    float replay_prev_held[2] = {0, 0}; // the game's own shift inside those positions
    uint64_t replay_fed_frame = 0; // the last frame DLSS got replay motion on
    // VARIANT: dlss/in-companion
    // DLSS runs in the 64-bit companion program instead of in this process (a 32-bit game cannot
    // load it). Chosen by what this build is, not by which game it is in.
    bool companion = false;
    // DLSS Quality / Performance (the fold, shared with the DX12 route: fold/fold_pass.hpp).
    na::fold::Pass fold;
    unsigned last_world_level = 0, optimal_level = 0, optimal_w = 0, optimal_h = 0;
    dlss::OptimalSettings optimal{};
    na::fold::Mode fold_next = na::fold::Mode::Off; // the level the next frame's scene is drawn for
    uint64_t fold_rate_frame = 0;                   // the frame the current shading rate was asked after
    uint64_t fold_shown_frames[na::fold::kModes]{}, fold_warm_frames = 0, fold_warm_failed = 0, fold_coarse_frames = 0, fold_fine_frames = 0, fold_unable = 0;
    // Folded flow (as on DX12): the frame whose folded picture the folded working set holds.
    uint64_t folded_last_frame = 0;
    na::fold::Mode folded_last_mode = na::fold::Mode::Off;
    // One DLSS feature at a time (the fold block): the next mode's feature is started right after this
    // frame's Evaluate; the frame that shows a new mode releases the view the old one used.
    bool fold_prepare_after = false;
    dlss::EvalDesc fold_prepare_desc{};
    uint64_t fold_release_view_after = 0;
    double fold_prepare_wait_ms = 0;
    // GPU time of this route's own stages (timestamps on the effects list, read back a few frames later).
    ComPtr<ID3D12QueryHeap> gpu_queries;
    ComPtr<ID3D12Resource> gpu_readback;
    uint64_t gpu_hz = 0;
    bool gpu_recorded[kSlots]{};
    // Hand-over step 4: whether the last frame whose copy back was queued before its recording was refused (the
    // next frame then takes the plain route), and the level and picture format of the last frame (a change of either
    // also takes the plain route for one frame).
    bool enqueued_refused = false;
    uint32_t enqueue_level = ~0u;
    DXGI_FORMAT enqueue_format = DXGI_FORMAT_UNKNOWN;
};
// Retain submitted work through DLL/process teardown. The game owns its
// immediate context and can still have queued copies when shutdown starts.
// One at a time; a game that moves to another graphics device gets a new one (MoveSession), and the old one is let go when
// the graphics card has finished with it.
std::atomic<Session*>& Current() { static std::atomic<Session*> s{new Session}; return s; }
Session& State() { return *Current().load(std::memory_order_acquire); }
struct LeftSession { std::unique_ptr<Session> session; ULONGLONG since = 0; };
std::vector<LeftSession>& Left() { static auto* v = new std::vector<LeftSession>; return *v; } // under `mutex`
std::mutex mutex;
// First-time set-up (our own DX12 device, DLSS start, the passes' programs) runs on a thread of its own
// and holds `mutex` for all of it. The game's threads read this before they would take `mutex`, so they
// never wait: 0 not started, 1 running, 2 finished (s.native set = ready, else it failed).
// The tester 2026-11-27: this work froze a game for longer than Windows allows when it ran on the game's thread.
std::atomic<int> g_first_setup{0};
constexpr char kGettingReady[] = "DLAA is getting ready (first-time set-up runs beside the game; the game keeps drawing).";
std::atomic<const char*> reason{"Waiting for a native scene."};
std::atomic<uint64_t> delivered{0}, busy{0}, rejected{0};
std::atomic<uint64_t> slot_waits{0}, slot_wait_ms{0}; // all slots in use: waited for the graphics card and delivered; time waited in all
// WHY log: frames on which DLSS was told to drop its history, by cause. A reset on every frame
// leaves nothing to accumulate, and the output is then just the jittered frame.
std::atomic<uint64_t> resets_cut{0}, resets_changed{0}, resets_gap{0}, resets_jitter_switch{0};
// VARIANT: motion/measured-total
// Which supplier gave each delivered frame its motion, and the measured supplier's own resets:
// no pair yet (the first picture, by compute_flow's Ticket::no_pair code) and a measured scene cut.
std::atomic<uint64_t> supplied_camera{0}, supplied_measured{0}, resets_no_pair{0}, resets_measured_cut{0};
std::atomic<uint64_t> relative_rebindings{0}; // paired normalized poses across physical binding changes
std::atomic<uint64_t> cuts_camera{0}, cuts_measured_instead{0}; // camera-reported cuts, and those measured instead of reset
std::atomic<uint64_t> measured_unavailable{0}, jitter_kept_after_miss{0};
std::atomic<uint64_t> restart_ramped{0}; // frames whose jitter was scaled down after a history restart
std::atomic<uint32_t> last_no_pair{0};
// Jitter for the next frame is asked for once this frame's recording is submitted, for this many
// frames after the last delivered one. Longer without a delivery and it stops, so a game whose
// DLAA step keeps failing does not show its own picture shaking.
constexpr uint64_t kJitterGraceFrames = 8;
std::atomic<uint64_t> delivered_size{0}, delivered_at{0};
std::atomic<uint32_t> applied_preset{0}, applied_sharpness{0}, jitter_positions{0};
// Frames whose own picture was copied into the shared colour for the companion.
std::atomic<uint64_t> companion_shaded{0};
std::atomic<int> raster_slot{-1};
std::atomic<bool> evaluation_capture_pending{false};
// Draw replay: when replay motion last reached DLSS (menu status).
std::atomic<uint64_t> replay_delivered{0};
// DLSS Quality / Performance on this route: the level's plain-word state, the shading rate asked of the
// provider, and the texture-detail step that goes with a folded level.
na::fold::Status g_fold_status;
std::atomic<uint32_t> g_fold_rate{0};
constexpr uint64_t kNativeView = 0x4e41544956453131ull;
constexpr uint64_t kFoldView = kNativeView + 0x10; // + level
// Per-stage GPU ms (last and average over the last 64 delivered frames): motion (flow + arbiter), the
// fold, DLSS (with a warming level), and the whole effects list.
enum GpuStage : uint32_t { kGpuStart, kGpuMotion, kGpuFold, kGpuDlss, kGpuEnd, kGpuMarks };
std::atomic<float> gpu_last[4]{}, gpu_avg[4]{};
std::atomic<uint64_t> gpu_samples{0};
std::atomic<uint64_t> folded_flow_frames{0}, folded_nvidia_frames{0}, sampled_frames{0}; // frames measured on the folded picture; frames whose motion was sampled

// ---- Smaller-window upscaling (DLSS at Present on this route) ----------------------------------------------------
// The level whose DLSS runs at Present (0: DLAA inside the frame), set by the presenter's route each Present.
std::atomic<uint32_t> g_present_level{0};
// One frame's inputs for DLSS at Present: staged by the recording (one recorder at a time: the worker or the game's
// thread), published once its list is submitted, taken once by the Present that shows the frame.
struct PresentInputs {
    bool valid = false;
    uint64_t frame = 0;
    uint64_t count = 0; // how many such inputs there have been: the motion goes back to the ones before
    uint32_t level = 0, w = 0, h = 0, preset = 0;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Resource> depth, motion; // depth NON_PIXEL_SHADER_RESOURCE, motion UNORDERED_ACCESS at rest
    float jitter_x = 0.f, jitter_y = 0.f, mv_scale_x = 1.f, mv_scale_y = 1.f;
    bool reset = false, depth_inverted = false, mv_jittered = false;
    referee::RestartWhy why = referee::RestartWhy::Unsaid; // of `reset`
    float camera_near = 0.f, camera_far = 0.f, vertical_fov = 0.f; // for FSR 3.1: the game's where its camera is known
    bool infinite_depth = false;
    bool camera_jump = false; // the game's camera jumped on this picture
    j2::compute_flow::CutShow cut; // a measured scene cut DLSS has not been reset for yet: the frame shows its own picture
    std::unique_ptr<capture::j2::Identity> capture; // while a capture is armed: how the frame came about, saved with the picture made at Present
};
PresentInputs g_present_staged;
std::mutex g_present_m;
PresentInputs g_present_in;
std::atomic<bool> g_last_inverted{false}; // the depth's direction in the last frame handed over, at any size
// The scene colour's size of the last handed-over frame, and the game Present it belongs to.
std::atomic<uint64_t> g_presents{0}, g_scene_present{0};
std::atomic<uint32_t> g_scene_w{0}, g_scene_h{0};

// Turns a level's shading rate on or off for the frames after `frame` (the provider applies it from
// its next frame start).
void fold_rate(Session& s, na::fold::Mode m, uint64_t frame)
{
    const uint32_t rate = na::fold::ShadingRateFor(m);
    if (rate == g_fold_rate.load(std::memory_order_relaxed)) return;
    g_fold_rate.store(rate, std::memory_order_relaxed);
    native11::SetSceneCoarseShading(rate);
    s.fold_rate_frame = frame;
    na::eventlog::Emit("fold11", "block shading asked: rate=%u (0 none, 4 = 2x1, 5 = 2x2) from frame %llu", rate, static_cast<unsigned long long>(frame));
}

// Identity trace (log only): one line per hand-over with every value that decides what the frame shows and
// what the next frame is asked for, so two builds can be compared frame by frame. Off unless the environment
// variable NA_HANDOVER_TRACE names a file; floats are written exactly (hex).
struct Trace {
    bool filled = false, enqueued = false, measured = false, reset = false, evaluated = false, flow_pair = false, replay = false;
    uint32_t restart_why = 0, render_w = 0, render_h = 0, out_w = 0, out_h = 0, preset = 0, fold_shown = 0, fold_next = 0,
             since_restart = 0, sharpened = 0, slot = 0, fold_rate = 0, amount = 0;
    float jitter_x = 0, jitter_y = 0, next_x = 0, next_y = 0;
    uint64_t view = 0, next_frame = 0, last_frame = 0;
};
Trace g_trace;
FILE* TraceFile()
{
    static FILE* f = [] {
        FILE* out = nullptr;
        char path[MAX_PATH] = "";
        if (GetEnvironmentVariableA("NA_HANDOVER_TRACE", path, MAX_PATH) && path[0]) fopen_s(&out, path, "w");
        return out;
    }();
    return f;
}
void TraceWrite(uint64_t frame, bool ok, const char* why)
{
    FILE* f = TraceFile();
    const Trace t = g_trace;
    g_trace = Trace{};
    if (!f) return;
    if (!t.filled) { std::fprintf(f, "frame=%llu ok=%d why=\"%s\"\n", (unsigned long long)frame, ok ? 1 : 0, why ? why : ""); return; }
    std::fprintf(f, "frame=%llu ok=%d why=\"%s\" slot=%u enq=%d measured=%d reset=%d restart=%u evaluated=%d jitter=%a,%a size=%ux%u->%ux%u preset=%u "
                 "view=%llx fold_shown=%u fold_next=%u fold_rate=%u since_restart=%u flow_pair=%d replay=%d sharpened=%u last_frame=%llu "
                 "next{frame=%llu amount=%u x=%a y=%a}\n",
                 (unsigned long long)frame, ok ? 1 : 0, why ? why : "", t.slot, t.enqueued, t.measured, t.reset, t.restart_why, t.evaluated, t.jitter_x, t.jitter_y,
                 t.render_w, t.render_h, t.out_w, t.out_h, t.preset, (unsigned long long)t.view, t.fold_shown, t.fold_next, t.fold_rate,
                 t.since_restart, t.flow_pair, t.replay, t.sharpened, (unsigned long long)t.last_frame, (unsigned long long)t.next_frame,
                 t.amount, t.next_x, t.next_y);
    std::fflush(f);
}

bool Skip(const char* why)
{
    reason.store(why, std::memory_order_relaxed);
    rejected.fetch_add(1, std::memory_order_relaxed);
    return false;
}

std::atomic<uint32_t> g_start_step{0}; // start_failure::Step of the last start; 0 after one that worked
// Whether the graphics card has finished everything a left session gave it. A lost device runs nothing any more.
bool Finished(const Session& s)
{
    if ((s.native && FAILED(s.native->GetDeviceRemovedReason())) || (s.device && FAILED(s.device->GetDeviceRemovedReason()))) return true;
    for (const auto& slot : s.slots)
        if (slot && (slot->native_done || slot->effects_done) && !s.fences.Retired(slot->native_done, slot->effects_done)) return false;
    return true;
}
// On the thread the start runs on (the game keeps drawing): what still runs on another DirectX 12 device, or another queue
// of it, ends first and is let go. The usual move keeps both (one DirectX 12 device for each graphics card). Under `mutex`.
bool LeaveOldDevice(Session& s)
{
    const ULONGLONG t0 = GetTickCount64();
    const auto finished = [] { for (const auto& l : Left()) if (!Finished(*l.session)) return false; return true; };
    for (;;) {
        if (finished() && dlss::LeaveOtherDevice(s.device.Get()) && j2::flow::LeaveOthers(s.device.Get(), s.queue.Get())) return true;
        if (GetTickCount64() - t0 > 3000) return false;
        Sleep(5);
    }
}
bool Start(Session& s, ID3D11Device* native)
{
    // Also the second and third try after a failed start (the retry ladder): whatever the failed try left
    // half-made is let go first, so each try starts from nothing. No frame was ever delivered through it.
    s.fences.Reset();
    s.queue.Reset();
    s.device.Reset();
    using start_failure::Step;
    const auto failure = [&s](Step step, const char* operation, HRESULT hr) {
        std::snprintf(s.start_why, sizeof s.start_why, "DLAA could not start: %s failed (0x%08lX).", operation, static_cast<unsigned long>(hr));
        g_start_step.store(static_cast<uint32_t>(step), std::memory_order_release);
        eventlog::Emit("native11_dlaa", "start FAILED code=DL-%02u operation=%s hr=0x%08lX", static_cast<unsigned>(step), operation, static_cast<unsigned long>(hr));
        return false;
    };
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    HRESULT hr = native->QueryInterface(IID_PPV_ARGS(&dxgi));
    if (FAILED(hr) || FAILED(hr = dxgi->GetAdapter(&adapter))) return failure(Step::Device, "game_adapter", hr);
    if (FAILED(hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&s.device)))) return failure(Step::Device, "D3D12CreateDevice", hr);
    // Queue rule. With the DX11 proxy (a package that offers live Frame Generation) DLAA submits on the
    // per-adapter queue the chain presents from: Frame Generation needs its depth and motion on the queue
    // that generates. Otherwise DLAA keeps its own queue, exactly as before.
    if (na::on12::NativeProxyOn()) {
        const char* operation = "presentation_queue";
        s.queue.Attach(na::on12::NativePresentQueue(native, &hr, &operation));
        if (!s.queue) return failure(Step::Queue, operation, hr);
        eventlog::Emit("native11_dlaa", "queue: the DX11 proxy's presentation queue (live Frame Generation needs its inputs there)");
    } else {
        D3D12_COMMAND_QUEUE_DESC q{};
        q.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(hr = s.device->CreateCommandQueue(&q, IID_PPV_ARGS(&s.queue)))) return failure(Step::Queue, "DX12_CreateCommandQueue", hr);
        eventlog::Emit("native11_dlaa", "queue: its own (no DX11 proxy in this package)");
    }
    if (!Left().empty() && !LeaveOldDevice(s)) return failure(Step::Device, "leave_old_device", DXGI_ERROR_WAS_STILL_DRAWING);
    const char* operation = "shared_fences";
    if (FAILED(hr = s.fences.Create(native, s.device.Get(), s.queue.Get(), &operation))) return failure(Step::Sharing, operation, hr);
    if (!s.arbiter.Init(s.device.Get(), kSlots)) return failure(Step::Passes, "motion_passes", s.device->GetDeviceRemovedReason());
    wchar_t path[MAX_PATH]{};
    const DWORD n = GetTempPathW(MAX_PATH, path);
    if (!n || n >= MAX_PATH - 20) return failure(Step::Folder, "temporary_folder", HRESULT_FROM_WIN32(GetLastError()));
    wcscat_s(path, L"NeuralAlias-ngx");
    CreateDirectoryW(path, nullptr);
    s.companion = dlaa_remote::Wanted();
    dlss::SetUpscalerWanted(na::upscaler::FromStored(na::settings::Get().j2_upscaler.load())); // DLSS | FSR 3.1, this game's stored choice
    char runtime_why[160] = {};
    if (s.companion ? !dlaa_remote::Start(s.device.Get(), s.queue.Get(), path) : !dlss::EnsureOn(s.device.Get(), path, runtime_why, sizeof runtime_why)) {
        const auto step = s.companion ? Step::Companion : dlss::GetCapabilities().attached ? Step::NotHere : Step::Runtime;
        std::snprintf(s.start_why, sizeof s.start_why, "DLAA could not start: %s", s.companion ? dlaa_remote::GetStats().reason : runtime_why);
        g_start_step.store(static_cast<uint32_t>(step), std::memory_order_release);
        eventlog::Emit("native11_dlaa", "start FAILED code=DL-%02u why=\"%s\"", static_cast<unsigned>(step), s.start_why);
        return false;
    }
    s.start_why[0] = 0;
    g_start_step.store(0, std::memory_order_release);
    s.native = native;
    return true;
}

// `shared`: the companion program opens this texture too.
bool Texture(ID3D12Device* dev, const ImageDesc& extent, DXGI_FORMAT format, ID3D12Resource** out, bool shared = false)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = extent.width;
    d.Height = extent.height;
    d.DepthOrArraySize = d.MipLevels = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return SUCCEEDED(dev->CreateCommittedResource(&heap, shared ? D3D12_HEAP_FLAG_SHARED : D3D12_HEAP_FLAG_NONE, &d, kWrite,
                                                  nullptr, IID_PPV_ARGS(out)));
}

bool PreparePackedDepth(Session& s, Slot& slot, const ImageDesc& depth, DXGI_FORMAT packed)
{
    if (!s.convert_depth) {
        static constexpr char shader[] = R"(
Texture2D<float> inputDepth : register(t0);
RWTexture2D<float> outputDepth : register(u0);
[numthreads(8, 8, 1)] void main(uint3 p : SV_DispatchThreadID) {
    uint w, h;
    outputDepth.GetDimensions(w, h);
    if (p.x < w && p.y < h) outputDepth[p.xy] = inputDepth.Load(int3(p.xy, 0));
}
)";
        ComPtr<ID3DBlob> code;
        if (FAILED(::na::shader_cache::Compile(shader, sizeof shader - 1, "Native depth", nullptr, nullptr,
                              "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, nullptr)) ||
            FAILED(s.native->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(),
                                                  nullptr, &s.convert_depth))) return false;
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = depth.width; desc.Height = depth.height;
    desc.MipLevels = desc.ArraySize = 1;
    desc.Format = packed; desc.SampleDesc.Count = 1;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = packed == DXGI_FORMAT_R24G8_TYPELESS ? DXGI_FORMAT_R24_UNORM_X8_TYPELESS
                                                      : DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    view.Texture2D.MipLevels = 1;
    return SUCCEEDED(s.native->CreateTexture2D(&desc, nullptr, &slot.packed_depth)) &&
           SUCCEEDED(s.native->CreateShaderResourceView(slot.packed_depth.Get(), &view, &slot.packed_view)) &&
           SUCCEEDED(s.native->CreateUnorderedAccessView(slot.depth.Native(), nullptr, &slot.float_view));
}

void CopyDepth(Session& s, Slot& slot, ID3D11DeviceContext* ctx, ID3D11Texture2D* source, UINT sub, const native11::SceneFrame& frame)
{
    struct PutBack { // whichever way the copy is made, the world's depth goes back behind what is held in front of it
        Slot& slot; ID3D11DeviceContext* ctx; const native11::SceneFrame& frame;
        ~PutBack() { if (frame.world_depth) static_cast<world_depth::Pass11*>(frame.world_depth)->Run(ctx, slot.depth.Native(), frame.reversed_depth); }
    } const put_back{slot, ctx, frame};
    auto* target = slot.packed_depth ? slot.packed_depth.Get() : slot.depth.Native();
    ctx->CopySubresourceRegion(target, 0, 0, 0, 0, source, sub, nullptr);
    if (!slot.packed_depth) return;
    ComPtr<ID3D11ComputeShader> previous;
    ComPtr<ID3D11ShaderResourceView> previous_srv;
    ComPtr<ID3D11UnorderedAccessView> previous_uav;
    ID3D11ClassInstance* instances[D3D11_SHADER_MAX_INTERFACES]{};
    UINT count = D3D11_SHADER_MAX_INTERFACES;
    ctx->CSGetShader(&previous, instances, &count);
    ctx->CSGetShaderResources(0, 1, &previous_srv);
    ctx->CSGetUnorderedAccessViews(0, 1, &previous_uav);
    auto* srv = slot.packed_view.Get();
    auto* uav = slot.float_view.Get();
    ctx->CSSetShader(s.convert_depth.Get(), nullptr, 0);
    ctx->CSSetShaderResources(0, 1, &srv);
    ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    const auto& d = slot.depth.Description();
    ctx->Dispatch((d.width + 7) / 8, (d.height + 7) / 8, 1);
    srv = previous_srv.Get();
    uav = previous_uav.Get();
    ctx->CSSetShaderResources(0, 1, &srv);
    ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    ctx->CSSetShader(previous.Get(), instances, count);
    for (UINT i = 0; i < count; ++i) if (instances[i]) instances[i]->Release();
}

void NoteSlotMemory(const Session& s)
{
    uint64_t bytes = 0;
    for (const auto& sl : s.slots) {
        if (!sl) continue;
        bytes += na::vram::SizeOf(sl->color.Effects()) + na::vram::SizeOf(sl->depth.Effects()) + na::vram::SizeOf(sl->output.Effects()) + na::vram::SizeOf(sl->sharp.Effects()) +
                 na::vram::SizeOf(sl->motion.Get()) + na::vram::SizeOf(sl->provenance.Get()) + na::vram::SizeOf(sl->game_motion.Effects());
    }
    bytes += s.game_motion.PictureBytes();
    na::vram::Set("dlaa_core_dx11", bytes, "DLAA's working pictures for each frame in flight (colour, depth, output, motion, provenance, the game's own motion)");
}

// The check of the game's motion picture. Made once for a device, beside the game where DLAA itself is.
void MakeGameMotion(Session& s)
{
    if (s.companion || s.game_motion_device.Get() == s.device.Get()) return;
    s.game_motion_device = s.device;
    s.game_motion = {};
    s.game_motion_ok = s.game_motion.Init(s.device.Get(), kSlots);
    s.game_motion_logged = false; s.game_motion_refused = DXGI_FORMAT_UNKNOWN; s.game_motion_wait = 0;
    s.game_motion_used = -2; s.game_motion_frame = 0; s.game_motion_pauses = 0;
    na::eventlog::Emit("game_motion", "api=dx11 pass ready=%d", s.game_motion_ok ? 1 : 0);
}

bool Subresource(ID3D11Texture2D* texture, const native11::TextureFacts& facts, D3D11_TEXTURE2D_DESC& desc, UINT& sub, UINT& w, UINT& h);
// The part of the game's motion picture the scene is drawn in, copied in the game's order on its own context.
bool CopyGameMotion(Session& s, Slot& slot, ID3D11DeviceContext* ctx, const native11::SceneFrame& frame, const ImageDesc& color)
{
    const auto& m = frame.game_motion;
    if (!m.d3d11_resource || s.companion || m.active_w != color.width || m.active_h != color.height) return false;
    MakeGameMotion(s);
    if (!s.game_motion_ok || static_cast<DXGI_FORMAT>(m.view_format) == s.game_motion_refused) return false;
    ComPtr<ID3D11Texture2D> from;
    if (FAILED(static_cast<ID3D11Resource*>(m.d3d11_resource)->QueryInterface(IID_PPV_ARGS(&from)))) return false;
    D3D11_TEXTURE2D_DESC desc{};
    UINT sub = 0, w = 0, h = 0;
    if (!Subresource(from.Get(), m, desc, sub, w, h)) return false;
    const auto format = static_cast<DXGI_FORMAT>(m.view_format);
    if (slot.game_motion.Effects()) {
        const auto& have = slot.game_motion.Description();
        if (have.width != color.width || have.height != color.height || have.format != format) slot.game_motion.Reset(); // the slot has retired
    }
    if (!slot.game_motion.Effects()) {
        if (na::memory_watch::Crowded() || GetTickCount64() < s.game_motion_wait) return false; // measured motion stands in
        const char* operation = nullptr;
        const HRESULT hr = slot.game_motion.Create(s.native.Get(), s.device.Get(), {color.width, color.height, format, false}, &operation);
        if (FAILED(hr)) {
            slot.game_motion.Reset();
            if (hr == E_OUTOFMEMORY) s.game_motion_wait = GetTickCount64() + 5000;
            else s.game_motion_refused = format;
            na::eventlog::Emit("game_motion", "api=dx11 the game's motion picture cannot be shared: operation=%s hr=0x%08lX format=%u",
                               operation ? operation : "unknown", static_cast<unsigned long>(hr), static_cast<unsigned>(format));
            return false;
        }
        NoteSlotMemory(s);
    }
    const D3D11_BOX box{m.active_x, m.active_y, 0, m.active_x + color.width, m.active_y + color.height, 1};
    ctx->CopySubresourceRegion(slot.game_motion.Native(), 0, 0, 0, 0, from.Get(), sub, &box);
    return true;
}

bool SlotFits(const Slot& slot, const ImageDesc& color, DXGI_FORMAT packed, UINT output_w, UINT output_h, DXGI_FORMAT output_format)
{
    const auto &c = slot.color.Description(), &o = slot.output.Description();
    return c.width == color.width && c.height == color.height && c.format == color.format && o.width == output_w &&
           o.height == output_h && o.format == output_format && slot.depth_format == packed;
}

// The free slot with the lowest number is used, so while the graphics card keeps up the others are not touched for
// seconds: after a change of size they held a whole set of pictures of the old one each. What no longer fits is put
// aside. Not with the companion program, which has the pictures open under the slot's number.
void SetAsideOldSizes(Session& s, UINT keep, const ImageDesc& color, DXGI_FORMAT packed, UINT output_w, UINT output_h, DXGI_FORMAT output_format)
{
    if (s.companion) return;
    bool any = false;
    for (UINT i = 0; i < kSlots; ++i) {
        auto& slot = s.slots[i];
        if (i == keep || !slot || SlotFits(*slot, color, packed, output_w, output_h, output_format) ||
            !s.fences.Retired(slot->native_done, slot->effects_done)) continue;
        s.old_slots.push_back({std::move(slot), GetTickCount64()});
        any = true;
    }
    if (any) NoteSlotMemory(s);
}

// Slots put aside are given back a second later. Their own work is done, but the smaller window's DLSS reads the depth
// and motion of the last one at the Present, in work of its own that the slot's fences know nothing of. On a thread of
// its own: freeing dozens of pictures takes a frame's time. On a nearly full card a quarter of a second is enough: that
// Present holds the pictures it reads itself, and comes in the same frame.
void FreeOldSlots(Session& s)
{
    const ULONGLONG keep = na::memory_watch::Tight() ? 250 : 1000;
    if (s.old_slots.empty() || GetTickCount64() - s.old_slots.front().since < keep) return;
    std::vector<Session::OldSlot> gone;
    gone.swap(s.old_slots);
    for (auto it = gone.begin(); it != gone.end();) {
        if (GetTickCount64() - it->since >= keep) { ++it; continue; }
        s.old_slots.push_back(std::move(*it));
        it = gone.erase(it);
    }
    try {
        std::thread([old = std::move(gone)]() mutable { old.clear(); }).detach();
    } catch (...) {} // no thread: given back here
}

// Whether the sharpened picture cannot be written over the frame's own colour (Slot::sharp is then used).
bool OwnSharp(const ImageDesc& color, UINT output_w, UINT output_h, DXGI_FORMAT output_format)
{
    return output_w != color.width || output_h != color.height || output_format != color.format;
}

bool Prepare(Session& s, Slot& slot, const ImageDesc& color, const ImageDesc& depth, DXGI_FORMAT packed, UINT output_w, UINT output_h,
             DXGI_FORMAT output_format)
{
    auto* dev = s.device.Get();
    auto out = color;
    out.width = output_w; out.height = output_h;
    out.format = output_format;
    out.writable12 = true;
    if (FAILED(slot.color.Create(s.native.Get(), dev, color)) ||
        FAILED(slot.depth.Create(s.native.Get(), dev, depth)) ||
        FAILED(slot.output.Create(s.native.Get(), dev, out)) ||
        !Texture(dev, color, DXGI_FORMAT_R32G32_FLOAT, &slot.motion, s.companion) ||
        !Texture(dev, color, DXGI_FORMAT_R8_UINT, &slot.provenance) ||
        FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator))) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.Get(),
                                       nullptr, IID_PPV_ARGS(&slot.list))) ||
        FAILED(slot.list->Close())) return false;
    if (s.companion && (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.Get(),
                                                      nullptr, IID_PPV_ARGS(&slot.after))) ||
                        FAILED(slot.after->Close()))) return false;
    // Sharpening writes into a second picture of the output's size and colour format. At DLAA size `color` is that picture;
    // an upscaled frame, or one for a game's TAA that writes another format, needs its own (without it: unsharpened).
    if (OwnSharp(color, output_w, output_h, output_format) && FAILED(slot.sharp.Create(s.native.Get(), dev, out))) slot.sharp.Reset();
    slot.depth_format = packed;
    const bool ok = packed == DXGI_FORMAT_R32_FLOAT || PreparePackedDepth(s, slot, depth, packed);
    NoteSlotMemory(s);
    return ok;
}

void Barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* image,
             D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {image, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    list->ResourceBarrier(1, &b);
}

// Can a picture of this format travel to DLSS and back? The first three do on every card DLSS runs on. The others are
// tried once per format with a small shared picture, the same way the real ones are made: the answer is this card's and
// driver's own, and a "no" lets the scene choice look for another picture instead of failing the session.
bool CarriesPicture(Session& s, DXGI_FORMAT f)
{
    if (f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R11G11B10_FLOAT || f == DXGI_FORMAT_R16G16B16A16_FLOAT) return true;
    const uint32_t bit = f == DXGI_FORMAT_B8G8R8A8_UNORM ? 1u : f == DXGI_FORMAT_R10G10B10A2_UNORM ? 2u :
                         f == DXGI_FORMAT_R32G32B32A32_FLOAT ? 4u : 0u;
    if (!bit) return false;
    if (!s.native || !s.device) return true; // the first set-up has not finished: nothing is made before it has
    if (!(s.format_tried & bit)) {
        s.format_tried |= bit;
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{f, {}, {}};
        SharedTexture trial;
        const char* step = "write_support";
        const bool ok = SUCCEEDED(s.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)) &&
                        (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) &&
                        SUCCEEDED(trial.Create(s.native.Get(), s.device.Get(), {64, 64, f, true}, &step));
        if (ok) s.format_carried |= bit;
        na::eventlog::Emit("native11_format", "format=%d carried=%d%s%s", static_cast<int>(f), ok ? 1 : 0, ok ? "" : " stopped_at=", ok ? "" : step);
    }
    return (s.format_carried & bit) != 0;
}

bool Subresource(ID3D11Texture2D* texture, const native11::TextureFacts& facts,
                 D3D11_TEXTURE2D_DESC& desc, UINT& sub, UINT& w, UINT& h)
{
    texture->GetDesc(&desc);
    if (desc.SampleDesc.Count != 1 || facts.mip >= desc.MipLevels || facts.mip >= 32 ||
        facts.array_slice >= desc.ArraySize) return false;
    sub = D3D11CalcSubresource(facts.mip, facts.array_slice, desc.MipLevels);
    w = (std::max)(1u, desc.Width >> facts.mip);
    h = (std::max)(1u, desc.Height >> facts.mip);
    return facts.active_x < w && facts.active_y < h && facts.active_w && facts.active_h &&
           facts.active_w <= w - facts.active_x && facts.active_h <= h - facts.active_y;
}

camera::CameraFrame Pose(Session& s, const native11::SceneFrame& frame, UINT w, UINT h, bool& same_source)
{
    const auto& c = frame.camera;
    if (c.first_constant < c.bytes_first_constant) return {};
    const size_t start = size_t(c.first_constant - c.bytes_first_constant) * 16;
    if (!c.bytes || start >= c.size) return {};
    const size_t length = c.num_constants ? (std::min)(size_t(c.num_constants) * 16, c.size - start) : c.size - start;
    std::vector<uint8_t> bytes(c.bytes + start, c.bytes + start + length);
    if (handover::ComesBack(s.camera_frame, s.last_frame, s.delivered_camera.frame)) {
        const auto& kept = s.delivered_camera;
        s.camera = kept.tracker;
        s.pick = kept.pick;
        s.selected_pair = kept.selected_pair;
        s.relative_camera = kept.relative;
        s.camera_frame = kept.frame;
    }
    // A scene-draw-verified projection and world origin can arrive in different
    // constant buffers. Keep their physical identities for binding discovery;
    // pair the normalized poses across those bindings only within the same scene.
    wwii::SceneCamera scene;
    const bool packed_relative = !c.split_pose && !c.no_inverse_pose && !c.paired_pose &&
                                 wwii::DecodeSceneCamera(bytes, static_cast<uint32_t>(length), w, h, scene);
    const bool relative = c.split_pose.has_value() || packed_relative;
    const camera::scene::Key binding{c.vs_slot >= 0 ? uint64_t(c.vs_slot) : 0x10000ull + uint64_t(c.ps_slot + 1),
                                     c.first_constant, c.num_constants, c.paired_offset};
    const bool same_binding = frame.stream && frame.stream == s.stream &&
                              (!c.paired_pose || (s.pick.found && s.selected_pair == binding));
    const bool same_scene = frame.scene_stream && frame.scene_stream == s.scene_stream;
    same_source = same_binding || (relative && s.relative_camera && same_scene);
    if (!same_binding) s.pick = {};
    if (s.camera_frame != s.last_frame || !diagnostics::ContinuousScene(s.last_frame, frame.frame, same_source, diagnostics::kSameSceneGap)) {
        s.camera.Reset();
        s.pick = {};
    } else if (!same_binding) {
        relative_rebindings.fetch_add(1, std::memory_order_relaxed);
    }
    s.relative_camera = false;
    s.camera_frame = frame.frame;
    // Only what the uploaded matrix holds of the sample is taken out of it (the provider's fact: ours on the matrix
    // route, the game's own when its camera carries it). Taking out a shift the matrix does not hold, a viewport's for
    // one, would create false camera motion on a still scene.
    const auto& rf = frame.raster; // the raster sample: a fact of the frame, not of the camera
    const double jitter[2]{rf.camera_px[0], rf.camera_px[1]};
    // As on DX12: the limits of one frame, over the whole step since the camera before.
    const auto lim = camera::CameraTracker::Limits::Over(s.last_frame && frame.frame > s.last_frame ? frame.frame - s.last_frame : 1, diagnostics::kSameSceneGap);
    camera::CameraFrame result;
    const auto raster = [&](const camera::Matrix& vp) {
        return native11::RasterViewProjection(vp, rf.viewport ? rf.border : 0.f, w, h);
    };
    if (c.split_pose) {
        result = s.camera.UpdateCameraRelative(raster(c.split_pose->projection), c.split_pose->origin,
                                               frame.frame, w, h, jitter, lim);
    } else if (c.no_inverse_pose) {
        // Admitted by the shared no-inverse rules in the provider: a proof over several frames.
        result = s.camera.Update(raster(*c.no_inverse_pose), frame.frame, w, h, jitter, lim);
    } else if (c.paired_pose) {
        s.pick = {};
        s.pick.found = true;
        s.pick.offset = c.paired_offset;
        s.selected_pair = binding;
        result = s.camera.Update(raster(*c.paired_pose), frame.frame, w, h, jitter, lim);
    } else if (packed_relative) {
        result = s.camera.UpdateCameraRelative(raster(scene.vp), scene.origin, frame.frame, w, h, jitter, lim);
    } else {
        native11::CameraPick pick;
        if (!native11::CheckLearned(bytes, s.pick, &pick))
            pick = native11::FindCamera(bytes, c.version ? c.version : frame.frame + 1);
        if (!pick.found) return {};
        s.pick = pick;
        result = s.camera.Update(raster(pick.vp), frame.frame, w, h, jitter, lim);
    }
    s.relative_camera = relative && result.valid;
    // The picture's sample is the provider's fact, whatever the camera path took out of its matrix.
    result.jitter_px_x = rf.applied ? rf.jitter_px[0] : 0;
    result.jitter_px_y = rf.applied ? rf.jitter_px[1] : 0;
    return result;
}

// What the replay pass learned about each draw goes to the DX11 producer's movers table.
void ReplayLearnSink(const observe::ReplayObservation* seen, size_t n)
{
    std::vector<native11::draw_replay::Observation> o(n);
    for (size_t i = 0; i < n; ++i) o[i] = {seen[i].sig, seen[i].vb, seen[i].visible, seen[i].apart};
    native11::draw_replay::Learn(o.data(), n);
}

// This route's draw replay buffers (the frames' positions, and each slot's packed copy) as one item.
void ReplayVram(Session& s, const char* why)
{
    uint64_t bytes = 0;
    for (const auto& b : s.replay_buffers) bytes += na::vram::SizeOf(b.buffer.Get());
    for (const auto& sl : s.slots) if (sl) bytes += na::vram::SizeOf(sl->positions.Effects());
    na::vram::Set("draw_replay_dx11", bytes, why);
}

HRESULT MakeReplayBuffer(ID3D12Device* dev, ComPtr<ID3D12Resource>& out)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = uint64_t(native11::draw_replay::kCapacity) * 16u;
    d.Height = d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kCommon, nullptr, IID_PPV_ARGS(&out));
}

void ReplayHandoffFailed(Session& s, HRESULT hr, const char* operation)
{
    s.replay_handoff_hr.store(hr, std::memory_order_relaxed);
    na::eventlog::Emit("draw_replay11_pass",
        "shared_positions=failed operation=%s hr=0x%08lX format=RGBA8_UNORM size=%ux%u; replay disabled for this device session",
        operation, static_cast<unsigned long>(hr), native11::draw_replay::kPackWidth, native11::draw_replay::kPackRows);
}

bool FailSession(Session& s, const char* why)
{
    s.failed = true;
    s.retry.Fail(GetTickCount64());
    na::referee_ledger::Judge(na::referee::Control::StartRetry, false, 1u, false, false);
    strncpy_s(s.failed_why, why, _TRUNCATE);
    na::eventlog::Emit("native11_session", "failed why=\"%s\" failures_in_a_row=%u next=\"%s\"", why, s.retry.Failures(), s.retry.Next());
    return Skip(why);
}
// The game draws its scene on another DirectX 11 device now (the provider only hands over scenes of the device the game
// presents from). Everything of the old one stays alive until the graphics card has finished it; the new one starts beside
// the game like the first one, with the player's settings and level. Under `mutex`, the worker idle.
void MoveSession(ID3D11Device* native)
{
    fold_rate(State(), na::fold::Mode::Off, 0);
    Session* old = Current().exchange(new Session, std::memory_order_acq_rel);
    Left().push_back({std::unique_ptr<Session>(old), GetTickCount64()});
    { std::lock_guard<std::mutex> lk(g_present_m); g_present_in = {}; }
    g_present_staged = {};
    raster_slot.store(-1);
    delivered_at.store(0);
    dlss::ForgetFailedStart();
    g_first_setup.store(0, std::memory_order_release);
    na::eventlog::Emit("native11_session", "the game draws its scene on another graphics device (%p): DLAA starts there, with the settings and the level it had", static_cast<void*>(native));
}
void FreeLeftSessions()
{
    auto& left = Left();
    if (left.empty()) return;
    std::vector<LeftSession> gone;
    for (auto it = left.begin(); it != left.end();) {
        if (GetTickCount64() - it->since < 2000 || !Finished(*it->session)) { ++it; continue; }
        gone.push_back(std::move(*it));
        it = left.erase(it);
    }
    if (gone.empty()) return;
    try {
        std::thread([old = std::move(gone)]() mutable { old.clear(); }).detach();
    } catch (...) {} // no thread: given back here
}
} // namespace

// After a change of size on a nearly full card: Direct3D 11 and the driver keep what the game and we let go for up to a
// minute (measured: 675 MB more than before the change, sinking slowly), and what is made meanwhile finds no room. Trim
// hands it back; it changes no state and no picture. On the game's presenting thread.
std::atomic<ULONGLONG> g_trim_at{0};
void TrimGameDevice(const char* when)
{
    std::unique_lock<std::mutex> lk(mutex, std::try_to_lock);
    if (!lk.owns_lock() || !State().native) return;
    const ULONGLONG t0 = GetTickCount64();
    ComPtr<ID3D11DeviceContext> game;
    State().native->GetImmediateContext(&game);
    if (game) game->Flush();
    ComPtr<IDXGIDevice3> dxgi;
    if (SUCCEEDED(State().native.As(&dxgi))) dxgi->Trim();
    na::eventlog::Emit("resize_room", "api=dx11 trim when=%s in %llu ms", when, static_cast<unsigned long long>(GetTickCount64() - t0));
}
void NoteGamePresent()
{
    if (const ULONGLONG at = g_trim_at.load(std::memory_order_relaxed); at && GetTickCount64() >= at) {
        // Once, at the first picture. A second one 700 ms later held the game's thread for 200 to 250 ms (measured).
        g_trim_at.store(0, std::memory_order_relaxed);
        TrimGameDevice("first picture");
    }
    if (!j2::Enabled() || j2::Paused()) return;
    const auto last = delivered_at.load(std::memory_order_relaxed);
    const bool able = last && GetTickCount64() - last <= 500 && // DLAA is running on the scene
        SUCCEEDED(State().replay_handoff_hr.load(std::memory_order_relaxed));
    replay_auto::Frame(true, able, [] {
        const auto d = native11::draw_replay::GetStats();
        return replay_auto::Known{d.movers_on ? int64_t(d.movers) : -1, d.reports};
    });
}

namespace { void WaitWorker(int where); }
void FinishHandover() { WaitWorker(0); }
void SyncCameraUse()
{
    WaitWorker(0); // hand-over step 5: the frame the worker records is finished before this present closes the frame
    const bool paused = !j2::Enabled() || j2::Paused();
    if (g_fold_rate.load(std::memory_order_relaxed)) {
        // Coarse shading only while folded frames are really delivered: a paused or stalled DLAA never
        // leaves the game's own picture drawn in blocks.
        const auto last = delivered_at.load(std::memory_order_relaxed);
        if ((paused || !last || GetTickCount64() - last > 250) && g_first_setup.load(std::memory_order_acquire) != 1) {
            std::lock_guard<std::mutex> lk(mutex);
            auto& s = State();
            fold_rate(s, na::fold::Mode::Off, 0);
            s.fold_next = na::fold::Mode::Off;
        }
    }
    native11::AllowRest(j2::PausedByPlayer());
    native11::SetEvaluationPaused(paused);
    game_msaa::Allow(!paused && settings::Get().MsaaRequested());
    native11::SetDepthReads(!paused && j2::Jitter());
    // Apply the switch at Present even when a frame supplies no scene to DLAA.
    const auto& options = settings::Get();
    native11::draw_replay::Configure(!paused && options.j2_draw_replay.load(std::memory_order_relaxed) != 0 &&
                                     SUCCEEDED(State().replay_handoff_hr.load(std::memory_order_relaxed)),
                                     options.j2_replay_budget.load(std::memory_order_relaxed),
                                     options.j2_replay_movers.load(std::memory_order_relaxed) != 0);
    const int setting = referee::EffectiveCamera(settings::Get().j2_camera.load(std::memory_order_relaxed));
    native11::SetCameraUse(setting == 2 ? native11::CameraUse::Required :
        setting == 1 ? native11::CameraUse::Optional : native11::CameraUse::Off,
        // Up to four cameras are compared at DLAA too, as on DX12 (they were compared at Quality and Performance only).
        // Every binding is looked through once in 60 pictures, or while no camera is found; between those only known ones.
        na::asked::ComparesCameras(options.referee_enabled.load(std::memory_order_relaxed) != 0, options.j2_fold_mode.load(std::memory_order_relaxed)));
}

namespace {
bool EvaluateFrameTimed(void* context, const native11::SceneFrame& frame);
std::atomic<uint64_t> g_longest_call_ms{0};
// The next frame's sample is asked for when the game presents (hand-over design, step 3). What the hand-over
// leaves to that moment waits here, under `mutex`.
struct JitterAsk {
    native11::SceneFrame frame;
    bool r2 = false, physical = false, fsr = false;
    uint32_t fold_mode = 0, restart_ramp = 0, since_restart = 0, dlss_model = 0;
    na::fold::Mode fold_next = na::fold::Mode::Off;
    neural_alias::JitterDiagnostic debug_jitter{0};
    float scale_x = 1.f, scale_y = 1.f;  // the output's size over the picture's
    uint32_t deferred_level = 0;         // smaller window: DLSS at Present for this level (its jitter sequence)
    // The provider's counts for the frame, as they stood when it was handed over (later draws add to them).
    uint32_t overlay_moved = 0, unjittered = 0;
    uint64_t left[na::referee::kLeftClasses]{};
};
struct Pending {
    JitterAsk asks[2];   // a measured frame asks early and again at delivery
    unsigned count = 0;
    bool trace = false, trace_ok = false;
    uint64_t trace_frame = 0;
    char trace_why[256] = {};
};
Pending g_pending;
std::atomic<bool> g_pending_any{false};
void FinishPending(Session& s);
// Hand-over step 5: the game's thread waits for the frame the worker records (if any) at the present and at the next
// hand-over, then applies what only it may apply. `where`: 0 the present, 1 the next hand-over.
void WaitWorker(int where);
bool g_last_to_worker = false; // the game's thread: its last hand-over went to the worker
// Identity trace: the values after the hand-over, written once the frame's asks are answered (FinishPending).
void NoteTrace(uint64_t frame, bool result)
{
    std::lock_guard<std::mutex> lk(mutex);
    const auto& s = State();
    g_trace.fold_next = static_cast<uint32_t>(s.fold_next); g_trace.since_restart = s.since_restart;
    g_trace.last_frame = s.last_frame;
    g_trace.fold_rate = g_fold_rate.load(std::memory_order_relaxed);
    g_pending.trace = true; g_pending.trace_ok = result; g_pending.trace_frame = frame;
    const char* why = result ? "" : reason.load(std::memory_order_relaxed);
    strncpy_s(g_pending.trace_why, why ? why : "", _TRUNCATE);
    g_pending_any.store(true, std::memory_order_release);
}
void AskAtPresent()
{
    g_presents.fetch_add(1, std::memory_order_relaxed); // the smaller window's scene freshness counts game Presents
    WaitWorker(0);
    if (!g_pending_any.load(std::memory_order_acquire) || g_first_setup.load(std::memory_order_acquire) == 1) return;
    std::lock_guard<std::mutex> lk(mutex);
    FinishPending(State());
}
}
uint64_t LongestCallMs() { return g_longest_call_ms.load(std::memory_order_relaxed); }

// The game's thread waits for this call. Its time is measured, and a long one is logged with the reason
// the frame ended on, so a stall names itself in the log instead of needing a debugger.
bool EvaluateFrame(void*, void* context, const native11::SceneFrame& frame)
{
    static const bool present_start = (native11::SetPresentStart(&AskAtPresent), true);
    // A resize releases the scene's inputs and the presenter's pictures before on12's own join: the recording on the
    // worker finishes first (it never waits on the game's thread, so this wait always ends).
    static const bool resize_start = (native11::SetResizeStart(&FinishHandover), true);
    (void)present_start;
    (void)resize_start;
    // The scene's size for the smaller window's changeover (it follows the game's scene, as on DX12).
    g_scene_w.store(frame.color.active_w, std::memory_order_relaxed);
    g_scene_h.store(frame.color.active_h, std::memory_order_relaxed);
    g_scene_present.store(g_presents.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    LARGE_INTEGER t0, t1, hz;
    QueryPerformanceCounter(&t0);
    // VARIANT: referee/centred-samples: a multisampled scene whose samples are all drawn at the pixel centre is handed on
    // as plain copies, and the finished picture goes back into every sample, before the game's own resolve.
    bool result = false;
    static native11::centred::PlainScene plain; // like the session: the game's render thread only
    if (context && (frame.color.samples > 1 || frame.depth.samples > 1) &&
        game_msaa::InForce((std::max)(frame.color.samples, frame.depth.samples))) {
        auto* const ctx = static_cast<ID3D11DeviceContext*>(context);
        native11::SceneFrame copy;
        if (const char* why = plain.Make(ctx, frame, copy)) result = Skip(why);
        else if ((result = EvaluateFrameTimed(context, copy))) {
            // Only a picture that reached the game's scene is one: a failed write-back is no delivery, and the game
            // gets its MSAA back after the guard's ten seconds of them (game_msaa.hpp).
            // A game that resolves its colour before we take it leaves only its depth with several samples: that colour is
            // its own texture (Make changed the depth alone) and the picture is in it already.
            const bool in_place = frame.color.samples <= 1;
            const bool back = in_place || plain.PutBack(ctx, frame);
            game_msaa::WrittenBack(back);
            if (!back) result = Skip("The anti-aliased picture could not be written back into the game's multisampled scene.");
            else if (!in_place) native11::centred::Whole(static_cast<const ID3D11Resource*>(frame.color.d3d11_resource));
        }
    } else {
        result = EvaluateFrameTimed(context, frame);
    }
    QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&hz);
    if (TraceFile() && !g_last_to_worker) { // a worker frame's values are noted when the worker has finished
        if (g_first_setup.load(std::memory_order_acquire) != 1) {
            NoteTrace(frame.frame, result);
        } else {
            TraceWrite(frame.frame, result, result ? nullptr : reason.load(std::memory_order_relaxed));
        }
    }
    const uint64_t ms = static_cast<uint64_t>((t1.QuadPart - t0.QuadPart) * 1000 / hz.QuadPart);
    uint64_t longest = g_longest_call_ms.load(std::memory_order_relaxed);
    while (ms > longest && !g_longest_call_ms.compare_exchange_weak(longest, ms, std::memory_order_relaxed)) {}
    if (ms >= 100) {
        static std::atomic<unsigned> said{0};
        if (said.fetch_add(1, std::memory_order_relaxed) < 24)
            na::eventlog::Emit("first_setup", "api=dx11 the game's thread waited %llu ms in DLAA's frame work at frame %llu (%s): %s",
                               static_cast<unsigned long long>(ms), static_cast<unsigned long long>(frame.frame),
                               result ? "delivered" : "not delivered", reason.load(std::memory_order_relaxed));
    }
    return result;
}

namespace {
// The frame snapshot (hand-over design, step 1). The hand-over has two parts: what only the game's thread may do
// (its checks, the camera and history decisions, the slot, the D3D11 work and the provider's state), and the
// recording of our own D3D12 work (Record below). Everything the recording needs from the first part is copied
// here as values when the frame is handed over, so the recording reads nothing the game's thread changes after.
struct Handover {
    const char* not_queued_why = nullptr; // log only: why this frame's D3D11 side was not queued ahead of its recording
    native11::SceneFrame frame;          // a value copy of the provider's facts for this frame
    // The game's D3D11 objects: used only on the game's thread.
    ID3D11DeviceContext* ctx = nullptr;
    ComPtr<ID3D11Texture2D> color, depth;
    ID3D11Resource* destination = nullptr;
    UINT csub = 0, dsub = 0, cw = 0, ch = 0;
    // The picture's facts and the slot it goes through.
    DXGI_FORMAT cf = DXGI_FORMAT_UNKNOWN, df = DXGI_FORMAT_UNKNOWN;
    bool hdr = false;
    ImageDesc ci{};
    UINT out_w = 0, out_h = 0, index = 0;
    DXGI_FORMAT out_format = DXGI_FORMAT_UNKNOWN; // the finished picture's: the scene colour's, or the game's TAA output's
    UINT dest_sub = 0, dest_x = 0, dest_y = 0;    // where it goes in `destination`
    uint32_t level = 0;                  // [j2] fold_mode as the hand-over read it (before a Balanced hold)
    bool physical = false;
    uint32_t deferred = 0;               // smaller window: DLSS runs at Present for this level (0: inside the frame)
    // The camera and history decisions taken on the game's thread.
    int camera_setting = 0;
    camera::CameraFrame cam{};
    bool same_camera_source = false, camera_cut_unconfirmed = false, checking_camera_cut = false, measured = false, camera_jump = false;
    referee::RecoveryTool tool{};
    uint32_t preset = 0;
    decltype(j2::WorldQuality(0u)) base_quality{};
    bool jitter_requested = false;
    neural_alias::JitterDiagnostic debug_jitter{0};
    // Draw replay: the switch and the frame's sealed draws.
    bool replay_setting = false;
    native11::draw_replay::Sealed sealed;
    // Settings and switches read once, on the game's thread.
    uint32_t fold_mode = 0;              // [j2] fold_mode after a Balanced hold was applied
    bool referee_enabled = false, small_levels_setting = false, levels_nvidia_setting = false;
    sharpness::Strength sharp;         // chosen once for the frame: the game's own sharpness may be learned meanwhile
    uint32_t sharpness_slider = 0, jitter_r2 = 0, restart_ramp = 0;
    bool fg_wants = false, nr_wants = false;
    bool effects_on = false;             // DLAA switched on and not paused
    // Chosen on the game's thread before the recording (step 2): the replay buffer this frame's positions were
    // packed for (-1 none), and the slot's texture that holds the frame's final picture for the copy back.
    int replay_cur = -1;
    bool game_motion = false; // the slot holds this frame's copy of the game's motion picture
    SharedTexture* deliver = nullptr;
    bool own_sharp = false; // the sharpened picture has a texture of its own (Slot::sharp)
    // The provider's counts for this frame as they stand at the hand-over (step 3: the asks read these).
    uint32_t overlay_moved = 0, unjittered = 0;
    uint64_t left[na::referee::kLeftClasses]{};
    // Step 4: the D3D11 side queued before the recording (copy-in, its signal, the wait for the reserved effects value,
    // the copy back and the retire signal). The recording waits for native_in on its queue and must signal
    // effects_reserved on every path (FinishEnqueued).
    bool enqueued = false, waited = false, signalled = false, retire_failed = false;
    uint64_t native_in = 0, native_retire = 0, effects_reserved = 0;
};
bool Record(Session& s, Handover& h);
std::atomic<uint64_t> enqueued_frames{0}, enqueued_refusals{0}, refusal_copies{0}, refusal_copy_failures{0};
// A refused frame (step 4): the game's own picture (the slot's copy of it) into the texture the queued copy back reads.
bool RefusalCopy(Session& s, Slot& slot, SharedTexture& deliver)
{
    if (!slot.refusal) {
        if (FAILED(s.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.refusal_allocator))) ||
            FAILED(s.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.refusal_allocator.Get(), nullptr,
                                               IID_PPV_ARGS(&slot.refusal)))) {
            slot.refusal.Reset();
            slot.refusal_allocator.Reset();
            return false;
        }
    } else if (FAILED(slot.refusal_allocator->Reset()) || FAILED(slot.refusal->Reset(slot.refusal_allocator.Get(), nullptr))) {
        return false; // this slot's last refusal copy retired with the slot
    }
    auto* list = slot.refusal.Get();
    Barrier(list, slot.color.Effects(), kCommon, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Barrier(list, deliver.Effects(), kCommon, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyResource(deliver.Effects(), slot.color.Effects());
    Barrier(list, slot.color.Effects(), D3D12_RESOURCE_STATE_COPY_SOURCE, kCommon);
    Barrier(list, deliver.Effects(), D3D12_RESOURCE_STATE_COPY_DEST, kCommon);
    if (FAILED(list->Close())) return false;
    ID3D12CommandList* lists[] = {list};
    s.queue->ExecuteCommandLists(1, lists);
    return true;
}
// Ends a frame whose copy back was queued first: the queue waits for the copy-in if the recording did not get that
// far, a refused frame gets the game's own picture into `deliver`, and the reserved value is signalled.
HRESULT FinishEnqueued(Session& s, Handover& h, bool shown)
{
    if (h.signalled) return S_OK;
    h.signalled = true;
    auto& slot = *s.slots[h.index];
    if (!h.waited && SUCCEEDED(s.fences.WaitEffects(h.native_in))) h.waited = true;
    if (!shown && h.deliver != &slot.color) {
        // (At full size with sharpening the copy back reads the slot's colour, which still holds the game's picture.)
        const bool copied = h.waited && RefusalCopy(s, slot, *h.deliver);
        (copied ? refusal_copies : refusal_copy_failures).fetch_add(1, std::memory_order_relaxed);
        if (!copied) {
            static std::atomic<int> said{0};
            if (said.fetch_add(1, std::memory_order_relaxed) < 4)
                na::eventlog::Emit("native11_deliver", "frame=%llu refused, and the game's own picture could not be put back for the queued copy",
                                   static_cast<unsigned long long>(h.frame.frame));
        }
    }
    return s.fences.SignalReserved(h.effects_reserved);
}
// The next frame's sample, asked with the values the hand-over read (step 3: answered at the present).
void RunAsk(Session& s, const JitterAsk& a)
{
    const auto& frame = a.frame;
    const auto phase = static_cast<uint32_t>(frame.frame);
    const bool r2 = a.r2;
    const na::fold::Mode level = a.fold_next;
    const auto requested = na::fold::ModeFrom(a.fold_mode);
    const auto spacing = na::fold::JitterSpacing(requested == na::fold::Mode::Off ? requested : level, requested);
    const auto fold_block = spacing.block;
    const auto fold_pick = spacing.pick;
    const bool spaced = fold_block.x * fold_block.y > 1;
    // Positions per cycle by the level on screen (core/fold_shading.hpp JitterCycle: 16 / 20 / 24 / 32), the
    // same for both sequences and for both upscaling methods: the world drawn small has the count of its
    // level (it had DLAA's), the Fold the count of its blocks.
    // The smaller window (DLSS at Present) has the count of its level, as the world drawn small has.
    const uint32_t positions = spaced ? na::fold::JitterPhases(spacing, na::fold::kCycleDlaa)
                                      : na::fold::JitterCycle(a.physical ? frame.world_level : a.deferred_level);
    const char* const sequence = neural_alias::jitter_sequence_name(r2, positions, a.fsr, a.dlss_model);
    static std::atomic<const char*> said_sequence{nullptr};
    if ((jitter_positions.exchange(positions, std::memory_order_relaxed) != positions) |
        (said_sequence.exchange(sequence, std::memory_order_relaxed) != sequence))
        na::eventlog::Emit("jitter_cycle", "api=dx11 positions=%u sequence=%s method=%s level=%u", positions, sequence,
                           spaced ? "upscaled-shading" : a.physical ? "upscaled" : a.deferred_level ? "small-window" : "dlaa",
                           spaced ? uint32_t(level) : a.physical ? frame.world_level : a.deferred_level);
    const auto sample = native11::DlaaJitterSample(phase, r2, positions, a.fsr, a.dlss_model);
    // The matched depth and material raster can use the full sequence.
    // VARIANT: referee/sample-locked-dropout
    // The Referee's reaction to pixels that drop out on some samples: the meshes the fixed rules
    // left on the game's grid take the sample too, and the sample stays at full strength while
    // it tries or keeps that (a weaker sample would hide the dropouts it is checking for).
    const bool still_meshes = !a.debug_jitter.value && referee::gpu::SceneStillMeshes(frame.presentation_source,
        referee::shadow::Path::Native11, frame.color.incarnation, frame.depth.incarnation, frame.scene_stream,
        frame.frame, frame.screen_proof);
    native11::SetStillMeshJitter(still_meshes);
    native11::late_overlays::Configure(settings::Get().j2_late_overlays.load(std::memory_order_relaxed) != 0,
        a.deferred_level ? "the smaller window draws the scene smaller than the picture" : fg::WantsInputs() ? "Frame Generation is on" :
        nr::WantsInputs() ? "Neural Rendering is on" : nullptr, settings::Get().j2_late_overlay_pictures.load(std::memory_order_relaxed));
    {   // VARIANT: jitter/scene-overlays | jitter/depth-tested-only: the Referee's overlay watch decides (on
        // unless dropouts followed the move); it reads this frame's counts.
        referee::gpu::NoteSceneMeshes(referee::shadow::Path::Native11, frame.frame, a.overlay_moved, a.unjittered);
        const char* why = nullptr;
        const bool overlays = a.debug_jitter.value || referee::gpu::SceneOverlays(frame.presentation_source, referee::shadow::Path::Native11, &why);
        native11::SetSceneOverlayJitter(overlays, why);
        // VARIANT: referee/coverage-trial: this frame's draws left off the jitter, by class, to the Referee; its
        // classes back to the provider.
        uint64_t left[na::referee::kLeftClasses];
        std::copy(std::begin(a.left), std::end(a.left), left);
        referee::gpu::NoteLeftByClass(referee::shadow::Path::Native11, left);
        const auto decision = referee::gpu::LastCoverageDecision(referee::shadow::Path::Native11);
        native11::SetCoverage(referee::gpu::CoverageMoveMask(referee::shadow::Path::Native11), decision.trial, decision.decisions,
                              decision.cls, decision.kept, decision.harm);
        native11::AskWhoPainted(decision.unexplained);
    }
    const auto amount = !frame.raster.shader_depth_aligned && !still_meshes && !a.debug_jitter.value &&
        frame.recovery_tool == referee::RecoveryTool::None &&
        referee::RouteTrial::WatchTicket(frame.trial_ticket)
        ? referee::gpu::SceneJitterAmount(frame.presentation_source, referee::shadow::Path::Native11,
            frame.color.incarnation, frame.depth.incarnation, frame.scene_stream, frame.frame, frame.screen_proof)
        : referee::normal_jitter;
    s.requested_jitter_frame = frame.frame + 1;
    s.requested_jitter_amount = amount;
    // VARIANT: jitter/ramp-after-restart: no offset on the first frame after a history restart, then back in steps.
    const float ramp = neural_alias::RestartJitterScale(a.since_restart + 1, a.restart_ramp);
    if (ramp < 1.f) restart_ramped.fetch_add(1, std::memory_order_relaxed);
    // A folded level: the sample moves around the kept pixel's block, at the block's scale.
    // With the game's own TAA in use the game shifts its samples too: ours only fill what its pattern leaves open.
    // No offset either while DLSS loads beside the game: those frames are shown as the game drew them, and would shake.
    const double strength = dlss::Loading() ? 0.0 : double(amount * .01f) * ramp;
    const auto own = native11::TaaOwnSample(s.requested_jitter_frame, sample.x_pixels * strength, sample.y_pixels * strength, fold_block.x, fold_block.y,
                                            na::fold::KeptPixelCentring(fold_block.x, fold_pick.x), // 0 for a one-pixel block
                                            na::fold::KeptPixelCentring(fold_block.y, fold_pick.y), a.deferred_level != 0, a.physical, na::fold::RasterBorder(spacing));
    s.requested_jitter_x = own.x;
    s.requested_jitter_y = own.y;
    // The viewport is widened by the largest offset this spacing can give (the first column and row stay drawn).
    native11::SetNextJitter(s.requested_jitter_x * a.scale_x,
                            s.requested_jitter_y * a.scale_y, own.border, own.stay_wide && !dlss::Loading());
}
void FinishPending(Session& s)
{
    for (unsigned i = 0; i < g_pending.count; ++i) RunAsk(s, g_pending.asks[i]);
    g_pending.count = 0;
    if (g_pending.trace) {
        g_pending.trace = false;
        g_trace.next_frame = s.requested_jitter_frame; g_trace.amount = s.requested_jitter_amount;
        g_trace.next_x = s.requested_jitter_x; g_trace.next_y = s.requested_jitter_y;
        TraceWrite(g_pending.trace_frame, g_pending.trace_ok, g_pending.trace_ok ? nullptr : g_pending.trace_why);
    }
    g_pending_any.store(false, std::memory_order_release);
}

// What follows a recording, on the thread that ran it: a frame whose copy back was queued first has its reserved value
// signalled whatever the recording did, and its slot is in use until that copy back has retired.
bool FinishRecord(Session& s, Handover& h, bool ok)
{
    if (!h.enqueued) {
        if (ok) s.enqueued_refused = false; // a frame delivered on the plain route opens the queued one again
        return ok;
    }
    const HRESULT signalled = FinishEnqueued(s, h, ok);
    auto& slot = *s.slots[h.index];
    slot.native_done = h.retire_failed ? h.native_in : h.native_retire;
    slot.effects_done = h.effects_reserved;
    s.enqueued_refused = !ok;
    if (!ok) enqueued_refusals.fetch_add(1, std::memory_order_relaxed);
    if (h.retire_failed) return FailSession(s, "Native result submission failed.");
    if (FAILED(signalled) && ok) return FailSession(s, "DX12 effects submission failed.");
    return ok;
}
// Hand-over step 5: the worker. The game's thread hands it one frame whose D3D11 side is queued already (step 4) and
// goes on drawing; the worker records and submits the frame's D3D12 work under `mutex`, exactly as the hand-over would
// have. The game's thread waits for it at the frame's present and at the next hand-over, so frames are recorded one at
// a time and in order, and everything the present and the next frame read is final by then.
enum Plain : uint32_t { kPlainRoute, kSwitchedOff, kSingleThreaded, kPlainKinds };
constexpr const char* kPlainNames[kPlainKinds] = {"not_queued", "switched_off", "device_single_threaded"};
struct Worker {
    std::mutex m;
    std::condition_variable cv;
    std::unique_ptr<Handover> job; // the frame handed over (owned by the worker from Queued to Done)
    enum State { Idle, Queued, Done } state = Idle;
    bool result = false;
    double ms = 0;                 // the worker's time on the last frame
    bool started = false;
    // Counts for the log line.
    uint64_t frames = 0, worker_frames = 0, plain[kPlainKinds]{}, waits[2]{}, late_refusals = 0;
    // The frames under plain[kPlainRoute] by the reason the game's thread gave (the literals of EvaluateFrameTimed's step 4).
    struct Why { const char* text = nullptr; uint64_t frames = 0; double ms = 0; } not_queued[12];
    Why* recorded_here = nullptr; // the entry of the frame the game's thread records itself now
    double longest_wait_ms = 0, worker_ms = 0, wait_ms[2]{};
    uint64_t logged_at = 0;
};
Worker g_work;
double NowMs() { LARGE_INTEGER t, f; QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f); return double(t.QuadPart) * 1000.0 / double(f.QuadPart); }
void WorkerMain()
{
    for (;;) {
        std::unique_lock<std::mutex> lk(g_work.m);
        g_work.cv.wait(lk, [] { return g_work.state == Worker::Queued; });
        Handover& h = *g_work.job;
        lk.unlock();
        const double t0 = NowMs();
        bool ok;
        {
            native11::OwnWorkScope own; // the recording's D3D11 calls (shared images) are ours, not the game's
            std::lock_guard<std::mutex> work(mutex);
            const na::diag::handover::WorkerScope timed(h.frame.frame);
            auto& s = State();
            ok = FinishRecord(s, h, Record(s, h));
        }
        const double ms = NowMs() - t0;
        lk.lock();
        g_work.result = ok;
        g_work.ms = ms;
        g_work.state = Worker::Done;
        lk.unlock();
        g_work.cv.notify_all();
    }
}
void LogWorker(bool force)
{   // g_work.m held. One line every 10 s.
    const uint64_t now = GetTickCount64();
    if (!force && now - g_work.logged_at < 10000) return;
    g_work.logged_at = now;
    char plain[160] = "";
    int at = 0;
    for (uint32_t i = 0; i < kPlainKinds; ++i)
        at += std::snprintf(plain + at, sizeof plain - at, "%s%s=%llu", i ? " " : "", kPlainNames[i], static_cast<unsigned long long>(g_work.plain[i]));
    uint64_t synchronous = 0;
    for (const auto n : g_work.plain) synchronous += n;
    char reasons[480] = ""; // only the reasons that occurred
    at = 0;
    for (const auto& w : g_work.not_queued)
        if (w.text && at < int(sizeof reasons) - 64)
            at += std::snprintf(reasons + at, sizeof reasons - at, "%s\"%s\"=%llu/%.3f", at ? " " : "", w.text,
                                static_cast<unsigned long long>(w.frames), w.ms / double(w.frames));
    const double carried = g_work.worker_frames ? double(g_work.worker_frames) : 1.0;
    na::eventlog::Emit("native11_handover_worker",
        "on=%u frames=%llu worker_frames=%llu synchronous_frames=%llu{%s} waits{present=%llu handover=%llu longest_ms=%.2f} "
        "ms_per_worker_frame{recording=%.3f waited_at_present=%.3f waited_at_next_handover=%.3f} "
        "late_refusals=%llu game_thread_ms_saved=%.1f worker_ms=%.1f queued_frames=%llu queued_refusals=%llu refusal_copies=%llu refusal_copy_failures=%llu "
        "not_queued_why{%s} why=\"since the start; not_queued_why{reason=frames/ms each} is our recording on the game's own thread, "
        "ms_per_worker_frame the recording beside it and how long the game's thread still stood waiting for it\"",
        settings::Get().handover_worker.load(std::memory_order_relaxed), static_cast<unsigned long long>(g_work.frames),
        static_cast<unsigned long long>(g_work.worker_frames), static_cast<unsigned long long>(synchronous), plain,
        static_cast<unsigned long long>(g_work.waits[0]), static_cast<unsigned long long>(g_work.waits[1]), g_work.longest_wait_ms,
        g_work.worker_ms / carried, g_work.wait_ms[0] / carried, g_work.wait_ms[1] / carried,
        static_cast<unsigned long long>(g_work.late_refusals), g_work.worker_ms - g_work.wait_ms[0] - g_work.wait_ms[1], g_work.worker_ms,
        static_cast<unsigned long long>(enqueued_frames.load()), static_cast<unsigned long long>(enqueued_refusals.load()),
        static_cast<unsigned long long>(refusal_copies.load()), static_cast<unsigned long long>(refusal_copy_failures.load()), reasons);
}
void WaitWorker(int where)
{
    std::unique_ptr<Handover> h;
    bool ok = false;
    {
        std::unique_lock<std::mutex> lk(g_work.m);
        if (g_work.state == Worker::Idle) return;
        if (g_work.state != Worker::Done) {
            const na::stall::Step stall("DX11: waiting for DLAA's recording thread to finish this picture");
            const double t0 = NowMs();
            g_work.cv.wait(lk, [] { return g_work.state == Worker::Done; });
            const double waited = NowMs() - t0;
            ++g_work.waits[where ? 1 : 0];
            g_work.wait_ms[where ? 1 : 0] += waited;
            if (waited > g_work.longest_wait_ms) g_work.longest_wait_ms = waited;
        }
        h = std::move(g_work.job);
        ok = g_work.result;
        g_work.worker_ms += g_work.ms;
        g_work.state = Worker::Idle;
        if (!ok) ++g_work.late_refusals;
        LogWorker(false);
    }
    if (!ok) {
        // Handed over as delivered: the provider learns it was not, before the frame ends.
        native11::NoteLateRefusal(h->frame.frame);
        static std::atomic<unsigned> said{0};
        if (said.fetch_add(1, std::memory_order_relaxed) < 16)
            na::eventlog::Emit("native11_handover_worker", "late_refusal frame=%llu why=\"%s\" (the next frames take the game's thread until one is delivered there)",
                               static_cast<unsigned long long>(h->frame.frame), reason.load(std::memory_order_relaxed));
    }
    if (TraceFile()) NoteTrace(h->frame.frame, ok);
}
// The game's thread: whether this queued frame goes to the worker, and the reason when not.
bool ToWorker(Session& s, const Handover& h)
{
    std::lock_guard<std::mutex> lk(g_work.m);
    ++g_work.frames;
    uint32_t why = kPlainKinds;
    g_work.recorded_here = nullptr;
    if (!h.enqueued) {
        why = kPlainRoute;
        const char* const text = h.not_queued_why ? h.not_queued_why : "not said";
        for (auto& w : g_work.not_queued)
            if (!w.text || !std::strcmp(w.text, text)) { w.text = text; ++w.frames; g_work.recorded_here = &w; break; }
    }
    else if (!settings::Get().handover_worker.load(std::memory_order_relaxed)) why = kSwitchedOff;
    else if (s.native->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED) why = kSingleThreaded; // its device is not to be called from another thread
    if (why != kPlainKinds) { ++g_work.plain[why]; LogWorker(false); return false; }
    ++g_work.worker_frames;
    if (!g_work.started) {
        g_work.started = true;
        std::thread(WorkerMain).detach(); // lives as long as the process, like the session it records for
        na::eventlog::Emit("native11_handover_worker", "started: frames that queue their copy back are recorded beside the game's thread");
    }
    return true;
}

bool EvaluateFrameTimed(void* context, const native11::SceneFrame& frame)
{
    namespace split = na::diag::handover; // log only: each Lap names the step that ends there
    split::t_frame.number = frame.frame;
    // The native provider has witnessed a real rendered scene. Wake the
    // existing session worker so it can qualify settings and enable effects.
    if (context) host::RendererObserved();
    WaitWorker(1); // hand-over step 5: one frame at a time, in order
    g_last_to_worker = false;
    // A second hand-over before a present: the last one's asks are answered first, as they were inside it.
    if (g_pending_any.load(std::memory_order_acquire) && g_first_setup.load(std::memory_order_acquire) != 1) {
        std::lock_guard<std::mutex> lk(mutex);
        FinishPending(State());
    }
    native11::SetNextJitter(0, 0);
    // Seal at the scene boundary. Later draws belong to post-processing or HUD.
    const bool replay_setting = settings::Get().j2_draw_replay.load(std::memory_order_relaxed) != 0 &&
                                SUCCEEDED(State().replay_handoff_hr.load(std::memory_order_relaxed));
    auto sealed = replay_setting ? native11::draw_replay::Seal(frame.frame) : native11::draw_replay::Sealed{};
    if (!context || !j2::Enabled() || j2::Paused()) return Skip("DLAA paused.");
    if (g_first_setup.load(std::memory_order_acquire) == 1) return Skip(kGettingReady); // its thread holds `mutex`
    std::lock_guard<std::mutex> lock(mutex);
    FreeLeftSessions();
    {
        ComPtr<ID3D11Device> now;
        static_cast<ID3D11DeviceContext*>(context)->GetDevice(&now);
        const auto& was = State();
        // The companion program (32-bit games) is bound to its first device: it stays with that one.
        if (was.asked && now && was.asked.Get() != now.Get() && !was.companion) {
            MoveSession(now.Get());
            return Skip("The game moved to another graphics device: DLAA is starting there.");
        }
    }
    auto& s = State();
    if (s.failed) {
        // One failed step (an image that could not be made during a size change, a list that would
        // not close) used to end DLAA until the game was restarted. It is tried again after a wait
        // that grows; after five more failures in a row it stays off, with the reason kept on screen.
        auto retry = s.retry;
        bool retried = false;
        if (!retry.MayRun(GetTickCount64(), 0, &retried) ||
            (retried && !na::referee_ledger::BeginChange(na::referee::Control::StartRetry, 0, 1,
                "the failed start finished its wait and can be tried again")))
            return Skip(s.failed_why[0] ? s.failed_why : "DLAA stopped after a failure.");
        s.retry = retry;
        s.failed = false;
        if (retried) na::eventlog::Emit("native11_session", "trying again after \"%s\" (try %u)", s.failed_why, s.retry.Tries());
        // The failure was the first set-up itself (no effects device, DLSS did not start): the set-up is
        // run again from the beginning on its own thread. Before this the wait ended, the set-up was
        // counted as done and never ran again, so the same failure was reported three times and DLAA
        // stayed off until the game was restarted.
        if (!s.native && g_first_setup.load(std::memory_order_acquire) == 2) {
            dlss::ForgetFailedStart();
            g_first_setup.store(0, std::memory_order_release);
            na::eventlog::Emit("first_setup", "api=dx11 the first set-up failed earlier; it is run again from the beginning (try %u)", s.retry.Tries());
        }
    }
    {   // Draw replay off for a few seconds: its buffers on both devices are given back once every frame
        // that used them has retired (made again when replay is next on).
        static ULONGLONG off_since = 0;
        static bool released = true;
        if (replay_setting) { off_since = 0; released = false; }
        else if (!released) {
            if (!off_since) off_since = GetTickCount64();
            else if (GetTickCount64() - off_since > 3000) {
                bool all = true;
                for (auto& b : s.replay_buffers) {
                    if (b.buffer && s.fences.Retired(b.native_done, b.effects_done)) b.buffer.Reset();
                    all = all && !b.buffer;
                }
                for (auto& sl : s.slots) {
                    if (!sl) continue;
                    if (sl->positions.Effects() && s.fences.Retired(sl->native_done, sl->effects_done)) { sl->positions_view.Reset(); sl->positions.Reset(); }
                    all = all && !sl->positions.Effects();
                }
                if (all) {
                    s.replay_prev = -1;
                    native11::draw_replay::ReleaseBuffers();
                    ReplayVram(s, "draw replay has been off for a few seconds: its buffers are released");
                    released = true;
                }
            }
        }
    }
    auto* ctx = static_cast<ID3D11DeviceContext*>(context);
    ComPtr<ID3D11Device> native;
    ctx->GetDevice(&native);
    if (s.native && native.Get() != s.native.Get()) return Skip("Native DX11 device changed.");
    const auto& c = frame.color;
    const auto& d = frame.depth;
    ComPtr<ID3D11Texture2D> color, depth;
    auto* cr = static_cast<ID3D11Resource*>(c.d3d11_resource);
    auto* dr = static_cast<ID3D11Resource*>(d.d3d11_resource);
    if (!cr || !dr || FAILED(cr->QueryInterface(IID_PPV_ARGS(&color))) ||
        FAILED(dr->QueryInterface(IID_PPV_ARGS(&depth)))) return Skip("Scene textures unavailable.");
    D3D11_TEXTURE2D_DESC cd{}, dd{};
    UINT csub, dsub, cw, ch, dw, dh;
    if (!Subresource(color.Get(), c, cd, csub, cw, ch) || !Subresource(depth.Get(), d, dd, dsub, dw, dh)) {
        // The tester 2026-11-21: one rule for every kind of game anti-aliasing, in these words. The sample
        // counts go to the log so a results file still says what was seen.
        if (cd.SampleDesc.Count > 1 || dd.SampleDesc.Count > 1) {
            static unsigned said = 0;
            if (said < 4) {
                ++said;
                na::eventlog::Emit("native11_game_aa", "color_samples=%u depth_samples=%u", cd.SampleDesc.Count,
                                   dd.SampleDesc.Count ? dd.SampleDesc.Count : 1);
            }
            native_present::small_window::GameAntiAliasing(true); // the smaller window waits at full size meanwhile
            return Skip(game_msaa::Why());
        }
        return Skip("Scene texture layout unsupported (mip, array slice or active area outside the texture).");
    }
    native_present::small_window::GameAntiAliasing(false);
    auto cf = static_cast<DXGI_FORMAT>(c.view_format);
    // VARIANT: colour/srgb-view-as-stored
    // A picture the game writes through an sRGB view holds
    // the same display-ready bytes as one written plainly; they are carried as stored, through
    // the plain 8-bit sibling, so nothing is converted on the way in or out.
    cf = na::color::ViewFormat(cf);
    const bool hdr = na::color::IsFloatScene(cf);
    if (!CarriesPicture(s, cf)) {
        native11::PictureRefusedAsStored(c.resource, d.resource); // the scene choice looks for another picture
        if (cf == DXGI_FORMAT_B8G8R8A8_UNORM || cf == DXGI_FORMAT_R10G10B10A2_UNORM || cf == DXGI_FORMAT_R32G32B32A32_FLOAT)
            return Skip("This graphics card or driver cannot share the scene colour's format with DLSS.");
        if (cf == DXGI_FORMAT_B8G8R8X8_UNORM || cf == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB)
            return Skip("Scene colour is an 8-bit picture stored blue-first without alpha (BGRX); that is not supported yet.");
        return Skip("Scene colour format unsupported.");
    }
    ImageDesc ci{c.active_w, c.active_h, cf, true};
    const DXGI_FORMAT df = na::depth::IsDepth24(dd.Format) ? DXGI_FORMAT_R24G8_TYPELESS :
        dd.Format == DXGI_FORMAT_R32G8X24_TYPELESS || dd.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT
        ? DXGI_FORMAT_R32G8X24_TYPELESS : DXGI_FORMAT_R32_FLOAT;
    ImageDesc di{dw, dh, DXGI_FORMAT_R32_FLOAT, true}; // our shaders convert it, or put the world's depth back (world_depth_pass.hpp)
    if (dw != ci.width || dh != ci.height || d.active_x || d.active_y ||
        !CompatibleImageCopy(dd, dsub, {dw, dh, df})) return Skip("Scene depth requires a different preparation path.");
    // Validate the format family against the full source mip, then copy just
    // the active colour rectangle into the prepared top-left input.
    if (!CompatibleImageCopy(cd, csub, {cw, ch, cf})) return Skip("Scene colour copy incompatible.");
    // VARIANT: camera/optional
    // [j2] camera: 2 = a camera is required (as before 2026-11-16), 1 = used when found, 0 = never
    // looked for. A camera can improve the motion; it never decides whether DLAA starts, keeps
    // delivering or keeps its history.
    const int camera_setting = referee::EffectiveCamera(settings::Get().j2_camera.load(std::memory_order_relaxed));
    camera::CameraFrame cam{};
    const uint64_t preceding_camera_frame = s.camera_frame;
    bool same_camera_source = false;
    if (frame.camera_known && camera_setting != 0) cam = Pose(s, frame, ci.width, ci.height, same_camera_source);
    if (camera_setting == 2 && !cam.valid) return Skip("Waiting for the current scene camera.");
    // VARIANT: motion/measured-total
    // Whose motion this frame gets. The camera's, when there is a valid one. Measured from the two
    // pictures (j2/compute_flow Frame::total) when there is none, and also on the frame a camera
    // first appears while measured frames are being delivered: the tracker has no previous camera
    // on that frame and would ask for a reset that the measured motion does not need.
    // VARIANT: camera/cut-confirmed-by-pictures
    // A cut the camera reports (it jumped, turned or zoomed past its limits) restarts DLSS's history only
    // when the two pictures confirm a new scene (the measured cut test in j2/compute_flow). Until then the
    // frame is measured: its motion comes from the pictures, the camera's motion for it is dropped, and the
    // history is kept (Hearts of Iron IV, 2026-11-27: map pans and zooms tripped the camera's limits about
    // six times a second and every one restarted DLSS). A camera the setting requires keeps the old rule.
    const bool camera_cut_unconfirmed = camera_setting == 1 && cam.valid && cam.camera_cut && !frame.scene_changed;
    // VARIANT: camera/judged-by-pictures
    // A camera the pictures keep contradicting is dropped by the Referee (diag/camera_trust.hpp): the frame is
    // measured, exactly as when no camera was found. A camera the setting requires is not judged.
    using CameraDecision = camera_trust::Decision;
    const auto camera_decision = camera_setting == 1 && cam.valid
        ? camera_trust::Frame(j2::compute_flow::CameraLane::Dx11, frame.scene_stream, frame.frame, frame.scene_changed)
        : CameraDecision::Camera;
    const bool checking_camera_cut = camera_decision == CameraDecision::VerifyCut;
    const bool camera_refuted = camera_decision != CameraDecision::Camera ||
        (frame.camera.withhold_pair && !frame.scene_changed && camera_setting == 1);
    const bool camera_jump = cam.valid && handover::CameraJumpSpeaks(cam.jumped, camera_decision == CameraDecision::Measured,
                                                                     frame.camera.withhold_pair && !frame.scene_changed && camera_setting == 1);
    const bool needs_measurement = camera_setting != 2 &&
        (camera_setting == 0 || !cam.valid || camera_cut_unconfirmed || camera_refuted ||
            (cam.camera_cut && s.measured_last && frame.frame == s.last_frame + 1 && !frame.scene_changed));
    const bool unstable_viewport = na::viewport::Unstable(frame.raster.mixed_translation, frame.raster.border,
                                                         s.last_frame, s.delivered_border);
    if (unstable_viewport) sealed = {}; // no positions from this frame in either adjacent replay pair
    const bool viewport_measure = unstable_viewport && !needs_measurement && camera_setting == 1;
    bool measured = needs_measurement || viewport_measure;
    camera_trust::NoteLens(j2::compute_flow::CameraLane::Dx11, cam.valid ? cam.fov_y : 0, cam.valid && !measured, frame.frame);
    if (cam.valid && cam.camera_cut) {
        static const char* const kWhy[] = {"none", "no_history", "gap", "translation", "rotation", "fov", "origin"};
        cuts_camera.fetch_add(1, std::memory_order_relaxed);
        if (measured) cuts_measured_instead.fetch_add(1, std::memory_order_relaxed);
        na::eventlog::Emit("camera_cut", "api=dx11 frame=%llu why=%s value=%.4g verdict=%s previous_pose=%llu delivered=%llu same_binding=%d same_scene=%d paired_source=%d", static_cast<unsigned long long>(frame.frame),
                           kWhy[cam.cut_reason < 7 ? cam.cut_reason : 0], cam.cut_value,
                           measured ? "measured_instead (history kept unless the pictures show a new scene)" : "reset (the camera is required)",
                           static_cast<unsigned long long>(preceding_camera_frame), static_cast<unsigned long long>(s.last_frame),
                           frame.stream != 0 && frame.stream == s.stream, frame.scene_stream != 0 && frame.scene_stream == s.scene_stream, same_camera_source);
    }
    using Tool = referee::RecoveryTool;
    const uint32_t preset = settings::Get().j2_preset.load();
    auto base_quality = j2::WorldQuality(frame.world_level);
    const bool jitter_requested = j2::Jitter();
    const neural_alias::JitterDiagnostic debug_jitter{settings::Get().j2_debug_jitter.load(std::memory_order_relaxed)};
    const auto configuration = [&](uint32_t effective_preset) {
        return referee::EvaluationConfiguration(effective_preset, cf, df, hdr, frame.reversed_depth,
            camera_setting, measured, jitter_requested, j2::flow::Enabled(), debug_jitter.value);
    };
    // Settings changes take precedence even between GPU observations.
    const auto shown_quality = frame.world_level ? base_quality : fold::ShownQuality(base_quality, s.fold.hand.shown);
    const Tool tool = frame.recovery_tool != Tool::None && settings::Get().referee_enabled.load() &&
        frame.recovery_configuration == configuration(j2::PresetFor(preset, shown_quality, !frame.world_level && s.fold.hand.shown != fold::Mode::Off ? j2::PresetRoute::Fold : j2::PresetRoute::InFrame)) ? frame.recovery_tool : Tool::None;
    observe::HostWorkScope own;
    s.asked = native;
    if (!s.native && g_first_setup.load(std::memory_order_acquire) == 0 && na::first_setup::InlineForTests().load(std::memory_order_relaxed)) {
        const uint64_t began = GetTickCount64();
        const bool ok = Start(s, native.Get()); // tests that count frames from the first call (core/first_setup.hpp)
        na::eventlog::Emit("first_setup", "api=dx11 %s inside the first call (tests only; the product runs it on its own thread): device, queue and DLSS start %llu ms",
                           ok ? "ready" : "FAILED", static_cast<unsigned long long>(GetTickCount64() - began));
        g_first_setup.store(2, std::memory_order_release);
    }
    if (!s.native && g_first_setup.load(std::memory_order_acquire) == 0) {
        // Not on the game's thread. This frame and the ones until it finishes are left as the game drew them.
        g_first_setup.store(1, std::memory_order_release);
        const bool replay_wanted = replay_setting;
        const bool flow_wanted = measured || j2::flow::Enabled();
        const unsigned w = ci.width, h = ci.height;
        std::thread([native, replay_wanted, flow_wanted, w, h, working = std::make_shared<na::first_setup::Working>()] {
            const uint64_t began = GetTickCount64();
            bool ok;
            uint64_t start_ms, passes_ms;
            {
                std::lock_guard<std::mutex> setup(mutex);
                auto& st = State();
                observe::HostWorkScope own;
                ok = Start(st, native.Get());
                start_ms = GetTickCount64() - began;
                if (ok) {
                    // The levels' pass, when levels are in use (asked for again where it is used; nothing is built twice).
                    if (!st.companion && settings::Get().j2_fold_mode.load(std::memory_order_relaxed))
                        st.fold.Init(st.device.Get(), kSlots);
                    if (replay_wanted && !st.replay_tried) {
                        st.replay_tried = true;
                        if (st.replay.Init(st.device.Get())) st.replay.SetLearnSink(&ReplayLearnSink);
                        na::eventlog::Emit("draw_replay11_pass", "ready=%d", st.replay.Ready() ? 1 : 0);
                    }
                    MakeGameMotion(st);
                    if (flow_wanted) j2::compute_flow::Warm(st.device.Get(), st.queue.Get(), w, h);
                }
                passes_ms = GetTickCount64() - began - start_ms;
            }
            na::eventlog::Emit("first_setup", "api=dx11 %s on its own thread (the game kept drawing): device, queue and DLSS start %llu ms, passes %llu ms",
                               ok ? "ready" : "FAILED", static_cast<unsigned long long>(start_ms), static_cast<unsigned long long>(passes_ms));
            g_first_setup.store(2, std::memory_order_release);
        }).detach();
        return Skip(kGettingReady);
    }
    if (!s.native) {
        // Says WHY: on the companion route the companion's own reason is the useful one.
        static char why[200];
        const auto remote = dlaa_remote::GetStats();
        if (!s.companion || !remote.reason[0]) return FailSession(s, s.start_why[0] ? s.start_why : "Native DX12 effects device could not start.");
        std::snprintf(why, sizeof why, "DLAA companion: %s", remote.reason);
        return FailSession(s, why);
    }
    // The motion measurement's working set for this picture size (also after a change of size).
    auto viewport_motion = viewport_measure ? ViewportMotion::PreferMeasured : ViewportMotion::Normal;
    if ((measured || j2::flow::Enabled()) && !j2::compute_flow::Warm(s.device.Get(), s.queue.Get(), ci.width, ci.height)) {
        if (!viewport_measure) return Skip(kGettingReady);
        measured = false;
        viewport_motion = ViewportMotion::CameraOnly;
    }
    const uint32_t level = settings::Get().j2_fold_mode.load(std::memory_order_relaxed);
    const bool physical = frame.world_level != 0;
    ID3D11Resource* destination = cr;
    UINT out_w = ci.width, out_h = ci.height;
    if (physical) {
        destination = static_cast<ID3D11Resource*>(frame.native_output.d3d11_resource);
        out_w = frame.native_output.width; out_h = frame.native_output.height;
        ComPtr<ID3D11Texture2D> out;
        D3D11_TEXTURE2D_DESC desc{};
        if (!destination || FAILED(destination->QueryInterface(IID_PPV_ARGS(&out)))) return Skip("World output disappeared.");
        out->GetDesc(&desc);
        if (s.companion || level != frame.world_level || !CompatibleImageCopy(desc, 0, {out_w, out_h, cf}))
            return Skip("World resolution changed before DLSS delivery.");
        if (out_w != ci.width || out_h != ci.height) {
            // A missing reduced scene returns to this verified destination on the next frame.
            if (measured || j2::flow::Enabled() || nr::WantsInputs())
                j2::compute_flow::Prepare(s.device.Get(), s.queue.Get(), out_w, out_h);
            else
                j2::compute_flow::Keep(out_w, out_h);
        }
    } else if (!s.companion && level && level <= 3 && frame.screen_proof && frame.scaled_reader.target) {
        if (s.optimal_level != level || s.optimal_w != cw || s.optimal_h != ch) {
            s.optimal = {};
            if (dlss::QueryOptimal(cw, ch, j2::WorldQuality(level), &s.optimal)) {
                s.optimal_level = level; s.optimal_w = cw; s.optimal_h = ch;
            }
        }
    }
    // DLAA over or in the place of the game's own TAA (native11 SceneFrame::taa_way): DLAA's picture goes
    // into the output of the game's temporal pass instead of back into the scene colour. That pass may write another
    // colour format, and a larger picture (it then also scales up, and DLSS does so in its place). Such a frame is never
    // queued ahead or given to the worker: a refusal is known before the provider leaves that pass out, and nothing is
    // written into the output when this frame is refused.
    const bool taa_place = frame.taa_output.d3d11_resource != nullptr;
    DXGI_FORMAT out_format = cf;
    UINT dest_sub = physical ? 0 : csub, dest_x = physical ? 0 : c.active_x, dest_y = physical ? 0 : c.active_y;
    if (taa_place) {
        const auto& t = frame.taa_output;
        if (physical) return Skip("The game's own TAA is kept: its 3D picture is drawn small.");
        auto* const out = static_cast<ID3D11Resource*>(t.d3d11_resource);
        ComPtr<ID3D11Texture2D> taa;
        D3D11_TEXTURE2D_DESC td{};
        UINT tw = 0, th = 0;
        if (FAILED(out->QueryInterface(IID_PPV_ARGS(&taa))) || !Subresource(taa.Get(), t, td, dest_sub, tw, th))
            return Skip("The game's own TAA is kept: its output is not a plain picture.");
        out_format = na::color::ViewFormat(static_cast<DXGI_FORMAT>(t.view_format)); // carried as stored, as the scene colour is
        if (!CarriesPicture(s, out_format))
            return Skip("The game's own TAA is kept: DLSS cannot write its output's colour format.");
        if (!CompatibleImageCopy(td, dest_sub, {tw, th, out_format}))
            return Skip("The game's own TAA is kept: its output's colour format is another than its view says.");
        out_w = t.active_w;
        out_h = t.active_h;
        const bool scales = out_w != ci.width || out_h != ci.height;
        if (scales && g_present_level.load(std::memory_order_acquire))
            return Skip("The game's own TAA is kept: it scales the picture up inside a frame that is scaled up already.");
        if (s.companion && (scales || out_format != cf))
            return Skip("The game's own TAA is kept: the 64-bit helper program makes the scene picture's own size and colour format only.");
        if (scales) base_quality = dlss::QualityForScale(ci.width, ci.height, out_w, out_h);
        if (g_present_level.load(std::memory_order_acquire) && out_format != cf)
            return Skip("The game's own TAA is kept: the smaller window needs the scene picture's own colour format there.");
        dest_x = t.active_x;
        dest_y = t.active_y;
        destination = out;
    }
    split::Lap(split::Checks);
    UINT index = 0;
    for (; index < kSlots; ++index) {
        const auto& slot = s.slots[index];
        if (!slot || s.fences.Retired(slot->native_done, slot->effects_done)) break;
    }
    if (index == kSlots) {
        // The game's thread is ahead of the graphics card (it happens whenever the card is the limit, e.g. with
        // Neural Rendering on): skipping here showed the game's raw picture for a frame and restarted DLAA's
        // history, about six times a second in Crusader Kings III (f4174a0e, 2026-12-01: a hard flicker).
        // Instead the thread waits a moment for the oldest slot, as a Present would make it wait.
        UINT oldest = 0;
        for (UINT i = 1; i < kSlots; ++i) if (s.slots[i]->native_done < s.slots[oldest]->native_done) oldest = i;
        const ULONGLONG wait_from = GetTickCount64();
        const bool freed = s.fences.WaitRetired(s.slots[oldest]->native_done, s.slots[oldest]->effects_done, kSlotWaitMs);
        slot_wait_ms.fetch_add(GetTickCount64() - wait_from, std::memory_order_relaxed);
        if (!freed) {
            busy.fetch_add(1, std::memory_order_relaxed);
            return Skip("Waiting for a free native frame slot.");
        }
        slot_waits.fetch_add(1, std::memory_order_relaxed);
        index = oldest;
    }
    split::Lap(split::SlotWait);
    s.viewport_motion[index] = viewport_motion;
    auto& owned = s.slots[index];
    bool slot_fresh = false;
    FreeOldSlots(s);
    SetAsideOldSizes(s, index, ci, df, out_w, out_h, out_format);
    if (!owned || !SlotFits(*owned, ci, df, out_w, out_h, out_format)) {
        auto slot = std::make_unique<Slot>();
        if (!Prepare(s, *slot, ci, di, df, out_w, out_h, out_format)) return FailSession(s, "Could not create shared native scene images.");
        if (s.companion && !dlaa_remote::Bind(index, ci.width, ci.height, slot->color.Effects(), slot->depth.Effects(),
                                              slot->motion.Get(), slot->output.Effects()))
            return FailSession(s, "The DLAA companion could not open the shared scene images.");
        if (owned) s.old_slots.push_back({std::move(owned), GetTickCount64()});
        owned = std::move(slot);
        slot_fresh = true;
    }
    if (!physical && level && level <= 3) {
        // The world drawn small is the first choice for every level; the Fold shows meanwhile and whenever it
        // cannot be had. Each reason for not asking is told, so the log and the menu can say WHY.
        if (!settings::Get().world_small_offered.load(std::memory_order_relaxed)) native11::NoteWorldHold(native11::WorldHold::Shelved);
        else if (s.companion) native11::NoteWorldHold(native11::WorldHold::HelperProgram);
        else if (!frame.scaled_reader.target || !frame.screen_proof) native11::NoteWorldHold(native11::WorldHold::Reader);
        else if (level != s.optimal_level || !s.optimal.valid || cw != s.optimal_w || ch != s.optimal_h)
            native11::NoteWorldHold(native11::WorldHold::NoRenderSize);
        else {
            // A candidate can remain unqualified indefinitely. Creating a smaller NGX feature
            // while the larger preset-M feature is still displayed corrupts its history.
            // Prepare only D3D11 surfaces here. Evaluate creates the NGX feature in queue
            // order on the first frame that actually supplies the smaller image.
            // The small picture's motion working set is built beside the game BEFORE the world is drawn small,
            // and kept while the level is asked for (the tester's CK3 run 2026-11-29: it was only asked for by the first
            // small frame, the two small frames after it were left out while it was built, the proven reader lost
            // its proof over that, and the Fold showed for seconds; on Balanced the set had been released again by
            // the next try, so that level never arrived).
            const bool flow_set = !(measured || j2::flow::Enabled()) ||
                                  j2::compute_flow::Warm(s.device.Get(), s.queue.Get(), s.optimal.render_w, s.optimal.render_h);
            if (flow_set) j2::compute_flow::Keep(s.optimal.render_w, s.optimal.render_h);
            if (!flow_set) native11::NoteWorldHold(native11::WorldHold::Preparing);
            else native11::PrepareWorldRaster(context, frame, level, s.optimal.render_w, s.optimal.render_h);
        }
    }
    // Balanced exists only as a smaller 3D picture. Where that is held (not while it is being prepared), the
    // level asked for becomes Quality, so the menu never names a level that is not on screen.
    if (level == na::fold::kLevelBalanced) {
        static uint32_t held_frames = 0;
        const auto route = native11::WorldRoute();
        held_frames = !physical && route.state == native11::WorldRouteStatus::State::Held ? held_frames + 1 : 0;
        if (held_frames >= 300) {
            held_frames = 0;
            settings::Get().j2_fold_mode.store(1, std::memory_order_relaxed);
            na::eventlog::Emit("dlss_level", "api=dx11 asked=Balanced now=Quality why=\"the 3D picture cannot be drawn smaller here: %s\"", native11::WorldHoldText(route.why));
        }
    }
    diag::crumbs::OnPresent(s.device.Get()); // the native DX11 route evaluates on its own D3D12 device
    // Both interop fences retired this slot. End the old recording before
    // reusing its private descriptors, flow history and effect ownership.
    na::recordings::Reset(owned->list.Get());
    if (owned->after) na::recordings::Reset(owned->after.Get());
    // Tier 1 from the game's own draws replayed with stream output (native11/draw_replay.hpp): the buffer this frame's
    // positions go to is chosen, and the game's context packs them, here on the game's thread before the recording.
    // The choice needs only the fences and the replay switch. A sample of ours written into the camera matrix
    // would sit inside the clip positions: replay is used with viewport jitter only. (The game's own is known per frame
    // and taken out of them: RasterFacts::held_px.)
    int replay_cur = -1;
    if (replay_setting && SUCCEEDED(s.replay_handoff_hr.load(std::memory_order_relaxed)) &&
        !sealed.draws.empty() && sealed.verts <= native11::draw_replay::kCapacity &&
        !frame.raster.in_positions) {
        auto& slot = *owned;
        if (!s.replay_tried) {
            s.replay_tried = true;
            if (s.replay.Init(s.device.Get())) s.replay.SetLearnSink(&ReplayLearnSink);
            na::eventlog::Emit("draw_replay11_pass", "ready=%d", s.replay.Ready() ? 1 : 0);
        }
        for (int i = 0; s.replay.Ready() && i < 3 && replay_cur < 0; ++i) {
            auto& b = s.replay_buffers[i];
            if (i == s.replay_prev) continue; // the history this frame reads
            if (!s.fences.Retired(b.native_done, b.effects_done)) continue;
            if (!b.buffer) {
                const HRESULT hr = MakeReplayBuffer(s.device.Get(), b.buffer);
                if (FAILED(hr)) { ReplayHandoffFailed(s, hr, "allocate_DX12_history_buffer"); break; }
                ReplayVram(s, "draw replay is on: the frames' replayed positions");
            }
            replay_cur = i;
        }
        if (replay_cur >= 0 && !slot.positions_view) {
            const ImageDesc pd{native11::draw_replay::kPackWidth, native11::draw_replay::kPackRows, DXGI_FORMAT_R8G8B8A8_UNORM, true};
            const char* operation = nullptr;
            HRESULT hr = slot.positions.Create(s.native.Get(), s.device.Get(), pd, &operation);
            if (SUCCEEDED(hr)) {
                operation = "create_DX11_pack_UAV";
                hr = s.native->CreateUnorderedAccessView(slot.positions.Native(), nullptr, &slot.positions_view);
            }
            if (FAILED(hr)) {
                slot.positions.Reset(); // This slot has retired and its new allocation has never been submitted.
                replay_cur = -1;
                ReplayHandoffFailed(s, hr, operation);
            } else {
                ReplayVram(s, "draw replay is on: this slot's packed positions");
            }
        }
        // The game's context packs the positions now (in its order: after the frame's last replayed
        // draw, before the native signal); the recording copies them out after its wait.
        if (replay_cur >= 0 && !native11::draw_replay::Pack(ctx, slot.positions_view.Get(), sealed.verts)) replay_cur = -1;
    }
    const bool game_motion = CopyGameMotion(s, *owned, ctx, frame, ci);
    // The frame snapshot: from here on the recording reads only these values and its own session state.
    Handover h;
    h.game_motion = game_motion;
    h.replay_cur = replay_cur;
    h.frame = frame;
    h.ctx = ctx; h.color = color; h.depth = depth; h.destination = destination;
    h.csub = csub; h.dsub = dsub; h.cw = cw; h.ch = ch;
    h.cf = cf; h.df = df; h.hdr = hdr; h.ci = ci;
    h.out_w = out_w; h.out_h = out_h; h.out_format = out_format; h.index = index;
    h.dest_sub = dest_sub; h.dest_x = dest_x; h.dest_y = dest_y; h.level = level; h.physical = physical;
    // Smaller window: the presenter shows this picture drawn small and DLSS runs on it at Present. Never with the
    // world drawn small, the Fold or the 64-bit helper (those make their own picture here).
    h.deferred = !physical && !s.companion && level == 0 && out_w == ci.width && out_h == ci.height
                 ? g_present_level.load(std::memory_order_acquire) : 0u;
    h.camera_setting = camera_setting; h.cam = cam; h.same_camera_source = same_camera_source;
    h.camera_cut_unconfirmed = camera_cut_unconfirmed; h.checking_camera_cut = checking_camera_cut; h.measured = measured;
    h.camera_jump = camera_jump;
    h.tool = tool; h.preset = preset; h.base_quality = base_quality; h.jitter_requested = jitter_requested; h.debug_jitter = debug_jitter;
    h.replay_setting = replay_setting; h.sealed = std::move(sealed);
    {
        const auto& options = settings::Get();
        h.fold_mode = options.j2_fold_mode.load(std::memory_order_relaxed);
        h.referee_enabled = options.referee_enabled.load(std::memory_order_relaxed) != 0;
        h.small_levels_setting = options.flow_small_picture_at_levels.load(std::memory_order_relaxed) != 0;
        h.levels_nvidia_setting = options.flow_nvidia_on_levels.load(std::memory_order_relaxed) != 0;
        // VARIANT: sharpening/in-the-place-of-the-games-taa. Sharpened there too: the game keeps that picture as its history,
        // but what its pass makes of it is written over (Cover) or never made (StandIn), and DLAA reads the scene, so no
        // picture is sharpened twice.
        h.sharpness_slider = options.j2_sharpness.load();
        h.jitter_r2 = options.j2_jitter_r2.load();
        h.restart_ramp = options.j2_restart_ramp.load(std::memory_order_relaxed);
        h.effects_on = j2::Enabled() && !j2::Paused();
        h.fg_wants = fg::WantsInputs();
        h.nr_wants = nr::WantsInputs();
    }
    {   // The picture copied back into the game's is one texture of the slot, chosen here: the sharpened picture when
        // sharpening will run (the slot's colour at full size, or its own sharp picture for the world drawn small),
        // else DLSS's output. The recording makes sure it holds the frame's final picture in every case, also when
        // sharpening fails.
        h.sharp = sharpness::Of((std::min)(h.sharpness_slider, 100u), tool == Tool::Sharpen);
        h.own_sharp = OwnSharp(ci, out_w, out_h, out_format);
        SharedTexture* const sharp_target = h.own_sharp ? &owned->sharp : &owned->color;
        // Smaller window: the frame keeps the game's own picture (the slot's colour holds it; nothing writes it).
        h.deliver = h.deferred ? &owned->color : h.sharp.total && sharp_target->Effects() ? sharp_target : &owned->output;
        sharpness::g_used.store(h.deferred || tool != Tool::None ? sharpness::kUnknown : h.deliver == sharp_target ? h.sharp.total : 0u, std::memory_order_relaxed);
    }
    h.overlay_moved = native11::OverlayMeshesMoved();
    h.unjittered = native11::UnjitteredSceneMeshes();
    native11::LeftByClass(h.left);
    {   // Step 4: on the frames that can take it, the D3D11 side of the frame is queued before the recording: the copy-in
        // and its signal, a wait for an effects value reserved now, the copy back from `deliver` and the retire signal.
        // The recording then only has to signal that value, on every path; a refused frame first gets the game's own
        // picture into `deliver` (FinishEnqueued), so the queued copy back writes back what the game drew.
        auto& slot = *owned;
        const char* plain = taa_place ? "in the place of the game's TAA" : physical ? "world drawn small" : s.companion ? "companion" :
            !h.deferred && capture::j2::Armed() ? "capture" : // (Frame Generation's and Neural Rendering's copies go on the recording's own list)
            slot_fresh ? "new slot" : s.enqueued_refused ? "last refused" :
            (s.enqueue_level != h.fold_mode || s.enqueue_format != ci.format) ? "level or format changed" :
            !h.deliver ? "no picture chosen" : nullptr;
        h.not_queued_why = plain;
        s.enqueue_level = h.fold_mode;
        s.enqueue_format = ci.format;
        if (!plain) {
            const D3D11_BOX box{c.active_x, c.active_y, 0, c.active_x + ci.width, c.active_y + ci.height, 1};
            ctx->CopySubresourceRegion(slot.color.Native(), 0, 0, 0, 0, color.Get(), csub, &box);
            CopyDepth(s, slot, ctx, depth.Get(), dsub, frame);
            split::Lap(split::CopyIn); // SignalNative laps its own signal and flush
            if (FAILED(s.fences.SignalNative(&h.native_in))) return FailSession(s, "Native scene submission failed.");
            h.effects_reserved = s.fences.ReserveEffects();
            if (!h.effects_reserved || FAILED(s.fences.WaitNative(h.effects_reserved))) {
                if (h.effects_reserved) s.fences.SignalReserved(h.effects_reserved);
                return FailSession(s, "Native result dependency failed.");
            }
            ctx->CopySubresourceRegion(destination, csub, c.active_x, c.active_y, 0, h.deliver->Native(), 0, nullptr);
            h.retire_failed = FAILED(s.fences.SignalNative(&h.native_retire, false));
            split::Lap(split::CopyBack);
            h.enqueued = true;
            enqueued_frames.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (ToWorker(s, h)) {
        // Step 5: the worker records this frame; the game's thread goes on. It is handed over as delivered (every check
        // the game's thread can make has passed); a refusal on the worker is told to the provider at the present.
        {
            std::lock_guard<std::mutex> lk(g_work.m);
            g_work.job = std::make_unique<Handover>(std::move(h));
            g_work.state = Worker::Queued;
        }
        g_work.cv.notify_all();
        g_last_to_worker = true;
        return true;
    }
    const double t0 = NowMs();
    const bool finished = FinishRecord(s, h, Record(s, h));
    {
        std::lock_guard<std::mutex> lk(g_work.m);
        if (g_work.recorded_here) g_work.recorded_here->ms += NowMs() - t0;
    }
    return finished;
}

// Smaller window: instead of DLSS inside the frame, this frame's depth is copied where only our queue writes it and
// the inputs DLSS needs at Present are staged (published once the list is submitted). `eval` holds the frame's
// motion, jitter and history decision as DLSS inside the frame would have had them.
bool StageDeferred(Session& s, Slot& slot, ID3D12GraphicsCommandList* list, const dlss::EvalDesc& eval, uint64_t frame,
                   uint32_t level, uint32_t preset, referee::RestartWhy why)
{
    ID3D12Resource* const depth = eval.depth;
    if (!depth || depth != slot.depth.Effects() || !eval.motion) return false;
    const D3D12_RESOURCE_DESC dd = depth->GetDesc();
    if (slot.deferred_depth) {
        const D3D12_RESOURCE_DESC have = slot.deferred_depth->GetDesc();
        if (have.Width != dd.Width || have.Height != dd.Height || have.Format != dd.Format) slot.deferred_depth.Reset();
    }
    if (!slot.deferred_depth) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC d = dd;
        d.Alignment = 0;
        d.Flags = D3D12_RESOURCE_FLAG_NONE;
        if (FAILED(s.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kRead, nullptr, IID_PPV_ARGS(&slot.deferred_depth)))) {
            slot.deferred_depth.Reset();
            return false;
        }
        slot.deferred_depth->SetName(L"NeuralAlias smaller-window depth (DX11)");
    }
    Barrier(list, depth, kRead, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Barrier(list, slot.deferred_depth.Get(), kRead, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyResource(slot.deferred_depth.Get(), depth);
    Barrier(list, depth, D3D12_RESOURCE_STATE_COPY_SOURCE, kRead);
    Barrier(list, slot.deferred_depth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kRead);
    PresentInputs& p = g_present_staged;
    p = {};
    p.valid = true;
    p.frame = frame;
    static uint64_t staged = 0; // one recorder at a time
    p.count = ++staged;
    p.level = level;
    p.w = eval.render_w; p.h = eval.render_h;
    p.preset = preset;
    p.queue = s.queue;
    p.depth = slot.deferred_depth;
    p.motion = eval.motion;
    p.jitter_x = eval.jitter_x; p.jitter_y = eval.jitter_y;
    p.mv_scale_x = eval.mv_scale_x; p.mv_scale_y = eval.mv_scale_y;
    p.reset = eval.reset;
    p.why = why;
    p.depth_inverted = eval.depth_inverted;
    p.mv_jittered = eval.mv_jittered;
    p.camera_near = eval.camera_near; p.camera_far = eval.camera_far;
    p.vertical_fov = eval.vertical_fov; p.infinite_depth = eval.infinite_depth;
    return true;
}

// The recording of our own D3D12 work for one handed-over frame (and, until the next steps move them, the
// D3D11 copies and the delivery). It reads the frame snapshot `h` and the session.
bool Record(Session& s, Handover& h)
{
    namespace split = na::diag::handover;
    using Tool = referee::RecoveryTool;
    const native11::SceneFrame& frame = h.frame;
    auto* ctx = h.ctx;
    const auto& c = frame.color;
    const auto& d = frame.depth;
    auto& color = h.color;
    auto& depth = h.depth;
    ID3D11Resource* const destination = h.destination;
    const UINT csub = h.csub, dsub = h.dsub;
    const DXGI_FORMAT cf = h.cf, df = h.df;
    const bool hdr = h.hdr;
    const ImageDesc ci = h.ci;
    const UINT out_w = h.out_w, out_h = h.out_h, index = h.index;
    const bool physical = h.physical;
    const int camera_setting = h.camera_setting;
    const camera::CameraFrame& cam = h.cam;
    const bool same_camera_source = h.same_camera_source, camera_cut_unconfirmed = h.camera_cut_unconfirmed;
    const bool checking_camera_cut = h.checking_camera_cut, measured = h.measured;
    const Tool tool = h.tool;
    const uint32_t preset = h.preset;
    const auto base_quality = h.base_quality;
    const bool jitter_requested = h.jitter_requested;
    const neural_alias::JitterDiagnostic debug_jitter = h.debug_jitter;
    const bool replay_setting = h.replay_setting;
    const auto& sealed = h.sealed;
    const auto configuration = [&](uint32_t effective_preset) {
        return referee::EvaluationConfiguration(effective_preset, cf, df, hdr, frame.reversed_depth,
            camera_setting, measured, jitter_requested, j2::flow::Enabled(), debug_jitter.value);
    };
    uint8_t recorded_tools = 0, applied_tool = 0;
    const auto recorded = [&](Tool alternative) {
        recorded_tools |= referee::Bit(alternative);
        if (alternative == tool) applied_tool |= referee::Bit(alternative);
    };
    observe::HostWorkScope own;
    auto& slot = *s.slots[index];
    auto* list = slot.list.Get();
    if (FAILED(slot.allocator->Reset()) || FAILED(list->Reset(slot.allocator.Get(), nullptr)))
        return FailSession(s, "Could not reset the native effects list.");
    auto* shared_depth = slot.depth.Effects();
    g_present_staged = {}; // smaller window: only this frame's inputs, once submitted, reach the Present
    // Per-stage GPU time: this slot's last readings are complete (both fences retired it), read them now.
    if (!s.gpu_queries && !s.companion) {
        D3D12_QUERY_HEAP_DESC qh{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kSlots * kGpuMarks, 0};
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = UINT64(kSlots) * kGpuMarks * 8;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(s.device->CreateQueryHeap(&qh, IID_PPV_ARGS(&s.gpu_queries))) ||
            FAILED(s.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s.gpu_readback))) ||
            FAILED(s.queue->GetTimestampFrequency(&s.gpu_hz))) {
            s.gpu_queries.Reset(); s.gpu_readback.Reset(); s.gpu_hz = 0;
        }
    }
    if (s.gpu_queries && s.gpu_recorded[index]) {
        s.gpu_recorded[index] = false;
        uint64_t* t = nullptr;
        const D3D12_RANGE r{size_t(index) * kGpuMarks * 8, size_t(index + 1) * kGpuMarks * 8};
        if (SUCCEEDED(s.gpu_readback->Map(0, &r, reinterpret_cast<void**>(&t))) && t) {
            const uint64_t* m = t + size_t(index) * kGpuMarks;
            const double ms = 1000.0 / double(s.gpu_hz);
            const float stage[4] = {float(double(m[kGpuMotion] - m[kGpuStart]) * ms), float(double(m[kGpuFold] - m[kGpuMotion]) * ms),
                                    float(double(m[kGpuDlss] - m[kGpuFold]) * ms), float(double(m[kGpuEnd] - m[kGpuStart]) * ms)};
            const uint64_t n = gpu_samples.fetch_add(1, std::memory_order_relaxed) + 1;
            const float k = n < 64 ? 1.f / float(n) : 1.f / 64.f;
            for (int i = 0; i < 4; ++i) {
                if (m[kGpuEnd] < m[kGpuStart]) break;
                gpu_last[i].store(stage[i], std::memory_order_relaxed);
                gpu_avg[i].store(gpu_avg[i].load(std::memory_order_relaxed) * (1.f - k) + stage[i] * k, std::memory_order_relaxed);
            }
            const D3D12_RANGE none{0, 0};
            s.gpu_readback->Unmap(0, &none);
        }
    }
    const auto gpu_mark = [&](GpuStage at) {
        if (s.gpu_queries && list) list->EndQuery(s.gpu_queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index * kGpuMarks + at);
    };
    gpu_mark(kGpuStart);
    split::Lap(split::SlotReset);
    Barrier(list, slot.color.Effects(), kCommon, kRead);
    Barrier(list, shared_depth, kCommon, kRead);
    Barrier(list, slot.output.Effects(), kCommon, kWrite);
    motion::gpu::Inputs in{};
    in.depth = shared_depth;
    motion::gpu::FitBasis fit_basis{};
    in.tier2_valid_flag = !measured; // measured: no reprojection, no matrices, no identity stand-in
    in.depth_clear = frame.reversed_depth ? 0.f : 1.f;
    const auto use_camera = [&] {
        in.tier2_valid_flag = true;
        // The same as the DX12 host (j2/live_dlaa.cpp): current clip to previous clip as ONE matrix
        // composed in double. Chained per pixel as two float matrices through large world
        // coordinates, a still camera gave about 0.1 px of false motion on every frame.
        const camera::Matrix composed = camera::ComposeReprojectionRow(cam.inv_view_proj_current_row, cam.view_proj_previous_row);
        if (motion::gpu::MakePerspectiveFitBasis(composed.data(), cam.inv_view_proj_current_row.data(),
                                                 cam.view_proj_previous_row.data(), fit_basis))
            in.fit_basis = &fit_basis;
        for (size_t i = 0; i < 16; ++i) {
            in.inv_view_proj_current.m[i] = static_cast<float>(composed[i]);
            in.view_proj_previous.m[i] = i % 5 == 0 ? 1.f : 0.f;
        }
    };
    if (!measured) use_camera();
    // The raster sample of this picture. With a camera it is the tracker's (the same value on the
    // viewport route); with none it is the provider's own fact: the sample the scene draws carried,
    // or exactly zero when none was applied.
    in.jitter_current_px[0] = measured ? (frame.raster.applied ? frame.raster.jitter_px[0] : 0.f) : static_cast<float>(cam.jitter_px_x);
    in.jitter_current_px[1] = measured ? (frame.raster.applied ? frame.raster.jitter_px[1] : 0.f) : static_cast<float>(cam.jitter_px_y);
    // Compare against delivered inputs. Discovery can temporarily stop firing on the same scene.
    // Measured motion still decides below whether the frames provide a valid motion pair.
    const bool same_scene = measured ? frame.scene_stream && frame.scene_stream == s.scene_stream : same_camera_source;
    bool reset_history = (!measured && cam.camera_cut) ||
                         !diagnostics::ContinuousScene(s.last_frame, frame.frame, same_scene, diagnostics::kSameSceneGap);
    if (!measured && cam.camera_cut) resets_cut.fetch_add(1, std::memory_order_relaxed);
    else if (reset_history && (measured ? frame.scene_changed : frame.selection_changed)) resets_changed.fetch_add(1, std::memory_order_relaxed);
    else if (reset_history) resets_gap.fetch_add(1, std::memory_order_relaxed);
    // A draw can still carry the previous setting for one frame. Reset on the first picture that
    // matches the new setting. Occasional missing samples while the setting is unchanged retain history.
    const auto jitter_history = neural_alias::JitterHistoryForFrame(s.jitter_history, jitter_requested,
                                                                   frame.raster.applied, debug_jitter);
    const bool jitter_switched = neural_alias::JitterHistoryChanged(s.jitter_history, jitter_history);
    reset_history |= jitter_switched || s.last_world_level != frame.world_level;
    // Why this frame restarts DLSS's history, for the Referee's account (core/referee_restarts.hpp, part 11).
    using RestartWhy = referee::RestartWhy;
    RestartWhy restart_why = !reset_history ? RestartWhy::Unsaid : jitter_switched ? RestartWhy::JitterChange :
                             s.last_world_level != frame.world_level ? RestartWhy::Level :
                             !measured && cam.camera_cut ? RestartWhy::SceneCut :
                             (measured ? frame.scene_changed : frame.selection_changed) ? RestartWhy::SceneChanged : RestartWhy::Gap;
    bool restart_noted = false;
    // Sampled motion (as on DX12): while a folded level is settled on screen and nothing else needs the
    // whole motion field, the per-pixel passes decide only the pixel that level keeps of each block,
    // written straight into its folded motion plane.
    na::fold::Mode sampled_mode = na::fold::Mode::Off;
    ID3D12Resource* sampled_motion = nullptr;
    // (The world-drawn-small request and the Balanced hold run on the game's thread before the recording.)
    const na::fold::Mode fold_setting = (physical || !h.effects_on) ? na::fold::Mode::Off : na::fold::ModeFrom(h.fold_mode);
    {
        const na::fold::Mode shown = s.fold.hand.shown;
        if (shown != na::fold::Mode::Off && fold_setting == shown && s.fold.hand.preparing == na::fold::Mode::Off && s.fold.Ok() &&
            !s.companion) {
            const auto blk = na::fold::BlockFor(shown);
            const auto& planes = s.fold.PlanesFor(shown);
            if (planes.motion && planes.w == na::fold::Folded(ci.width, blk.x) && planes.h == na::fold::Folded(ci.height, blk.y)) {
                sampled_mode = shown;
                sampled_motion = planes.motion.Get();
            }
        }
    }
    // Folded flow (as on DX12): with no camera in use the whole measuring stage runs on the level's own
    // folded picture. The folded size's working set is built on its own thread from the moment a level is
    // asked for; the level's first frame on screen records its folded picture beside the whole-picture pair.
    bool folded_ready = false;
    if (measured) j2::compute_flow::Keep(ci.width, ci.height); // the whole picture's working set stays while motion is measured
    // VARIANT: flow/small-picture-at-levels (settings.hpp): off by default, a level is measured on the whole picture.
    const bool small_levels = !checking_camera_cut && !frame.camera.withhold_pair &&
        h.small_levels_setting;
    if (small_levels && fold_setting != na::fold::Mode::Off && measured && s.fold.Ok()) {
        const auto ab = na::fold::BlockFor(fold_setting);
        j2::compute_flow::Prepare(s.device.Get(), s.queue.Get(), na::fold::Folded(ci.width, ab.x), na::fold::Folded(ci.height, ab.y));
    }
    // Variant flow/nvidia-on-block-shaded-levels (settings.hpp flow_nvidia_on_levels), on by default:
    // Where NVIDIA's engine can measure this picture, it measures the levels too: the whole picture, its
    // blocks averaged in the engine's encode, and only the kept pixels decided (sampled motion). Where it
    // cannot run, the AMD search measures the whole picture the same way. Nothing is measured on the folded
    // picture unless flow/small-picture-at-levels is switched on.
    const bool fsr = dlss::UsingFsr316();
    const bool levels_nvidia = !small_levels && h.levels_nvidia_setting;
    // The asked level's own NVIDIA working set is made beside the game while the picture before it is still on
    // screen.
    // DLAA's set stays, so neither switch makes or releases anything on the game's frames.
    if (fold_setting != na::fold::Mode::Off && measured && s.fold.Ok() && small_levels && !fsr && j2::flow::Enabled()) {
        const auto ab = na::fold::BlockFor(fold_setting);
        const auto ap = na::fold::Pick(fold_setting);
        j2::flow::Warm(s.device.Get(), s.queue.Get(), ci.width, ci.height, ci.format,
                       j2::flow::Fold{static_cast<uint8_t>(ab.x), static_cast<uint8_t>(ab.y), static_cast<uint8_t>(ap.x), static_cast<uint8_t>(ap.y)});
    }
    const bool nvidia_measures = levels_nvidia && measured && !fsr && j2::flow::Enabled() &&
                                 j2::flow::Warm(s.device.Get(), s.queue.Get(), ci.width, ci.height, ci.format) &&
                                 j2::flow::Usable(ci.width, ci.height, ci.format);
    if (small_levels && sampled_mode != na::fold::Mode::Off && measured && !nvidia_measures) {
        const auto& rp = s.fold.PlanesFor(sampled_mode);
        folded_ready = j2::compute_flow::Ready(rp.w, rp.h);
    }
    // Measured motion goes back to the last picture really submitted, over a gap of some pictures too, as on DX12: a game
    // that draws its scene for every second picture, or one frame whose scene was not recognised, had no pair here and
    // restarted DLSS each time. Whether both show the same scene is the generation's word (the scene's own objects).
    const uint64_t measured_from = diagnostics::ContinuousScene(s.flow_frame, frame.frame, true, diagnostics::kSameSceneGap) ? s.flow_frame : 0;
    const bool folded_flow = folded_ready && s.folded_last_mode == sampled_mode && s.folded_last_frame != 0 &&
                             s.folded_last_frame == measured_from;
    const bool folded_prime = folded_ready && !folded_flow;
    j2::compute_flow::Ticket flow_prime;
    {
        static int was_folded_flow = -1;
        if (static_cast<int>(folded_flow) != was_folded_flow) {
            was_folded_flow = folded_flow ? 1 : 0;
            na::eventlog::Emit("fold11", "motion search %s at frame %llu (level %s) why=\"%s\"", folded_flow ? "ON THE FOLDED PICTURE" : "on the whole picture",
                               static_cast<unsigned long long>(frame.frame), na::fold::Name(sampled_mode),
                               folded_flow ? "flow/small-picture-at-levels is switched on"
                               : !measured ? "the camera supplies the motion"
                               : small_levels ? "the level's small picture has no pair yet"
                               : "levels are measured at full size (flow/small-picture-at-levels is off)");
        }
    }
    j2::compute_flow::Ticket flow;
    ID3D12Resource* screen_model = nullptr; // the measured supplier's fitted screen motion (what replay learns movers against)
    // For measured motion, FSR uses the AMD search and DLSS prefers NVIDIA's flow on compatible pairs.
    // This route can run the engine between the picture's encode and the effects list.
    struct NvidiaFlow {
        j2::flow::Ticket ticket; ID3D12CommandQueue* queue = nullptr;
        ~NvidiaFlow() { if (ticket.valid) j2::flow::Abandon(queue, ticket); }
    } nvidia_flow;
    bool nvidia_measured = false; // this pair's vectors are NVIDIA's (the engine ladder judges only what it chose)
    nvidia_flow.queue = s.queue.Get();
    split::Lap(split::Decide);
    if (s.viewport_motion[index] != ViewportMotion::CameraOnly && (measured || j2::flow::Enabled())) {
        j2::compute_flow::Frame ff;
        ff.frame = frame.frame;
        // Measured: the pair is made of pictures really submitted, whether or not the frame before was
        // delivered. Camera: the last delivered frame, as before.
        ff.previous = measured ? measured_from : s.last_frame;
        // The pictures' identity is the scene's (colour and depth objects), for both suppliers, so a
        // pair is kept across a change of supplier. A camera supplier's other reasons to start a new
        // history reach the flow through ff.reset, as they always did.
        ff.generation = static_cast<uint32_t>(frame.scene_stream); ff.source_generation = frame.scene_stream;
        ff.slot = index; ff.reset = measured ? frame.scene_changed : reset_history; ff.hdr = hdr;
        ff.jitter[0] = ff.raster_jitter[0] = in.jitter_current_px[0];
        ff.jitter[1] = ff.raster_jitter[1] = in.jitter_current_px[1];
        // Measured: the sample is exactly known on every frame (zero when none was applied), so an
        // unjittered first picture pairs with the jittered one after it.
        ff.camera_lane = j2::compute_flow::CameraLane::Dx11;
        ff.coverage_trial = na::referee::CoverageMotion(0).Current();
        // VARIANT camera/kept-scoring-when-dropped: the found camera goes with the pair also when this frame is
        // measured without it, so the Referee can keep scoring it (not on a cut the camera reported).
        if (cam.valid && !cam.camera_cut && camera_setting == 1) {
            const camera::Matrix composed = camera::ComposeReprojectionRow(cam.inv_view_proj_current_row, cam.view_proj_previous_row);
            for (size_t i = 0; i < 16; ++i) ff.camera.clip_to_previous[i] = static_cast<float>(composed[i]);
            ff.camera.jitter_px[0] = static_cast<float>(cam.jitter_px_x);
            ff.camera.jitter_px[1] = static_cast<float>(cam.jitter_px_y);
            ff.camera.depth_clear = in.depth_clear;
            ff.camera.valid = true;
        }
        ff.raster_sample = true; ff.raster_confirmed = measured || frame.raster.applied;
        ff.use_screen_fit = tool != Tool::ScreenFit || checking_camera_cut;
        ff.total = measured; ff.last_reset_frame = s.last_reset_frame;
        {   // A folded frame (core/fold_shading.hpp): the picture is in blocks; strict acceptance rules (as on DX12).
            const na::fold::Mode drawn = !physical && g_fold_rate.load(std::memory_order_relaxed) && frame.frame > s.fold_rate_frame ? s.fold.hand.shown : na::fold::Mode::Off;
            if (drawn != na::fold::Mode::Off) {
                const auto fb = na::fold::BlockFor(drawn);
                ff.block_x = static_cast<uint8_t>(fb.x); ff.block_y = static_cast<uint8_t>(fb.y);
            }
            ff.verify_stillness = !fsr && !reset_history && !s.companion &&
                drawn != na::fold::Mode::Off && drawn == fold_setting;
            ff.rank_camera = frame.camera.paired_pose.has_value() && !frame.camera.held && h.referee_enabled &&
                             (ff.verify_stillness || camera::scene::LookNow(frame.frame, frame.camera.withhold_pair));
            j2::compute_flow::SetLoosen(drawn != na::fold::Mode::Off ? 0u : settings::kObjectFlowLoosen);
            if (sampled_mode != na::fold::Mode::Off && !folded_flow) {
                const auto sb = na::fold::BlockFor(sampled_mode);
                const auto sp = na::fold::Pick(sampled_mode);
                ff.sample_x = static_cast<uint8_t>(sb.x); ff.sample_y = static_cast<uint8_t>(sb.y);
                ff.sample_pick_x = static_cast<uint8_t>(sp.x); ff.sample_pick_y = static_cast<uint8_t>(sp.y);
            }
        }
        j2::compute_flow::Tier3 tier;
        if (folded_flow || folded_prime) {
            // The level's folded colour and depth now, on the warm-up's table (no level warms here).
            const auto fold_blk = na::fold::BlockFor(sampled_mode);
            const auto fold_pick = na::fold::Pick(sampled_mode);
            auto& fp = s.fold.PlanesFor(sampled_mode);
            s.fold.Dispatch(list, slot.color.Effects(), shared_depth, slot.motion.Get(), fp, fold_blk, fold_pick,
                            (index % s.fold.Ring()) * 2 + 1, true);
            D3D12_RESOURCE_BARRIER fb[4]{};
            fb[0].Type = fb[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            fb[0].UAV.pResource = fp.color.Get(); fb[1].UAV.pResource = fp.depth.Get();
            list->ResourceBarrier(2, fb);
            Barrier(list, fp.color.Get(), kWrite, kRead);
            Barrier(list, fp.depth.Get(), kWrite, kRead);
            motion::gpu::Inputs fold_in = in;
            fold_in.depth = fp.depth.Get();
            j2::compute_flow::Frame fold_frame = ff;
            fold_frame.block_x = fold_frame.block_y = 1; // one shaded value a pixel in the folded picture
            fold_frame.picture_scale_x = static_cast<uint8_t>(fold_blk.x);
            fold_frame.picture_scale_y = static_cast<uint8_t>(fold_blk.y);
            fold_frame.camera.valid = false; // the Referee scores a camera on whole pictures only
            fold_frame.sample_x = fold_frame.sample_y = 1; fold_frame.sample_pick_x = fold_frame.sample_pick_y = 0;
            fold_frame.jitter[0] = na::fold::DeclaredJitter(fold_blk.x, fold_pick.x, in.jitter_current_px[0]);
            fold_frame.jitter[1] = na::fold::DeclaredJitter(fold_blk.y, fold_pick.y, in.jitter_current_px[1]);
            fold_frame.raster_jitter[0] = fold_frame.jitter[0]; fold_frame.raster_jitter[1] = fold_frame.jitter[1];
            fold_in.jitter_current_px[0] = fold_frame.jitter[0]; fold_in.jitter_current_px[1] = fold_frame.jitter[1];
            // VARIANT: flow/nvidia-on-the-small-picture
            // NVIDIA's engine measures the level's small picture (read from the whole picture's copy: the planes
            // above are made later, on the effects list). Only while the level is drawn in these blocks; until its
            // engine has a pair at this size (the first frames after a change of mode) the AMD search measures.
            if (!fsr && j2::flow::Enabled() && ff.block_x == fold_blk.x && ff.block_y == fold_blk.y && ff.raster_confirmed) {
                const j2::flow::Fold nf{static_cast<uint8_t>(fold_blk.x), static_cast<uint8_t>(fold_blk.y),
                                        static_cast<uint8_t>(fold_pick.x), static_cast<uint8_t>(fold_pick.y)};
                if (j2::flow::Warm(s.device.Get(), s.queue.Get(), ci.width, ci.height, ci.format, nf)) {
                    j2::flow::Source fs;
                    fs.color = slot.color.Effects(); fs.subresource = 0; fs.state = static_cast<uint32_t>(kCommon); // this frame's list has not run yet
                    fs.format = ci.format; fs.width = ci.width; fs.height = ci.height;
                    fs.frame = ff.frame; fs.previous_frame = ff.previous; fs.generation = ff.generation; fs.reset = ff.reset;
                    fs.jitter_px[0] = ff.jitter[0]; fs.jitter_px[1] = ff.jitter[1]; fs.slot = index;
                    fs.fold = nf;
                    split::Lap(split::Motion);
                    nvidia_flow.ticket = j2::flow::Prepare(s.device.Get(), s.queue.Get(), fs);
                    split::Lap(split::NvidiaFlow);
                    j2::flow::GridView nv;
                    if (folded_flow && nvidia_flow.ticket.pair && j2::flow::TakeGrid(nvidia_flow.ticket, &nv, list)) {
                        nvidia_measured = true;
                        fold_frame.engine_grid = nv.grid; fold_frame.engine_block = nv.block; fold_frame.engine_scale = nv.scale;
                        folded_nvidia_frames.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
            j2::compute_flow::Tier3 fold_tier;
            auto fold_ticket = j2::compute_flow::Record(list, s.queue.Get(), fp.color.Get(), fp.depth.Get(), fold_in, fold_frame, fold_tier);
            Barrier(list, fp.color.Get(), kRead, kWrite);
            Barrier(list, fp.depth.Get(), kRead, kWrite);
            s.folded_last_frame = fold_ticket.context ? frame.frame : 0;
            s.folded_last_mode = sampled_mode;
            if (folded_flow) {
                flow = fold_ticket; tier = fold_tier;
                in.estimated_folded = true; // the arbiter reads it at the output position and scales it by the block
                folded_flow_frames.fetch_add(1, std::memory_order_relaxed);
            } else {
                flow_prime = fold_ticket; // its picture only; this frame's motion is the whole-picture pair's
            }
        }
        if (!folded_flow && ff.raster_confirmed) {
            const char* nvidia_why = fsr ? "FSR selects AMD optical flow" :
                !j2::flow::Enabled() ? "NVIDIA's flow is not switched on for this game" :
                j2::flow::Held() ? "the Referee chose AMD's search for this game (flow_ladder)" :
                nvidia_flow.ticket.valid ? "NVIDIA's engine is measuring the level's small picture" :
                (!levels_nvidia && (ff.block_x != 1 || ff.block_y != 1)) ? "the picture is shaded in blocks and flow/nvidia-on-block-shaded-levels is off: the AMD search measures the level" :
                !j2::flow::Warm(s.device.Get(), s.queue.Get(), ci.width, ci.height, ci.format) ? "NVIDIA's engine is being prepared beside the game for this picture size" : "";
            if (!nvidia_why[0]) {
                j2::flow::Source fs;
                fs.color = slot.color.Effects(); fs.subresource = 0; fs.state = static_cast<uint32_t>(kCommon); // this frame's list has not run yet
                fs.format = ci.format; fs.width = ci.width; fs.height = ci.height;
                fs.frame = ff.frame; fs.previous_frame = ff.previous; fs.generation = ff.generation; fs.reset = ff.reset;
                fs.jitter_px[0] = ff.jitter[0]; fs.jitter_px[1] = ff.jitter[1]; fs.slot = index;
                fs.block_x = ff.block_x; fs.block_y = ff.block_y; // a folded level: the engine's picture is averaged over one block
                // Timed with the fine counter: the coarse tick steps by 15.6 ms, so a call that crossed one step read as a
                // 15 or 16 ms stall and this line was written for calls that took microseconds.
                LARGE_INTEGER began{}, ended{}, per_second{};
                QueryPerformanceCounter(&began);
                split::Lap(split::Motion);
                nvidia_flow.ticket = j2::flow::Prepare(s.device.Get(), s.queue.Get(), fs);
                split::Lap(split::NvidiaFlow);
                QueryPerformanceCounter(&ended); QueryPerformanceFrequency(&per_second);
                if (const ULONGLONG took = per_second.QuadPart > 0 ? static_cast<ULONGLONG>((ended.QuadPart - began.QuadPart) * 1000 / per_second.QuadPart) : 0; took >= 5)
                    na::eventlog::Emit("first_setup", "NVIDIA optical flow set-up took %llu ms on the game's thread at frame %llu",
                                       static_cast<unsigned long long>(took), static_cast<unsigned long long>(frame.frame));
                j2::flow::GridView nv;
                if (nvidia_flow.ticket.pair && j2::flow::TakeGrid(nvidia_flow.ticket, &nv, list)) { nvidia_measured = true; ff.engine_grid = nv.grid; ff.engine_block = nv.block; ff.engine_scale = nv.scale; }
                else nvidia_why = !nvidia_flow.ticket.valid ? "NVIDIA's engine is not available or was switched off after a failure" : "NVIDIA's engine has no pair for this picture yet";
            }
            static const char* last_why = nullptr;
            static uint64_t last_change = 0;
            // The line names the shading blocks, so a change of level writes it again: it used to stay at the blocks of
            // the moment the engine was chosen ("blocks of 1x1" through a whole run at Performance, 2026-12-23).
            static uint32_t last_blocks = 0;
            const uint32_t blocks = (static_cast<uint32_t>(ff.block_x) << 16) | static_cast<uint32_t>(ff.block_y);
            if ((nvidia_why != last_why || (!nvidia_why[0] && blocks != last_blocks)) &&
                (!last_why || frame.frame >= last_change + 120)) { // the log says which engine measures, once per change
                last_why = nvidia_why; last_change = frame.frame; last_blocks = blocks;
                if (!nvidia_why[0]) na::eventlog::Emit("flow_engine", "api=dx11 NVIDIA optical flow supplies the vectors (picture shaded in blocks of %ux%u)",
                                                       static_cast<unsigned>(ff.block_x), static_cast<unsigned>(ff.block_y));
                else if (fsr) na::eventlog::Emit("flow_engine", "api=dx11 FSR selects AMD optical flow for measured motion");
                else na::eventlog::Emit("flow_engine", "api=dx11 AMD optical flow supplies the vectors, because %s (%s)",
                                        nvidia_why, j2::flow::GetStats().reason);
            }
        }
        na::flow_pairs::Frame("dx11");
        na::flow_ladder::Frame(false, nvidia_measured);
        if (!folded_flow) flow = j2::compute_flow::Record(list, s.queue.Get(), slot.color.Effects(), shared_depth, in, ff, tier);
        in.still_regions = tier.still_regions;
        in.measured_decisions = tier.measured_decisions;
        screen_model = folded_flow ? nullptr : tier.screen_model; // a folded model is in folded pixels: nothing learned
        if (s.viewport_motion[index] == ViewportMotion::PreferMeasured && (!flow.context || !flow.pair || !tier.total)) {
            // Keep the camera on the pair's first picture or if the image
            // pass could not run. A successful capture still primes history.
            reset_history |= cam.camera_cut || !same_camera_source;
            use_camera();
        }
        if (!in.tier2_valid_flag) {
            if (!flow.context || (flow.pair && !tier.total)) {
                // No measurement can be made at all (its programs or working memory are missing, or
                // the pair's own pass failed). Without motion DLAA would restart on every frame, so
                // the frame is left as the game drew it, and the flow's own reason says why.
                list->Close();
                measured_unavailable.fetch_add(1, std::memory_order_relaxed);
                static char why[224];
                std::snprintf(why, sizeof why, "No camera in use, and motion could not be measured: %s", j2::compute_flow::GetStats().reason);
                return Skip(why);
            }
            if (flow.pair) {
                // TOTAL motion, labelled as estimated (never as the game's own), in the slot that stands
                // behind tier 1 (motion_arbiter.hpp EstimatedInput): the same slot the DX12 host uses, so
                // a tier-1 supplier added here later covers its own pixels and cannot erase the rest.
                if (tier.screen_model || (tool == Tool::ScreenFit && tier.total_valid)) recorded(Tool::ScreenFit);
                in.estimated_valid_flag = true;
                in.estimated_motion = tier.total; in.estimated_valid = tier.total_valid;
                if (flow.cut_reset && !reset_history) {
                    // A scene cut measured on an earlier pair, learned without waiting on the GPU:
                    // this frame carries the reset. Until then those frames showed their own picture.
                    reset_history = true;
                    restart_why = RestartWhy::SceneCut;
                    resets_measured_cut.fetch_add(1, std::memory_order_relaxed);
                    char numbers[256] = "";
                    j2::compute_flow::FormatCutNumbers(numbers, sizeof numbers);
                    na::eventlog::Emit("camera_cut", "api=dx11 frame=%llu verdict=reset_confirmed_by_pictures camera_cut_frame=%d %s",
                                       static_cast<unsigned long long>(frame.frame), camera_cut_unconfirmed ? 1 : 0, numbers);
                }
            } else {
                // The first picture of a pair: nothing to measure against yet. DLSS starts a new
                // history on it (a reset needs no motion), and the next frame is measured against it.
                last_no_pair.store(flow.no_pair, std::memory_order_relaxed);
                if (!reset_history) {
                    resets_no_pair.fetch_add(1, std::memory_order_relaxed);
                    restart_why = RestartWhy::NoPair;
                }
                reset_history = true;
            }
        } else {
            if (tier.residual) {
                in.tier3_valid_flag = true;
                in.image_verified_residuals = true;
                in.tier3_residual = tier.residual; in.tier3_valid = tier.valid; in.tier3_mask = tier.mask;
                in.pair_observations = tier.pair_observations;
            }
            in.fix = tier.fix;
        }
    }
    // Tier 1: the game's own motion picture, used once it predicts the picture (cloth, characters and leaves move by
    // themselves: the camera says "still" there, and NVIDIA's flow loses fine weave), as on the DX12 route.
    bool game_motion_fed = false;
    if (h.game_motion) {
        // Its values go back to the picture right before this one.
        const uint64_t history = measured ? measured_from : s.last_frame;
        const bool next = history && history + 1 == frame.frame;
        const j2::game_motion::Candidate of_game{slot.game_motion.Effects(), kCommon,
                                                 (uint64_t(frame.game_motion.view_format) << 48) | (uint64_t(ci.width) << 24) | ci.height | (uint64_t(1) << 63) |
                                                     (uint64_t(frame.game_motion_seat & 3) << 61)};
        const auto permit = na::referee_ledger::Permission(na::referee::Control::GameMotion, 0);
        const auto shaded = !physical && g_fold_rate.load(std::memory_order_relaxed) && frame.frame > s.fold_rate_frame && s.fold.hand.shown != na::fold::Mode::Off
                                ? na::fold::BlockFor(s.fold.hand.shown) : na::fold::Block{1, 1};
        const auto gm = s.game_motion.Record(list, index, &of_game, 1, slot.color.Effects(), ci.width, ci.height,
                                             reset_history || !next || s.game_motion_frame + 1 != frame.frame, frame.frame, s.game_motion_used, permit, in.jitter_current_px, shaded.x, shaded.y);
        if (gm.motion && next) {
            in.tier1_motion = gm.motion;
            in.tier1_valid = gm.valid;
            in.tier1_valid_flag = true;
            in.tier1_source = motion::Tier1Source::Engine;
            game_motion_fed = true;
        }
        const auto gs = s.game_motion.GetStats();
        const int used = gm.recipe;
        if (gs.pauses != s.game_motion_pauses) {
            s.game_motion_pauses = gs.pauses;
            if (used < 0) native11::GameMotionTurn(); // it never predicted the picture: another one the pass reads may
        }
        if (used != s.game_motion_used || (!s.game_motion_logged && gs.measured >= 64)) {
            char text[512];
            s.game_motion.Describe(text, sizeof text);
            na::eventlog::Emit("game_motion", "api=dx11 frame=%llu %s format=%u %s", static_cast<unsigned long long>(frame.frame),
                               used != s.game_motion_used ? (used >= 0 ? "use" : "none") : "first", frame.game_motion.view_format, text);
            if (used >= 0 && used != s.game_motion_used)
                na::referee_ledger::Judge(na::referee::Control::GameMotion, false, uint64_t(s.game_motion_used + 1), true, false);
            na::referee_ledger::Judge(na::referee::Control::GameMotion, false, uint64_t(used + 1), false, false);
            if (used != s.game_motion_used) na::sharpness::Doubt(); // DLAA's picture gets sharper or softer with it
            s.game_motion_used = used;
            NoteSlotMemory(s);
            if (gs.measured >= 64) s.game_motion_logged = true;
        }
    }
    // Tier 1 from the game's own draws replayed with stream output (native11/draw_replay.hpp), as
    // the DX12 host does: exact per-object motion where a replayed draw is the visible surface. The
    // camera or the measured motion keeps every other pixel (the arbiter's tiers behind it).
    // Matrix jitter would sit inside the clip positions: replay is used with viewport jitter only.
    // (The replay buffer was chosen, and the game's context packed the positions, on the game's thread.)
    int replay_cur = h.replay_cur, replay_prev_used = -1;
    bool replay_motion_selected = false;
    std::vector<observe::ReplayRecord> replay_draws;
    if (replay_cur >= 0) {
        auto* buffer = s.replay_buffers[replay_cur].buffer.Get();
        auto* packed = slot.positions.Effects();
        const UINT rows = native11::draw_replay::PackRows(sealed.verts);
        Barrier(list, packed, kCommon, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Barrier(list, buffer, kCommon, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION to{}, from{};
        to.pResource = buffer;
        to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        to.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, native11::draw_replay::kPackWidth, rows, 1,
                                        native11::draw_replay::kPackWidth * 4u};
        from.pResource = packed;
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        const D3D12_BOX box{0, 0, 0, native11::draw_replay::kPackWidth, rows, 1};
        list->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
        Barrier(list, packed, D3D12_RESOURCE_STATE_COPY_SOURCE, kCommon);
        Barrier(list, buffer, D3D12_RESOURCE_STATE_COPY_DEST, kCommon);
        observe::ReplayFrame rf;
        rf.cur = buffer;
        replay_draws.reserve(sealed.draws.size());
        for (const auto& replayed : sealed.draws) {
            observe::ReplayRecord r{};
            r.sig = replayed.sig; r.vb = replayed.vb; r.shape = replayed.shape; r.first = replayed.first; r.verts = replayed.verts;
            r.width = replayed.width; r.height = replayed.height;
            std::copy(replayed.scissor, replayed.scissor + 4, r.scissor);
            r.near_z = replayed.near_z; r.far_z = replayed.far_z;
            r.pieces = replayed.pieces;
            replay_draws.push_back(r);
        }
        rf.cur_draws = replay_draws;
        // The positions of the same earlier picture every other motion of this frame goes back to.
        if (s.replay_prev >= 0 && s.replay_prev_frame && s.replay_prev_frame == (measured ? measured_from : s.last_frame)) {
            replay_prev_used = s.replay_prev;
            rf.prev = s.replay_buffers[s.replay_prev].buffer.Get();
            rf.prev_draws = s.replay_prev_draws;
            rf.kept = sealed.kept;
            rf.prev_kept = s.replay_prev_kept;
            rf.prev_border = s.replay_prev_border;
            std::memcpy(rf.prev_held, s.replay_prev_held, sizeof rf.prev_held);
        }
        // What the pass compares each draw with, to learn which move by themselves: the camera this
        // frame used, or with no camera the screen motion fitted for this pair (as the DX12 host).
        j2::replay_motion::Reference learn{};
        learn.depth_far = in.depth_clear;
        if (!measured && in.tier2_valid_flag) {
            learn.mode = 1;
            std::memcpy(learn.matrix, in.inv_view_proj_current.m, sizeof learn.matrix);
            learn.fix = in.fix;
        } else if (measured && screen_model) {
            learn.mode = 2;
            learn.model = screen_model;
        }
        const bool viewport_sample = frame.raster.applied && frame.raster.viewport;
        const float* const viewport_jitter = frame.raster.viewport_px;
        std::memcpy(rf.cur_held, frame.raster.held_px, sizeof rf.cur_held);
        const auto rm = s.replay.Record(list, s.queue.Get(), shared_depth, ci.width, ci.height, frame.reversed_depth, reset_history || game_motion_fed,
                                        viewport_jitter, &learn, rf, viewport_sample ? frame.raster.border : 0.f);
        if (rm.motion && !game_motion_fed) {
            in.tier1_motion = rm.motion;
            in.tier1_valid = rm.valid;
            in.tier1_valid_flag = true;
            in.tier1_source = motion::Tier1Source::Engine;
            s.replay_fed_frame = frame.frame;
            replay_motion_selected = true;
        }
    }
    if (replay_setting) {
        // WHY log, as the DX12 host's draw_replay lines: what was replayed, what stopped the rest,
        // what the pass matched and drew, and what the movers rule spends the budget on.
        const auto p = s.replay.GetStats();
        static uint64_t next_log = 0, logs = 0;
        if (frame.frame >= next_log) {
            next_log = frame.frame + (logs ? 600 : 120);
            ++logs;
            const auto q = native11::draw_replay::GetStats();
            na::eventlog::Emit("draw_replay11", "route=native_dx11 on=%d noted=%llu built=%llu build_failed=%llu replayed=%llu verts=%llu "
                "twin_queued=%llu building=%llu twin_failed=%llu no_shader=%llu overflow=%llu sealed=%llu packed=%llu pack_failed=%llu gates{%s} | "
                "frames=%llu fed=%llu draws=%llu prev_draws=%llu exact=%llu by_shape=%llu unmatched=%llu raster_verts=%llu gpu_read=%llu gpu_nonzero=%llu "
                "gpu_samples=%llu gpu_last=%u last_draws=%u last_pairs=%u fed_now=%d",
                q.on ? 1 : 0, (unsigned long long)q.noted, (unsigned long long)q.built, (unsigned long long)q.build_failed,
                (unsigned long long)q.replayed, (unsigned long long)q.vertices, (unsigned long long)q.twin_queued,
                (unsigned long long)q.twin_building, (unsigned long long)q.twin_failed, (unsigned long long)q.no_shader,
                (unsigned long long)q.overflow, (unsigned long long)q.sealed, (unsigned long long)q.packed, (unsigned long long)q.pack_failed, q.gates,
                (unsigned long long)p.frames, (unsigned long long)p.fed, (unsigned long long)p.draws, (unsigned long long)p.prev_draws,
                (unsigned long long)p.matched_exact, (unsigned long long)p.matched_shape, (unsigned long long)p.unmatched, (unsigned long long)p.verts,
                (unsigned long long)p.gpu_read, (unsigned long long)p.gpu_nonzero, (unsigned long long)p.gpu_samples, p.gpu_last,
                p.last_draws, p.last_pairs, s.replay_fed_frame == frame.frame ? 1 : 0);
            s.replay.SayUnmatched("dx11");
            na::eventlog::Emit("draw_replay11_budget", "variant=replay/movers-first budget=%llu threshold=%u of 65536 not_sampled=%llu "
                "draw_too_large=%llu frame_full=%llu copies=%llu movers_on=%d movers=%llu suspects=%llu promoted=%llu let_go=%llu mover_draws=%llu "
                "mover_verts=%llu movers_left_out=%llu rotating_share_verts=%llu reports=%llu compared_with{camera=%llu screen_fit=%llu nothing=%llu} "
                "samples{seen=%llu apart=%llu}",
                (unsigned long long)q.budget, q.budget_threshold, (unsigned long long)q.not_sampled, (unsigned long long)q.draw_too_large,
                (unsigned long long)q.frame_full, (unsigned long long)q.copies, q.movers_on ? 1 : 0, (unsigned long long)q.movers, (unsigned long long)q.suspects,
                (unsigned long long)q.promoted, (unsigned long long)q.let_go, (unsigned long long)q.mover_draws, (unsigned long long)q.mover_verts,
                (unsigned long long)q.movers_left_out, (unsigned long long)q.probe_verts, (unsigned long long)q.reports,
                (unsigned long long)p.learn_camera, (unsigned long long)p.learn_screen, (unsigned long long)p.learn_none,
                (unsigned long long)p.learn_visible, (unsigned long long)p.learn_apart);
        }
    }
    motion::gpu::Outputs motion_out{slot.motion.Get(), slot.provenance.Get(), nullptr, ci.width, ci.height};
    if (sampled_mode != na::fold::Mode::Off) { // straight into the level's folded plane (UNORDERED_ACCESS at rest)
        sampled_frames.fetch_add(1, std::memory_order_relaxed);
        const auto sb = na::fold::BlockFor(sampled_mode);
        const auto sp = na::fold::Pick(sampled_mode);
        const auto& planes = s.fold.PlanesFor(sampled_mode);
        motion_out.xy = sampled_motion;
        motion_out.width = planes.w; motion_out.height = planes.h; // the provenance's top left holds the kept pixels' tags
        motion_out.block_x = sb.x; motion_out.block_y = sb.y; motion_out.pick_x = sp.x; motion_out.pick_y = sp.y;
        motion_out.source_width = ci.width; motion_out.source_height = ci.height;
    }
    motion::gpu::RecordedSuppliers suppliers;
    in.prefer_camera_without_residual = tool == Tool::CameraResidual;
    if (!s.arbiter.Dispatch(list, in, motion_out, index, &suppliers)) {
        list->Close();
        return Skip(in.tier2_valid_flag ? "Camera motion could not be recorded." : "Measured motion could not be recorded.");
    }
    if (suppliers.camera_with_residual_available) recorded(Tool::CameraResidual);
    if (!suppliers.estimated) {
        recorded_tools &= uint8_t(~referee::Bit(Tool::ScreenFit));
        applied_tool &= uint8_t(~referee::Bit(Tool::ScreenFit));
    }
    Barrier(list, slot.motion.Get(), kWrite, kRead);
    gpu_mark(kGpuMotion);
    split::Lap(split::Motion);
    dlss::EvalDesc eval{};
    eval.color = slot.color.Effects();
    eval.depth = shared_depth;
    eval.motion = slot.motion.Get();
    eval.output = slot.output.Effects();
    eval.render_w = ci.width; eval.out_w = out_w;
    eval.render_h = ci.height; eval.out_h = out_h;
    eval.quality = base_quality;
    eval.hdr = eval.auto_exposure = hdr;
    eval.depth_inverted = frame.reversed_depth;
    g_last_inverted.store(frame.reversed_depth, std::memory_order_relaxed);
    if (fsr && cam.valid) fsr316::SetPerspective(eval, cam.view_proj_current_row);
    j2::sharpen::NoteScene(cf);
    const auto declared = debug_jitter.Declared(in.jitter_current_px[0], in.jitter_current_px[1]);
    eval.jitter_x = declared.x;
    eval.jitter_y = declared.y;
    if (h.deferred && frame.taa_way == 1) {
        // Smaller window with the game's own TAA running: DLSS gets the finished picture at Present, and in that one
        // the game's TAA has resolved the game's own shift already.
        eval.jitter_x -= frame.raster.game_px[0];
        eval.jitter_y -= frame.raster.game_px[1];
    }
    eval.reset = reset_history;
    eval.preset = j2::PresetFor(preset, eval.quality);
    eval.view_id = physical ? kNativeView + 0x100 + frame.world_level : kNativeView;
    eval.ordered_feature_group = kNativeView; // the folded levels' features are created in the safe order (dlss_backend)
    // DLSS Quality / Performance (the fold, fold/fold_pass.hpp, the same as on the DX12 route). The level
    // on screen keeps running while everything a newly asked level needs is made beside it, off the frame;
    // the screen changes once it all exists (Handover). A level that cannot save the game's shading is
    // refused when it is chosen, and the level on screen stays.
    ID3D12Resource* const full_color = eval.color; // full size: what a measured cut shows (RecordCutShow)
    na::fold::Mode fold_shown = na::fold::Mode::Off;
    // CPU time of this frame's level work (ms), logged on the frames of a waiting period and a switch.
    const auto now_ms = [] { LARGE_INTEGER t, f; QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f); return double(t.QuadPart) * 1000.0 / double(f.QuadPart); };
    double fold_cpu_prepare = 0, fold_cpu_show = 0;
    bool fold_log_frame = false;
    if (physical) {
        const auto previous = s.fold.hand.shown;
        if (s.fold.hand.Begin(na::fold::Mode::Off, false, true).switched) {
            s.fold_release_view_after = kFoldView + static_cast<uint64_t>(previous);
            if (!eval.reset) restart_why = RestartWhy::Level;
            eval.reset = true;
        }
        s.fold_next = na::fold::Mode::Off;
        fold_rate(s, s.fold_next, frame.frame);
        g_fold_status.asked.store(0, std::memory_order_relaxed);
        g_fold_status.shown.store(0, std::memory_order_relaxed);
        g_fold_status.warming.store(0, std::memory_order_relaxed);
        g_fold_status.w.store(eval.render_w, std::memory_order_relaxed);
        g_fold_status.h.store(eval.render_h, std::memory_order_relaxed);
    } else {
        using na::fold::Mode;
        const bool paused = !h.effects_on;
        const Mode asked = paused ? Mode::Off : na::fold::ModeFrom(h.fold_mode);
        const char* why = nullptr;
        const char* coarse_why = nullptr;
        const double t_prepare = now_ms();
        s.fold.Tag("dx11"); // its items' names in the video memory log
        if (asked != Mode::Off || s.fold.hand.shown != Mode::Off) {
            const DXGI_FORMAT in_format = eval.color->GetDesc().Format;
            if (s.companion) why = "DLSS runs in the separate 64-bit helper program for this game, where the folded picture cannot be handed over yet";
            else if (!native11::CoarseShadingAvailable(&coarse_why)) why = na::fold::kNoCoarseShading;
            else if (!s.fold.Init(s.device.Get(), kSlots)) why = "the fold pass could not be prepared on this graphics card";
            else for (const Mode m : {asked, s.fold.hand.shown})
                if (m != Mode::Off && !why && !s.fold.Targets(m, ci.width, ci.height, in_format, out_w, out_h, slot.output.Effects()->GetDesc().Format))
                    why = "the folded working textures could not be made for this colour format";
        }
        g_fold_status.Why("fold11", why);
        if (why) ++s.fold_unable;
        // One DLSS feature at a time (coordinator 2026-11-27), as on the DX12 route: the level asked for is
        // ready once its planes (above), its measured-motion working set and its DLSS feature exist. The
        // feature is started right after an Evaluate (below) on a thread of its own; the next frame shows
        // the level, waiting here only for whatever of NVIDIA's work is left.
        bool ready = false;
        s.fold_prepare_wait_ms = 0;
        const Mode shown_before = s.fold.hand.shown;
        const Mode target = why ? Mode::Off : (asked != Mode::Off && asked == s.fold.hand.refused ? shown_before : asked);
        if (target != shown_before) {
            bool others = true;
            // A level is measured on the whole picture unless flow/small-picture-at-levels is on: only then does
            // anything use a working set of the level's own size.
            if (measured && !s.companion && (target == Mode::Off || h.small_levels_setting)) {
                const auto blk = na::fold::BlockFor(target);
                const unsigned mw = target == Mode::Off ? ci.width : na::fold::Folded(ci.width, blk.x);
                const unsigned mh = target == Mode::Off ? ci.height : na::fold::Folded(ci.height, blk.y);
                j2::compute_flow::Prepare(s.device.Get(), s.queue.Get(), mw, mh);
                // Waits only while that size is being built: a size the flow cannot work at (too small) leaves the
                // level on the whole picture's motion, as before.
                // ...and for at most kFlowWaitMs: the level never waits on a working set that does not come.
                static ULONGLONG waiting_since = 0;
                others = j2::compute_flow::Ready(mw, mh) || !j2::compute_flow::Building(mw, mh);
                if (others) waiting_since = 0;
                else if (!waiting_since) waiting_since = GetTickCount64();
                else if (GetTickCount64() - waiting_since > 1500) others = true;
                static bool was_waiting = false;
                if (!others != was_waiting) {
                    was_waiting = !others;
                    na::eventlog::Emit("fold11", "preparing %s: measured motion at %ux%u %s", na::fold::Name(target), mw, mh,
                                       others ? "ready (or not possible at this size: the whole picture's motion is used)" : "being built");
                }
            }
            if (others) {
                dlss::EvalDesc want{};
                if (target == Mode::Off) want = eval;
                else na::fold::Pass::Describe(eval, target, kFoldView, preset, &want);
                auto st = dlss::PreparedState(want);
                if (st == dlss::Prepared::Making) st = dlss::WaitPrepared(want, &s.fold_prepare_wait_ms);
                {   // WHY log: how the mode being prepared stands (on each change).
                    static int last = -1;
                    const int now = int(target) * 16 + int(st) * 2 + (others ? 1 : 0);
                    if (now != last) {
                        last = now;
                        na::eventlog::Emit("fold11", "preparing %s: feature %s, render %ux%u -> %ux%u view=0x%llx",
                                           na::fold::Name(target), st == dlss::Prepared::Ready ? "ready" : st == dlss::Prepared::Making ? "being made"
                                           : st == dlss::Prepared::Failed ? "refused" : "not started", want.render_w, want.render_h, want.out_w, want.out_h,
                                           static_cast<unsigned long long>(want.view_id));
                    }
                }
                if (st == dlss::Prepared::Ready) ready = true;
                else if (st == dlss::Prepared::Failed) {
                    s.fold.hand.Refuse(target);
                    g_fold_status.Why("fold11", "NVIDIA did not make the DLSS feature for this level");
                    na::eventlog::Emit("fold11", "REFUSED %s: NVIDIA did not make its DLSS feature (%ux%u -> %ux%u). The screen stays on %s.",
                                       na::fold::Name(target), want.render_w, want.render_h, want.out_w, want.out_h, na::fold::Name(shown_before));
                } else if (st == dlss::Prepared::None) {
                    s.fold_prepare_desc = want; // started right after this frame's Evaluate
                    s.fold_prepare_after = true;
                }
            }
        }
        fold_cpu_prepare = now_ms() - t_prepare;
        const auto step = s.fold.hand.Begin(asked, !why, ready);
        if (step.switched) s.fold_release_view_after = shown_before == Mode::Off ? kNativeView : kFoldView + static_cast<uint64_t>(shown_before);
        for (const Mode m : {Mode::Quality, Mode::Performance})
            if (m != step.show && m != asked) s.fold.Release(m);
        s.fold.Collect();
        fold_log_frame = step.prepare != Mode::Off || step.switched;
        const bool coarse = g_fold_rate.load(std::memory_order_relaxed) != 0 && frame.frame > s.fold_rate_frame;
        if (step.show_reset) {
            if (!eval.reset) restart_why = RestartWhy::Level;
            eval.reset = true;
        }
        // Sampled motion holds only the kept pixels of the level decided before this point. Should the screen
        // not show that level after all, this frame has no usable motion: DLSS restarts its history on it.
        const bool sampled_ok = sampled_mode != Mode::Off && step.show == sampled_mode && s.fold.PlanesFor(sampled_mode).motion.Get() == sampled_motion;
        if (sampled_mode != Mode::Off && !sampled_ok) {
            if (!eval.reset) restart_why = RestartWhy::Motion;
            eval.reset = true;
            na::eventlog::Emit("fold11", "sampled motion for %s not usable at frame %llu (screen shows %s): DLSS history restarted on this frame",
                               na::fold::Name(sampled_mode), static_cast<unsigned long long>(frame.frame), na::fold::Name(step.show));
        }
        if (step.show != Mode::Off) {
            dlss::EvalDesc fe{};
            s.fold.Record(list, eval, step.show, index, false, &fe, kFoldView, preset, sampled_ok);
            eval = fe;
            fold_shown = step.show;
            ++(coarse ? s.fold_coarse_frames : s.fold_fine_frames);
        }
        ++s.fold_shown_frames[static_cast<uint32_t>(step.show)];
        // The level the next frame's scene is drawn for: shading rate, sample spacing and texture detail.
        s.fold_next = asked != Mode::Off ? s.fold.hand.shown : Mode::Off;
        fold_rate(s, s.fold_next, frame.frame);
        const auto cs = native11::GetCoarseShadingStats();
        if (step.switched)
            na::eventlog::Emit("fold11", "SWITCHED to %s at frame %llu: DLSS input %ux%u -> output %ux%u, history %s. asked=%s switches=%llu refusals=%llu",
                               na::fold::Name(step.show), static_cast<unsigned long long>(frame.frame), eval.render_w, eval.render_h, eval.out_w, eval.out_h,
                               step.show_reset ? "restarted" : "already warm", na::fold::Name(asked),
                               static_cast<unsigned long long>(s.fold.hand.switches), static_cast<unsigned long long>(s.fold.hand.refusals));
        if ((asked != Mode::Off || step.show != Mode::Off) && frame.frame % 600 == 0)
            na::eventlog::Emit("fold11", "asked=%s shown=%s warming=%s good=%u | frames dlaa=%llu quality=%llu performance=%llu warm=%llu warm_failed=%llu drawn_in_blocks=%llu drawn_per_pixel=%llu unable=%llu | "
                               "coarse rate=%u draws=%llu sets=%llu restores=%llu before_lists=%llu failures=%llu frames=%llu | declared=%.4f,%.4f input=%ux%u",
                               na::fold::Name(asked), na::fold::Name(step.show), na::fold::Name(s.fold.hand.preparing), s.fold.hand.waited,
                               static_cast<unsigned long long>(s.fold_shown_frames[0]), static_cast<unsigned long long>(s.fold_shown_frames[1]),
                               static_cast<unsigned long long>(s.fold_shown_frames[2]), static_cast<unsigned long long>(s.fold_warm_frames),
                               static_cast<unsigned long long>(s.fold_warm_failed), static_cast<unsigned long long>(s.fold_coarse_frames),
                               static_cast<unsigned long long>(s.fold_fine_frames), static_cast<unsigned long long>(s.fold_unable),
                               cs.rate, static_cast<unsigned long long>(cs.draws), static_cast<unsigned long long>(cs.sets),
                               static_cast<unsigned long long>(cs.restores), static_cast<unsigned long long>(cs.before_lists),
                               static_cast<unsigned long long>(cs.failures), static_cast<unsigned long long>(cs.frames),
                               eval.jitter_x, eval.jitter_y, eval.render_w, eval.render_h);
        g_fold_status.asked.store(static_cast<uint32_t>(asked), std::memory_order_relaxed);
        g_fold_status.shown.store(static_cast<uint32_t>(step.show), std::memory_order_relaxed);
        g_fold_status.warming.store(static_cast<uint32_t>(s.fold.hand.preparing), std::memory_order_relaxed);
        g_fold_status.good.store(s.fold.hand.waited, std::memory_order_relaxed);
        g_fold_status.refused.store(static_cast<uint32_t>(s.fold.hand.refused), std::memory_order_relaxed);
        g_fold_status.shading.store(coarse_why && *coarse_why ? 0u : 1u, std::memory_order_relaxed);
        g_fold_status.w.store(eval.render_w, std::memory_order_relaxed);
        g_fold_status.h.store(eval.render_h, std::memory_order_relaxed);
    }
    split::Level(physical ? 8u + frame.world_level : static_cast<uint32_t>(fold_shown),
                 physical ? (frame.world_level == 1 ? "Quality(small world)" : frame.world_level == 2 ? "Performance(small world)" : "Balanced(small world)")
                 : fold_shown == na::fold::Mode::Off ? "DLAA" : na::fold::Name(fold_shown));
    split::Lap(split::Fold);
    if (!s.companion) na::memory_watch::Tick(s.device.Get()); // the card's memory budget, once a second (diag/memory_watch.hpp)
    gpu_mark(kGpuFold);
    // Companion route: this recording ends here with every shared image handed back in the common
    // state, DLSS runs in the companion at submission, and the rest of the frame is recorded into
    // a second list as if DLSS had run. Whether it really did is known at submission (below).
    ID3D12GraphicsCommandList* before_dlss = nullptr;
    // Decided before the upscaler: the sharpener that follows keeps the game's alpha when it can (sharpen::CanKeepAlpha), else
    // the upscaler's own small pass puts it back (EvalDesc::keep_scene_alpha). At full size and on the Fold the sharpened
    // picture is written over the game's own full-size colour, which still holds that alpha.
    const uint32_t sharpen_slider = (std::min)(h.sharpness_slider, 100u);
    const uint32_t sharpen_strength = h.deferred ? 0u : h.sharp.total;
    const bool sharpen_keeps_alpha = fsr && !s.companion && !h.own_sharp && sharpen_strength &&
        j2::sharpen::CanKeepAlpha(s.device.Get(), s.sharpening, kSlots, slot.color.Effects(), out_w, out_h, cf);
    if (sharpen_keeps_alpha) eval.keep_scene_alpha = false;
    bool evaluated = false, loading = false; // loading: left as the game drew it, DLSS's feature is being made beside the game
    if (s.companion) {
        if (eval.color != slot.color.Effects()) {
            // Motion and flow above have already read the game's own picture from the shared colour,
            // and sharpening later uses it only as its target, so nothing else needs the original.
            constexpr auto kCopyFrom = D3D12_RESOURCE_STATE_COPY_SOURCE, kCopyTo = D3D12_RESOURCE_STATE_COPY_DEST;
            Barrier(list, eval.color, kRead, kCopyFrom);
            Barrier(list, slot.color.Effects(), kRead, kCopyTo);
            D3D12_TEXTURE_COPY_LOCATION to{}, from{};
            to.pResource = slot.color.Effects();
            to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            from.pResource = eval.color;
            from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            const D3D12_BOX all{0, 0, 0, ci.width, ci.height, 1};
            list->CopyTextureRegion(&to, 0, 0, 0, &from, &all);
            Barrier(list, eval.color, kCopyFrom, kRead);
            Barrier(list, slot.color.Effects(), kCopyTo, kRead);
            eval.color = slot.color.Effects();
            companion_shaded.fetch_add(1, std::memory_order_relaxed);
        }
        Barrier(list, slot.color.Effects(), kRead, kCommon);
        Barrier(list, shared_depth, kRead, kCommon);
        Barrier(list, slot.motion.Get(), kRead, kCommon);
        Barrier(list, slot.output.Effects(), kWrite, kCommon);
        if (FAILED(list->Close())) return FailSession(s, "Native effects command list could not close.");
        before_dlss = list;
        list = slot.after.Get();
        if (FAILED(list->Reset(slot.allocator.Get(), nullptr))) return FailSession(s, "Could not reset the native effects list.");
        Barrier(list, slot.color.Effects(), kCommon, kRead);
        Barrier(list, shared_depth, kCommon, kRead);
        Barrier(list, slot.motion.Get(), kCommon, kRead);
        Barrier(list, slot.output.Effects(), kCommon, kWrite);
        evaluated = true;
    } else if (h.deferred) {
        // Smaller window: DLSS runs once, at Present, on the finished picture (PresentUpscale). This frame keeps the
        // game's own picture; what DLSS needs from it is kept for that Present.
        evaluated = StageDeferred(s, slot, list, eval, frame.frame, h.deferred, preset, restart_why);
    } else {
        const double t_show = now_ms();
        {   // VARIANT: dlss/levels-warmed-at-start: the levels' features as they will be asked for, made and released
            // in the background before DLAA's first one (once per picture size).
            static uint32_t warmed_w = 0, warmed_h = 0;
            if (eval.render_w == eval.out_w && eval.render_h == eval.out_h && (warmed_w != eval.out_w || warmed_h != eval.out_h)) {
                warmed_w = eval.out_w;
                warmed_h = eval.out_h;
                dlss::EvalDesc q{}, p{};
                na::fold::Pass::Describe(eval, na::fold::Mode::Quality, kFoldView, preset, &q);
                na::fold::Pass::Describe(eval, na::fold::Mode::Performance, kFoldView, preset, &p);
                dlss::WarmLevels(q, p);
            }
        }
        bool actual_reset = false;
        split::Lap(split::RecordRest);
        level_change::BeforeFrame(s.queue.Get(), s.device.Get(), {eval.view_id, static_cast<uint32_t>(eval.quality), eval.out_w, eval.out_h}, "dx11");
        eval.load_beside = false; // see below at the Present's DLSS: made on the frame on this route
        evaluated = dlss::Evaluate(list, eval, &actual_reset);
        loading = !evaluated && dlss::Loading();
        if (loading) game_msaa::StillLoading();
        split::Lap(split::Ngx);
        if (evaluated) eval.reset = actual_reset;
        if (!evaluated || eval.reset) sharpness::Doubt();
        fold_cpu_show = now_ms() - t_show;
    }
    {   // A superseded view can retire after recording the replacement.
        if (evaluated && physical && s.fold_prepare_after) s.fold_prepare_after = false;
        if (evaluated && s.last_world_level && s.last_world_level != frame.world_level)
            dlss::ReleaseView(kNativeView + 0x100 + s.last_world_level);
        if (s.fold_release_view_after) { dlss::ReleaseView(s.fold_release_view_after); s.fold_release_view_after = 0; }
        // (DLSS <-> FSR 3.1 being switched, or a model still loading, refuses frames for a moment: not the level's fault.)
        if (evaluated) s.fold.hand.EvaluationSucceeded();
        else if (fold_shown != na::fold::Mode::Off && !s.companion && !loading && !dlss::Resting() && !dlss::UpscalerSwitchPending()) {
            const auto backend = dlss::GetStats();
            const bool refused = s.fold.hand.EvaluationFailed(fold_shown);
            if (refused) g_fold_status.Why("fold11", backend.reason);
            na::eventlog::Emit("fold11", "%s %s at frame %llu: %s (jitter=%.3f,%.3f input=%ux%u)",
                               refused ? "REFUSED" : "retrying", na::fold::Name(fold_shown),
                               static_cast<unsigned long long>(frame.frame), backend.reason, eval.jitter_x, eval.jitter_y, eval.render_w, eval.render_h);
        }
        if (!physical && s.fold_prepare_after) {
            s.fold_prepare_after = false;
            dlss::PrepareFeature(s.fold_prepare_desc);
        }
    }
    if (fold_log_frame)
        na::eventlog::Emit("fold11", "level work at frame %llu (CPU ms on this route's thread): prepare %.2f (of it waiting for NVIDIA %.2f), shown level's DLSS %.2f; features created so far %llu",
                           static_cast<unsigned long long>(frame.frame), fold_cpu_prepare, s.fold_prepare_wait_ms, fold_cpu_show,
                           static_cast<unsigned long long>(dlss::GetStats().features_created));
    gpu_mark(kGpuDlss);
    // Said once for every frame DLSS (here or in the companion) was given with a restart, before the Referee records it.
    // In the smaller window DLSS starts over at Present, and says it there (PresentUpscale).
    if (evaluated && eval.reset && !h.deferred) {
        history::StartedOver({nr::FrameSource::Dx11, frame.frame}, restart_why);
        restart_noted = true;
    }
    // Smaller window: no DLSS output exists in this frame, so nothing below reads one (Frame Generation, Neural
    // Rendering and the Referee's captures see the picture DLSS makes at Present, or nothing).
    const bool in_frame_output = evaluated && !h.deferred;
    if (in_frame_output && h.fg_wants) {
        // Live Frame Generation: this frame's depth and motion (render size, value * mv_scale = render
        // pixels), recorded on this list, published when it is submitted (fg::Execute below). No game
        // camera is given (the proven camera-free configuration); the motion is prepared by the module.
        fg::EvalInputs fi;
        fi.engine_frame = frame.frame;
        fi.picture = {nr::FrameSource::Dx11, frame.frame};
        fi.depth = eval.depth; // a folded level's planes when one is on screen (as on the DX12 route)
        fi.motion = eval.motion;
        fi.render_w = eval.render_w;
        fi.render_h = eval.render_h;
        fi.out_w = eval.out_w;
        fi.out_h = eval.out_h;
        fi.jitter_x = eval.jitter_x;
        fi.jitter_y = eval.jitter_y;
        fi.mv_scale_x = eval.mv_scale_x;
        fi.mv_scale_y = eval.mv_scale_y;
        fi.mv_low_res = true;
        fi.depth_inverted = eval.depth_inverted ? 1u : 0u;
        fi.mv_jittered = eval.mv_jittered ? 1u : 0u;
        fi.camera_near = eval.camera_near; fi.camera_far = eval.camera_far;
        fi.vertical_fov = eval.vertical_fov; fi.infinite_depth = eval.infinite_depth;
        fi.camera_free = true;
        fi.camera_jump = h.camera_jump;
        if (measured && flow.pair)
            fi.cut_word = [cut = j2::compute_flow::CutShowOf(flow)](ID3D12GraphicsCommandList* at, ID3D12Resource* into) {
                return j2::compute_flow::RecordCutWord(at, cut, into);
            };
        fg::OnEvaluate(list, fi);
    }
    if (in_frame_output && h.nr_wants) {
        // Neural Rendering, as on the DX12 route (API parity): this frame's depth and motion, copied on this
        // list of our own D3D12 device and published when it is submitted (the hooked ExecuteCommandLists).
        nr::EvalInputs ni{};
        ni.depth = eval.depth;
        ni.motion = eval.motion;
        ni.render_w = eval.render_w;
        ni.render_h = eval.render_h;
        ni.out_w = eval.out_w;
        ni.out_h = eval.out_h;
        ni.mv_scale_x = eval.mv_scale_x;
        ni.mv_scale_y = eval.mv_scale_y;
        ni.mv_low_res = 1;
        ni.depth_inverted = eval.depth_inverted ? 1u : 0u;
        ni.frame = {nr::FrameSource::Dx11, frame.frame};
        nr::OnEvaluate(list, ni);
    }
    uint32_t capture_token = 0;
    const bool capture_armed = in_frame_output && capture::j2::Armed();
    if (in_frame_output && !capture_armed && capture::j2::RefereeWanted()) {
        capture::j2::Planes planes;
        planes.color = eval.color;
        planes.motion = eval.motion;
        planes.output = eval.output;
        capture::j2::Identity id;
        id.present_ordinal = frame.frame;
        id.jitter_x = eval.jitter_x;
        id.jitter_y = eval.jitter_y;
        if (s.requested_jitter_frame == frame.frame && frame.raster.applied && !debug_jitter.value &&
            frame.recovery_tool == referee::RecoveryTool::None)
            id.referee_jitter_amount = referee::VerifiedJitterAmount(s.requested_jitter_amount, s.requested_jitter_x, s.requested_jitter_y,
                declared.x - frame.raster.game_px[0], declared.y - frame.raster.game_px[1]); // ours alone, beside the game's (as on DX12)
        id.mv_scale_x = eval.mv_scale_x;
        id.mv_scale_y = eval.mv_scale_y;
        id.reset = eval.reset;
        id.dlss_mv_jittered = eval.mv_jittered;
        id.dlss_mv_lowres = !eval.mv_display_res;
        referee::shadow::Context identity{
            {referee::shadow::Path::Native11, static_cast<uint64_t>(frame.boundary)},
            frame.color.incarnation, frame.depth.incarnation, frame.scene_stream, csub, 0, 0, frame.screen_proof};
        identity.trial_ticket = frame.trial_ticket;
        identity.trial_configuration = configuration(eval.preset);
        identity.recovery_region = frame.recovery_region;
        identity.recovery_floor = frame.recovery_floor;
        capture_token = capture::j2::RecordReferee(list, planes, id, eval.render_w, eval.render_h, eval.out_w, eval.out_h, identity);
    }
    // A measured scene cut that DLSS has not been reset for yet: the temporal output still holds the
    // old scene, so those frames show the picture DLSS was given instead. Decided on the GPU, in
    // execution order, with no wait (compute_flow.hpp RecordCutShow). Nothing happens on other frames.
    if (!physical && measured && in_frame_output && flow.pair && out_w == ci.width && out_h == ci.height && h.out_format == cf)
        j2::compute_flow::RecordCutShow(list, flow, full_color, slot.output.Effects());
    // What moves and was told to stand still (cloth in the wind) keeps its detail (core/unseen_motion.hpp).
    if (!physical && in_frame_output && fold_shown == na::fold::Mode::Off && eval.render_w == eval.out_w && eval.render_h == eval.out_h &&
        out_w == ci.width && out_h == ci.height && tool == Tool::None)
        j2::unseen::Record({s.device.Get(), list, eval.color, eval.motion, slot.output.Effects(), eval.mv_scale_x, eval.mv_scale_y,
                            eval.jitter_x, eval.jitter_y, out_w, out_h, frame.frame, hdr, eval.reset, index, kSlots, "dx11"});
    if (g_present_staged.valid) { // smaller window
        g_present_staged.cut = j2::compute_flow::CutShowOf(flow);
        g_present_staged.camera_jump = h.camera_jump;
    }
    const bool capture_at_present = g_present_staged.valid && capture::j2::Armed(); // smaller window: DLSS's picture is made, and saved, there
    if (capture_armed || capture_at_present) {
        // A saved capture also takes the scene's source textures, once per capture folder.
        static std::wstring texture_dump_for;
        if (const wchar_t* folder = capture::j2::Directory(); folder && *folder && texture_dump_for != folder) {
            // Recorded only once the request is taken: while an earlier dump still runs, ask again next frame.
            if (native11::RequestTextureDump((std::wstring(folder) + L"\\textures").c_str())) texture_dump_for = folder;
        }
        capture::j2::Identity id;
        id.present_ordinal = id.inputs_frame = frame.frame;
        id.view_color = c.incarnation;
        id.view_depth = d.incarnation;
        id.width = eval.render_w;
        id.height = eval.render_h;
        id.color_format = static_cast<uint32_t>(eval.color->GetDesc().Format);
        id.jitter_x = eval.jitter_x;
        id.jitter_y = eval.jitter_y;
        id.mv_scale_x = eval.mv_scale_x;
        id.mv_scale_y = eval.mv_scale_y;
        id.view_id = static_cast<uint32_t>(eval.view_id);
        id.dlss_quality = static_cast<uint32_t>(eval.quality);
        id.dlss_mv_lowres = !eval.mv_display_res;
        id.dlss_mv_jittered = eval.mv_jittered;
        id.dlss_pre_exposure = eval.pre_exposure;
        id.dlss_exposure_scale = eval.exposure_scale;
        id.dlss_bias_mask = eval.bias_current_color != nullptr;
        id.raster_jitter_x = in.jitter_current_px[0];
        id.raster_jitter_y = in.jitter_current_px[1];
        id.depth_reversed = frame.reversed_depth;
        id.camera_cut = in.tier2_valid_flag && cam.camera_cut;
        id.cut_reason = in.tier2_valid_flag ? static_cast<uint32_t>(cam.cut_reason) : 0u;
        id.flow_ran = in.tier3_valid_flag || in.tier1_valid_flag || in.estimated_valid_flag;
        id.flow_loosen = settings::kObjectFlowLoosen;
        id.motion_origin = flow.origin;
        id.flow_jitter_x = flow.frame.jitter[0];
        id.flow_jitter_y = flow.frame.jitter[1];
        id.flow_jitter_convention = flow.colour_convention;
        id.flow_jitter_epoch = flow.colour_epoch;
        id.preset = eval.preset;
        id.sharpness = h.sharpness_slider;
        id.dlss_hdr = eval.hdr;
        id.dlss_auto_exposure = eval.auto_exposure && !eval.exposure;
        id.dlss_depth_inverted = frame.reversed_depth;
        id.reset = eval.reset;
        // Measured motion: the capture says there was no camera, and holds no matrices.
        id.camera_valid = in.tier2_valid_flag;
        id.camera_source = in.tier2_valid_flag ? 1u : 0u;
        if (in.tier2_valid_flag) {
            std::copy(cam.view_proj_current_row.begin(), cam.view_proj_current_row.end(), id.vp_cur);
            std::copy(cam.view_proj_previous_row.begin(), cam.view_proj_previous_row.end(), id.vp_prev);
            std::copy(cam.inv_view_proj_current_row.begin(), cam.inv_view_proj_current_row.end(), id.inv_vp_cur);
            std::copy(cam.position.begin(), cam.position.end(), id.eye);
        }
        if (capture_at_present) g_present_staged.capture = std::make_unique<capture::j2::Identity>(id);
        else {
            capture::j2::Planes planes;
            planes.color = eval.color;
            planes.depth = eval.depth;
            planes.motion = eval.motion;
            planes.output = eval.output;
            // Flow saw the original scene, before optional AO/tone mapping. Keep
            // that source available in an armed capture instead of judging flow
            // against a differently shaded image. No extra live readback.
            if (eval.color != slot.color.Effects())
                planes.extra[planes.extra_count++] = {"source_color", slot.color.Effects(), kRead};
            if (eval.depth != shared_depth)
                planes.extra[planes.extra_count++] = {"source_depth", shared_depth, kRead};
            capture_token = capture::j2::RecordEvaluation(list, planes, id);
        }
    }
    // Smaller window: the copy back returns the game's own picture (the slot's colour); sharpening follows DLSS at Present.
    auto* result = h.deferred ? slot.color.Native() : slot.output.Native();
    uint32_t sharpened = 0;
    // Sharpening runs on every level, as on the DX12 route (the tester 2026-11-29: the slider did nothing on Quality,
    // Balanced and Performance when the world was drawn small; such frames were left out here).
    auto& sharp_target = h.own_sharp ? slot.sharp : slot.color;
    if (evaluated && sharpen_strength && sharp_target.Effects()) {
        Barrier(list, slot.output.Effects(), kWrite, kRead);
        Barrier(list, sharp_target.Effects(), h.own_sharp ? kCommon : kRead, kWrite);
        if (j2::sharpen::Record(s.device.Get(), s.sharpening, list, slot.output.Effects(), sharp_target.Effects(),
                                 out_w, out_h, sharpen_strength, h.out_format, index, kSlots, j2::sharpen::Values::AsStored, sharpen_keeps_alpha, h.sharp.color)) {
            result = sharp_target.Native();
            recorded(Tool::Sharpen);
            sharpened = tool == Tool::Sharpen ? sharpen_slider / 2 : sharpen_slider;
        } else sharpness::Doubt();
        Barrier(list, slot.output.Effects(), kRead, kCommon);
        Barrier(list, sharp_target.Effects(), kWrite, kCommon);
        if (h.own_sharp) Barrier(list, slot.color.Effects(), kRead, kCommon);
    } else {
        Barrier(list, slot.output.Effects(), kWrite, kCommon);
        Barrier(list, slot.color.Effects(), kRead, kCommon);
    }
    if (evaluated && h.deliver != &slot.output && result == slot.output.Native()) {
        // Sharpening was expected and did not run: the picture copied back is DLSS's output, as before, so it is
        // copied into the texture the copy back reads.
        Barrier(list, slot.output.Effects(), kCommon, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Barrier(list, h.deliver->Effects(), kCommon, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyResource(h.deliver->Effects(), slot.output.Effects());
        Barrier(list, slot.output.Effects(), D3D12_RESOURCE_STATE_COPY_SOURCE, kCommon);
        Barrier(list, h.deliver->Effects(), D3D12_RESOURCE_STATE_COPY_DEST, kCommon);
        result = h.deliver->Native();
        static std::atomic<uint64_t> said{0};
        if (said.fetch_add(1, std::memory_order_relaxed) < 4)
            na::eventlog::Emit("native11_deliver", "frame=%llu sharpening did not run: DLSS's output is copied into the picture the copy back reads",
                               static_cast<unsigned long long>(frame.frame));
    }
    if (evaluated && result != h.deliver->Native()) {
        // Never expected: the copy back would read another texture than the one chosen before the recording.
        na::eventlog::Emit("native11_deliver", "frame=%llu MISMATCH: the final picture is not the chosen texture", static_cast<unsigned long long>(frame.frame));
    }
    Barrier(list, shared_depth, kRead, kCommon);
    Barrier(list, slot.motion.Get(), kRead, kWrite);
    if (fold_shown != na::fold::Mode::Off) s.fold.Done(list, fold_shown); // the folded planes back, after every reader above
    gpu_mark(kGpuEnd);
    if (s.gpu_queries && list && !s.companion) {
        list->ResolveQueryData(s.gpu_queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index * kGpuMarks, kGpuMarks, s.gpu_readback.Get(), UINT64(index) * kGpuMarks * 8);
        s.gpu_recorded[index] = true;
    }
    split::Lap(split::RecordRest);
    if (FAILED(list->Close())) {
        capture::j2::Discard(capture_token, false);
        return FailSession(s, "Native effects command list could not close.");
    }

    split::Lap(split::CloseList);
    // The D3D11 runtime retains submitted native copy resources itself.
    // Do not keep a game backbuffer reference across ResizeBuffers.
    if (h.enqueued) {
        // Step 4: the copy-in and its signal were queued at the hand-over.
        slot.native_done = h.native_in;
        if (FAILED(s.fences.WaitEffects(h.native_in))) {
            capture::j2::Discard(capture_token, false);
            return FailSession(s, "Native scene submission failed.");
        }
        h.waited = true;
    } else {
        D3D11_BOX box{c.active_x, c.active_y, 0, c.active_x + ci.width, c.active_y + ci.height, 1};
        ctx->CopySubresourceRegion(slot.color.Native(), 0, 0, 0, 0, color.Get(), csub, &box);
        CopyDepth(s, slot, ctx, depth.Get(), dsub, frame);
        split::Lap(split::CopyIn); // SignalNative laps its own signal and flush
        if (FAILED(s.fences.SignalNative(&slot.native_done)) || FAILED(s.fences.WaitEffects(slot.native_done))) {
            capture::j2::Discard(capture_token, false);
            return FailSession(s, "Native scene submission failed.");
        }
    }
    // The game's picture is in the shared colour from here on this queue: the encode for NVIDIA's flow, then
    // the wait for its vectors when this frame reads them, before any of this frame's own lists.
    split::Lap(split::QueueFences);
    j2::flow::SubmitPre(s.queue.Get(), nvidia_flow.ticket);
    split::Lap(split::NvidiaSubmit);
    if (before_dlss) {
        ID3D12CommandList* head[] = {before_dlss};
        {
            na::recordings::Submission submitted(s.queue.Get(), 1, head);
            s.queue->ExecuteCommandLists(1, head);
        }
        dlaa_remote::Frame rf{};
        rf.slot = index;
        rf.preset = eval.preset;
        rf.view_id = eval.view_id;
        rf.jitter_x = eval.jitter_x; rf.jitter_y = eval.jitter_y;
        rf.mv_scale_x = eval.mv_scale_x; rf.mv_scale_y = eval.mv_scale_y;
        rf.pre_exposure = eval.pre_exposure; rf.exposure_scale = eval.exposure_scale;
        rf.quality = static_cast<uint32_t>(eval.quality);
        rf.flags = (eval.reset ? dlaa_remote::kReset : 0u) | (eval.hdr ? dlaa_remote::kHdr : 0u) |
                   (eval.depth_inverted ? dlaa_remote::kDepthInverted : 0u) | (eval.mv_jittered ? dlaa_remote::kMvJittered : 0u) |
                   (eval.auto_exposure ? dlaa_remote::kAutoExposure : 0u);
        // Orders the rest of this frame after the companion's output. The second list still runs
        // when DLSS did not: it returns the shared images to their resting state.
        dlaa_remote::Handoff sent;
        evaluated = dlaa_remote::Evaluate(rf, &sent);
        if (evaluated && eval.reset && !restart_noted) // the companion's frames count the same
            history::StartedOver({nr::FrameSource::Dx11, frame.frame}, restart_why);
        // Gap audit 2026-11-21 item 12: the Referee judges a companion frame only when the
        // prepared inputs, the companion's result and (through the present result that the
        // capture already waits for) the accepted screen are the same frame.
        referee::CompanionHandoff handoff{frame.frame, sent.asked, sent.answered, sent.asked_slot, sent.answered_slot,
                                          sent.replied, sent.ran};
        const auto binding = referee::Judge(handoff);
        static std::atomic<uint8_t> last_binding{0xff};
        if (last_binding.exchange(uint8_t(binding), std::memory_order_relaxed) != uint8_t(binding) ||
            binding == referee::CompanionBinding::Stale)
            eventlog::Emit("referee_companion", "frame=%llu asked=%llu answered=%llu slot=%u/%u binding=%s witnessed=%u why=%s",
                           (unsigned long long)handoff.ordinal, (unsigned long long)handoff.asked,
                           (unsigned long long)handoff.answered, handoff.asked_slot, handoff.answered_slot,
                           referee::CompanionBindingName(binding),
                           unsigned(binding == referee::CompanionBinding::Bound && capture_token != 0),
                           referee::CompanionBindingWhy(binding));
        if ((!evaluated || binding != referee::CompanionBinding::Bound) && capture_token) {
            capture::j2::Discard(capture_token, false);
            capture_token = 0;
        }
    }
    ID3D12CommandList* lists[] = {list};
    dlss::BeforeExecute(s.queue.Get(), 1, lists);
    {
        na::recordings::Submission submitted(s.queue.Get(), 1, lists);
        // The hooked ExecuteCommandLists (overlay) publishes Frame Generation's inputs once this list is submitted.
        s.queue->ExecuteCommandLists(1, lists);
    }
    split::Lap(split::Execute);
    if (g_present_staged.valid) { // smaller window: submitted, so the Present's work on this queue comes after it
        std::lock_guard<std::mutex> lk(g_present_m);
        g_present_in = std::move(g_present_staged);
        g_present_staged = {};
    }
    j2::compute_flow::Committed(flow);
    j2::compute_flow::Committed(flow_prime);
    // Our own lists run once. Said now, what they use is let go when the card is done with it. Said at the slot's next turn
    // only, a slot that had none for seconds kept a whole motion working set of a size already left (200 to 350 MB).
    na::recordings::RunsOnce(list);
    if (before_dlss) na::recordings::RunsOnce(before_dlss);
    // The picture is acquired: really submitted, whatever happens to this frame's DLSS step.
    if (flow.context) s.flow_frame = frame.frame;
    if (h.game_motion) s.game_motion_frame = frame.frame;
    // Replay history: this frame's positions are the next frame's previous ones (submitted, so the
    // next frame's copy and reads come after them on this queue).
    if (replay_cur >= 0) {
        s.replay_prev = replay_cur;
        s.replay_prev_frame = frame.frame;
        s.replay_prev_border = frame.raster.applied && frame.raster.viewport ? frame.raster.border : 0.f;
        std::memcpy(s.replay_prev_held, frame.raster.held_px, sizeof s.replay_prev_held);
        s.replay_prev_draws = std::move(replay_draws);
        s.replay_prev_kept = std::move(sealed.kept);
    } else {
        s.replay_prev = -1;
        s.replay_prev_draws.clear();
    }
    // Step 3: the ask is kept with what it reads and answered at the present (FinishPending), where the provider
    // takes the sample for the next frame.
    const auto ask_next_jitter = [&] {
        auto& a = g_pending.asks[g_pending.count < 2 ? g_pending.count++ : 1];
        a.frame = frame; a.r2 = h.jitter_r2 != 0; a.physical = physical; a.fsr = fsr;
        a.dlss_model = settings::Get().j2_preset.load(std::memory_order_relaxed);
        a.fold_mode = h.fold_mode; a.restart_ramp = h.restart_ramp; a.since_restart = s.since_restart; a.fold_next = s.fold_next;
        a.debug_jitter = debug_jitter; a.scale_x = physical ? float(out_w) / ci.width : 1.f; a.scale_y = physical ? float(out_h) / ci.height : 1.f;
        a.deferred_level = h.deferred;
        a.overlay_moved = h.overlay_moved; a.unjittered = h.unjittered;
        std::copy(std::begin(h.left), std::end(h.left), a.left);
        g_pending_any.store(true, std::memory_order_release);
    };
    s.since_restart = reset_history ? 0u : s.since_restart + 1u;
    g_trace.filled = true; g_trace.slot = index; g_trace.enqueued = h.enqueued; g_trace.measured = measured; g_trace.reset = eval.reset;
    g_trace.restart_why = static_cast<uint32_t>(restart_why); g_trace.evaluated = evaluated;
    g_trace.jitter_x = eval.jitter_x; g_trace.jitter_y = eval.jitter_y;
    g_trace.render_w = eval.render_w; g_trace.render_h = eval.render_h; g_trace.out_w = eval.out_w; g_trace.out_h = eval.out_h;
    g_trace.preset = eval.preset; g_trace.view = eval.view_id; g_trace.fold_shown = static_cast<uint32_t>(fold_shown);
    g_trace.flow_pair = flow.pair; g_trace.replay = replay_motion_selected; g_trace.sharpened = sharpened;
    // Measured: the next frame's sample is asked for here, not at delivery, so one failed DLSS step
    // does not take a sample out of the sequence. Bounded: see kJitterGraceFrames.
    if (measured && frame.raster.qualified && h.jitter_requested && s.last_frame && frame.frame > s.last_frame &&
        frame.frame - s.last_frame <= kJitterGraceFrames) {
        ask_next_jitter();
        if (frame.frame != s.last_frame + 1) jitter_kept_after_miss.fetch_add(1, std::memory_order_relaxed);
    }
    dlss::OnExecuted(s.queue.Get(), 1, lists);
    if (capture_token) {
        capture::j2::Submitted(capture_token, s.queue.Get(), frame.frame, recorded_tools, applied_tool);
        if (capture::j2::NeedsPresentCapture(capture_token))
            evaluation_capture_pending.store(true, std::memory_order_release);
    }
    split::Lap(split::Rest);
    if (h.enqueued) {
        // Step 4: the copy back is queued already and waits for this value; a frame DLSS refused first gets the
        // game's own picture into the texture it reads.
        if (FAILED(FinishEnqueued(s, h, evaluated))) return FailSession(s, "DX12 effects submission failed.");
        slot.effects_done = h.effects_reserved;
    } else if (FAILED(s.fences.SignalEffects(&slot.effects_done))) {
        return FailSession(s, "DX12 effects submission failed.");
    }
    split::Lap(split::QueueFences);
    j2::flow::Committed(nvidia_flow.ticket, s.fences.EffectsFence(), slot.effects_done);
    // The replay buffers this frame wrote or read are free again once this frame's DX12 work is done.
    for (const int used : {replay_cur, replay_prev_used})
        if (used >= 0) { s.replay_buffers[used].native_done = slot.native_done; s.replay_buffers[used].effects_done = slot.effects_done; }
    if (!s.companion) {
        // Which DLSS file is in use, once it is loaded; and when frames are refused with a file older than
        // 3.x in use, the reason names it (an old file a game ships beside its program refuses DLAA).
        static std::atomic<int> said{0};
        static char old_file[224] = "";
        if (said.load(std::memory_order_relaxed) < 2) {
            const auto file = na::dlss_debug::Query();
            if (file.loaded && file.version[0] && said.exchange(2, std::memory_order_relaxed) < 2) {
                na::eventlog::Emit("dlss_file", "api=dx11 in use: %ls version %s (%s)", file.path, file.version,
                                   na::dlss::OwnDlssFolder()[0] ? "NeuralAlias's own folder is searched first" : "no NeuralAlias-DLSS folder was found");
                if (std::atoi(file.version) < 3)
                    std::snprintf(old_file, sizeof old_file, "DLAA refused: the DLSS file in use is version %s, an old file beside the game's program. "
                                  "NeuralAlias's own DLSS file (folder NeuralAlias-DLSS) was not found.", file.version);
            }
        }
        if (!evaluated && !loading && old_file[0]) return Skip(old_file);
    }
    if (!evaluated) {
        if (loading) return Skip("DLSS is loading beside the game; its frames are left as it drew them meanwhile.");
        if (!s.companion) return Skip("DLAA evaluation rejected this frame.");
        static char why[200];
        std::snprintf(why, sizeof why, "DLAA companion: %s", dlaa_remote::GetStats().reason);
        if (dlaa_remote::GetStats().failed) return FailSession(s, why);
        return Skip(why);
    }
    split::Lap(split::Rest);
    if (!h.enqueued) {
        if (FAILED(s.fences.WaitNative(slot.effects_done))) return FailSession(s, "Native result dependency failed.");
        if (frame.taa_look) frame.taa_look(ctx, result); // the game's own picture keeps the screen
        else ctx->CopySubresourceRegion(destination, h.dest_sub, h.dest_x, h.dest_y, 0, result, 0, nullptr);
        // This signal retires the slot. The game's subsequent submission can
        // flush it naturally because no effects queue waits on the value.
        if (FAILED(s.fences.SignalNative(&slot.native_done, false))) return FailSession(s, "Native result submission failed.");
        split::Lap(split::CopyBack);
    }
    if (s.last_world_level != frame.world_level || (frame.world_level && frame.frame % 300 == 0))
        na::eventlog::Emit("native11_world_delivery", "frame=%llu level=%u render=%ux%u output=%ux%u redirected_draws=%u scene_draws=%u proof=%llu",
            (unsigned long long)frame.frame, frame.world_level, ci.width, ci.height, out_w, out_h,
            frame.world_draws, frame.scene_draws, (unsigned long long)frame.screen_proof);
    s.last_world_level = frame.world_level;
    {   // The level on screen, for the LOD bias (settings::LodBias): the world drawn small, the smaller window, or the Fold.
        const uint32_t rate = g_fold_rate.load(std::memory_order_relaxed);
        const uint32_t small_level = j2::SmallWindowLevel();
        const uint32_t shown = physical ? frame.world_level : small_level ? small_level
            : rate == na::fold::ShadingRateFor(na::fold::Mode::Quality) ? 1u
            : rate == na::fold::ShadingRateFor(na::fold::Mode::Performance) ? 2u : 0u;
        // The game's textures read this level live (on12/d3d11_on12.cpp). The number both menus and the log show as asked
        // for was set at the click, before the level was shown: it catches up here, as on DX12 (j2/live_dlaa.cpp).
        settings::Settings& shown_settings = settings::Get();
        if (shown_settings.j2_level_shown.exchange(shown, std::memory_order_relaxed) != shown && !j2::Paused())
            observe::SetSamplerMipBiasLive(settings::LodBias(shown_settings));
    }
    s.jitter_history = jitter_history;
    if (jitter_switched) resets_jitter_switch.fetch_add(1, std::memory_order_relaxed);
    s.stream = frame.stream;
    s.scene_stream = frame.scene_stream;
    s.last_frame = frame.frame;
    if (s.camera_frame == frame.frame) s.delivered_camera = {s.camera, s.pick, s.selected_pair, s.relative_camera, frame.frame};
    s.measured_last = !in.tier2_valid_flag;
    s.delivered_border = frame.raster.border;
    if (camera_cut_unconfirmed && camera_trust::PoseJump(cam.cut_reason))
        camera_trust::CommitCut(j2::compute_flow::CameraLane::Dx11, frame.scene_stream, frame.frame);
    if (eval.reset) s.last_reset_frame = frame.frame; // submitted and delivered: this is the reset a measured cut waits for
    (s.measured_last ? supplied_measured : supplied_camera).fetch_add(1, std::memory_order_relaxed);
    referee::g_camera_search.NoteMotion(s.measured_last);
    delivered.fetch_add(1, std::memory_order_relaxed);
    game_msaa::Delivered();
    if (replay_motion_selected) {
        replay_delivered.fetch_add(1, std::memory_order_relaxed);
    }
    delivered_size.store((uint64_t(ci.width) << 32) | ci.height, std::memory_order_relaxed);
    applied_preset.store(eval.preset, std::memory_order_relaxed);
    applied_sharpness.store(sharpened, std::memory_order_relaxed);
    // >= 0 means jitter is in the picture: the provider rasterised this frame's scene with the sample.
    raster_slot.store(frame.raster.applied ? (std::max)(frame.camera.vs_slot, 0) : -1, std::memory_order_relaxed);
    if (s.retry.Tries()) na::referee_ledger::Judge(na::referee::Control::StartRetry, false, 0u, false, false);
    s.retry.Good(); // a good stretch of delivered frames forgives an earlier failure
    delivered_at.store(GetTickCount64(), std::memory_order_relaxed);
    if (frame.raster.qualified && h.jitter_requested) ask_next_jitter();
    reason.store(measured ? "Native DX11 DLAA delivered before the scene consumer (motion measured, no camera)."
                          : "Native DX11 DLAA delivered before the scene consumer.", std::memory_order_relaxed);
    if (measured && !s.measured_last)
        reason.store("Native DX11 DLAA used the camera while viewport motion was unavailable.", std::memory_order_relaxed);
    return true;
}
} // namespace

void CapturePresent(IDXGISwapChain* swap, ID3D12CommandQueue* fallback_queue,
                    const native11::PresentReceipt& receipt, PresentPicture picture, bool presenter_owned)
{
    const bool game_picture = picture == PresentPicture::Game;
    if (game_picture) {
        capture::j2::ArmFromSettings();
        if (const auto lost_proof = referee::gpu::TakeNativeScreenLoss(swap))
            native11::RejectScreenProof(lost_proof);
    }
    const bool eval = game_picture && evaluation_capture_pending.exchange(false, std::memory_order_acq_rel);
    const bool burst = !game_picture && capture::Pending();
    if (!eval && !burst && !(game_picture && !presenter_owned && settings::Get().referee_enabled.load(std::memory_order_relaxed))) return;
    struct PresentCopy {
        SharedTexture image;
        SharedFences fences;
        ComPtr<ID3D11Device> native;
        ComPtr<ID3D12CommandQueue> queue;
        uint64_t native_done = 0, effects_done = 0;
    };
    static auto* state = new std::unique_ptr<PresentCopy>;
    referee::gpu::Presentation frame{receipt.ordinal, swap, receipt.EligibleForDlaa(), receipt.submitted, true};
    frame.await_result = true;
    frame.presenter_owned = presenter_owned;
    const bool referee = game_picture && !presenter_owned;
    const bool witness = referee && referee::gpu::NeedsScreen(frame);
    ComPtr<ID3D12CommandQueue> evaluation_queue;
    if (witness || eval || burst) {
        // The inputs, copies and witness reduction must use the same queue.
        // The overlay's separate queue can reach Present before our sample
        // fence completes, even when both queues belong to the same device.
        // During first-time set-up there is no evaluation queue yet, and `mutex` is held by its thread.
        if (g_first_setup.load(std::memory_order_acquire) != 1) {
            std::lock_guard<std::mutex> lock(mutex);
            evaluation_queue = State().queue;
        }
    }
    auto* queue = evaluation_queue ? evaluation_queue.Get() : fallback_queue;
    const auto execute = [](ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) { q->ExecuteCommandLists(n, lists); };
    if (eval) capture::j2::OnFrameClosed(receipt.ordinal, 0);
    const auto complete = [queue, eval, referee, burst, frame, execute](ID3D12Resource* image) {
        if (eval) capture::j2::OnPresent(queue, image, execute, frame);
        else if (referee) referee::gpu::OnPresent(frame, queue, image, execute);
        if (burst && image) {
            char note[256]{};
            FormatStatus(note, sizeof note);
            capture::NotePresent(note);
            capture::OnPresent(queue, image, false);
        }
    };
    if (!eval && !burst && !witness) return complete(nullptr);
    const auto unavailable = [&](const char* stage, HRESULT hr = S_OK) {
        static uint64_t next_log = 0;
        const auto now = GetTickCount64();
        if (witness && now >= next_log) {
            next_log = now + 5000;
            na::eventlog::Emit("native11_witness", "frame=%llu missed=%s hr=0x%08lx",
                               static_cast<unsigned long long>(receipt.ordinal), stage, static_cast<unsigned long>(hr));
        }
        complete(nullptr);
    };
    if (!queue || (witness && !evaluation_queue)) return unavailable("evaluation_queue");
    ComPtr<ID3D11Texture2D> backbuffer;
    HRESULT hr = swap->GetBuffer(0, IID_PPV_ARGS(&backbuffer));
    if (FAILED(hr)) return unavailable("backbuffer", hr);
    native11::OwnWorkScope own;
    observe::HostWorkScope host_work;
    D3D11_TEXTURE2D_DESC desc{};
    backbuffer->GetDesc(&desc);
    ComPtr<ID3D11Device> native;
    backbuffer->GetDevice(&native);
    const ImageDesc image{desc.Width, desc.Height, desc.Format};
    if (!CompatibleImageCopy(desc, 0, image)) return unavailable("incompatible_backbuffer");
    auto& copy = *state;
    if (!copy || copy->queue.Get() != queue || copy->native.Get() != native.Get() ||
        copy->image.Description().width != image.width || copy->image.Description().height != image.height ||
        copy->image.Description().format != image.format) {
        if (copy && !copy->fences.Retired(copy->native_done, copy->effects_done)) return unavailable("old_copy_in_flight");
        auto next = std::make_unique<PresentCopy>();
        ComPtr<ID3D12Device> effects;
        if (FAILED(hr = queue->GetDevice(IID_PPV_ARGS(&effects))) ||
            FAILED(hr = next->image.Create(native.Get(), effects.Get(), image)) ||
            FAILED(hr = next->fences.Create(native.Get(), effects.Get(), queue))) return unavailable("create_copy", hr);
        next->native = native;
        next->queue = queue;
        copy = std::move(next);
    }
    if (copy->effects_done && FAILED(hr = copy->fences.WaitNative(copy->effects_done))) return unavailable("native_wait", hr);
    copy->fences.NativeContext()->CopySubresourceRegion(copy->image.Native(), 0, 0, 0, 0, backbuffer.Get(), 0, nullptr);
    if (FAILED(hr = copy->fences.SignalNative(&copy->native_done)) ||
        FAILED(hr = copy->fences.WaitEffects(copy->native_done))) return unavailable("submit_copy", hr);
    complete(copy->image.Effects());
    copy->fences.SignalEffects(&copy->effects_done);
}
// ---- Smaller-window upscaling: DLSS at Present on a DX11 proxy chain -------------------------------------------------
void SetPresentDeferred(uint32_t level)
{
    const uint32_t was = g_present_level.exchange(level, std::memory_order_acq_rel);
    if (was != level)
        na::eventlog::Emit("small_window11", "dlss=%s level=%u", level ? "at_present" : "in_frame", level);
}

bool SceneSize(uint32_t* w, uint32_t* h)
{
    const uint64_t at = g_scene_present.load(std::memory_order_acquire);
    if (!at || g_presents.load(std::memory_order_relaxed) > at + 1) return false;
    const uint32_t sw = g_scene_w.load(std::memory_order_relaxed), sh = g_scene_h.load(std::memory_order_relaxed);
    if (!sw || !sh) return false;
    if (w) *w = sw;
    if (h) *h = sh;
    return true;
}

namespace {
// The Present's own recording: a ring of four lists' worth of allocators, one list, one fence. A ring slot is
// reused only once the GPU has finished it (never waited for: a busy slot refuses the frame, which is stretched).
constexpr uint32_t kPresentRing = 4;
struct PresentPass {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandAllocator> alloc[kPresentRing];
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    uint64_t value[kPresentRing]{};
    uint64_t next = 1;
    uint32_t slot = 0;
    // The inputs a slot's work reads, kept alive until that work has completed.
    ComPtr<ID3D12Resource> keep_depth[kPresentRing], keep_motion[kPresentRing];
    // History: DLSS continues only from the inputs before these, at the same sizes.
    uint64_t last_count = 0;
    uint32_t rw = 0, rh = 0, ow = 0, oh = 0;
    // The interface kept out of DLSS: DLSS is given the drawn picture without its interface (native11/hud_free), then
    // the interface is laid over the full-size result from the drawn picture (fg/hud_paste RecordScaled).
    na::fg::HudPaste paste;
    na::door::Door paste_door; // a pass that could not be made is tried again (core/door.hpp)
    ComPtr<ID3D12Resource> keep_hudfree[kPresentRing], keep_full[kPresentRing][2];
    na::fg::SmallHud hud; // measures the split and asks the shared search about it
    const char* hud_said = "-";     // the reason last said (its text lives as long as the program)
    switch_gap::Gap gap;            // pictures shown enlarged since DLSS last made one
    j2::sharpen::Picture sharpening; // of the full-size picture, before the interface is laid back on
};
std::mutex g_pass_m;
PresentPass g_pass;
std::atomic<uint64_t> g_present_ok{0}, g_present_refused{0}, g_hud_kept_out{0}, g_hud_through{0}, g_hud_full{0};
std::atomic<const char*> g_present_why{"no frame yet"};
constexpr uint64_t kPresentView = kNativeView + 0x200; // its own DLSS history, apart from the frame's DLAA

bool present_pass_ready(ID3D12Device* device)
{
    if (g_pass.device.Get() == device && g_pass.list) return true;
    g_pass = {};
    for (auto& a : g_pass.alloc)
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) return false;
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_pass.alloc[0].Get(), nullptr, IID_PPV_ARGS(&g_pass.list))) ||
        FAILED(g_pass.list->Close()) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_pass.fence)))) {
        g_pass = {};
        return false;
    }
    g_pass.list->SetName(L"NeuralAlias smaller-window DLSS at Present (DX11)");
    g_pass.device = device;
    return true;
}
} // namespace

void LetGoForResize()
{
    if (g_first_setup.load(std::memory_order_acquire) != 2) return; // nothing made yet, or its thread holds `mutex`
    const na::stall::Step stall("DX11: giving back the pictures of the size before");
    const ULONGLONG t0 = GetTickCount64();
    FinishHandover();
    {   // what the last Presents of a level read: until now kept until the next smaller window
        std::scoped_lock lk(g_pass_m, g_present_m);
        g_present_in = {};
        for (int waited = 0; g_pass.fence && waited < 100; ++waited) {
            if (g_pass.fence->GetCompletedValue() + 1 >= g_pass.next) break;
            Sleep(1);
        }
        for (uint32_t i = 0; i < kPresentRing; ++i) {
            if (!g_pass.fence || g_pass.fence->GetCompletedValue() < g_pass.value[i]) continue;
            g_pass.keep_depth[i].Reset(); g_pass.keep_motion[i].Reset(); g_pass.keep_hudfree[i].Reset();
            g_pass.keep_full[i][0].Reset(); g_pass.keep_full[i][1].Reset();
        }
    }
    unsigned gone = 0, kept = 0;
    {
        std::lock_guard<std::mutex> lk(mutex);
        auto& s = State();
        if (!s.native || s.companion) return; // the companion program has the pictures open under the slots' numbers
        for (auto& slot : s.slots) {
            if (!slot) continue;
            if (s.fences.Retired(slot->native_done, slot->effects_done) || s.fences.WaitRetired(slot->native_done, slot->effects_done, 100)) { slot.reset(); ++gone; }
            else { s.old_slots.push_back({std::move(slot), GetTickCount64()}); ++kept; }
        }
        s.game_motion.LetPicturesGo();
        NoteSlotMemory(s);
        ComPtr<ID3D11DeviceContext> game;
        s.native->GetImmediateContext(&game);
        if (game) game->Flush(); // Direct3D 11 gives released pictures back with the next work it sends
        g_trim_at.store(GetTickCount64(), std::memory_order_relaxed);
    }
    na::recordings::Maintain();
    na::eventlog::Emit("resize_room", "api=dx11 slots_given_back=%u still_in_use=%u in %llu ms", gone, kept, static_cast<unsigned long long>(GetTickCount64() - t0));
}

bool PresentUpscale(ID3D12CommandQueue* queue, ID3D12Resource* frame, uint32_t rw, uint32_t rh,
                    ID3D12Resource* out, uint32_t ow, uint32_t oh, bool hdr, void*)
{
    const auto missed = [&](switch_gap::Missing what) {
        std::lock_guard<std::mutex> lk(g_pass_m);
        g_pass.gap.Missed(what, GetTickCount64());
    };
    // DLSS for this size is made while the scene's depth and motion are still on their way, not after them. Never before
    // the game has changed size: the larger feature still in use would be spoiled by a smaller one made beside it.
    const auto make_ahead = [&] {
        if (!queue || rw >= ow || rh >= oh || !j2::Enabled() || j2::Paused() || na::memory_watch::Crowded()) return;
        dlss::EvalDesc e{};
        e.render_w = e.max_render_w = rw; e.render_h = e.max_render_h = rh;
        e.out_w = ow; e.out_h = oh;
        e.quality = dlss::QualityForScale(rw, rh, ow, oh);
        e.preset = j2::PresetFor(settings::Get().j2_preset.load(std::memory_order_relaxed), e.quality, j2::PresetRoute::SmallWindow);
        e.view_id = kPresentView;
        e.ordered_feature_group = kNativeView;
        e.depth_inverted = g_last_inverted.load(std::memory_order_relaxed);
        e.hdr = hdr;
        e.auto_exposure = true;
        dlss::PrepareFeature(e);
    };
    const auto refuse = [](const char* why) {
        g_present_refused.fetch_add(1, std::memory_order_relaxed);
        if (g_present_why.exchange(why, std::memory_order_relaxed) != why)
            na::eventlog::Emit("small_window11", "stretched why=\"%s\"", why);
        return false;
    };
    if (!queue || !frame || !out || !rw || !rh || !ow || !oh) return refuse("no picture");
    PresentInputs d;
    {
        std::lock_guard<std::mutex> lk(g_present_m);
        d = std::move(g_present_in);
        g_present_in = {}; // used (or refused) once
    }
    if (const uint64_t shown = present::UpscalePicture(); shown && d.valid) {
        // The depth and motion carry the number of the picture they were made for. Counted and said when another picture
        // is shown with them; nothing is refused for it yet: how often it happens has to be known first.
        static std::atomic<uint64_t> pictures{0}, others{0};
        const uint64_t n = pictures.fetch_add(1, std::memory_order_relaxed) + 1;
        const uint64_t bad = d.frame != shown ? others.fetch_add(1, std::memory_order_relaxed) + 1 : others.load(std::memory_order_relaxed);
        if ((d.frame != shown && (bad == 1 || bad % 600 == 0)) || n == 600)
            na::eventlog::Emit("small_window11", "inputs_of_another_picture=%llu of=%llu inputs=%llu shown=%llu", static_cast<unsigned long long>(bad),
                               static_cast<unsigned long long>(n), static_cast<unsigned long long>(d.frame), static_cast<unsigned long long>(shown));
    }
    if (!d.valid || d.w != rw || d.h != rh) {
        missed(switch_gap::Missing::Scene);
        make_ahead();
        return refuse(!d.valid ? "this frame's scene was not handed over (no depth and motion for it)"
                               : "the frame's scene is not the size of the picture drawn");
    }
    if (d.queue.Get() != queue) return refuse("DLAA's queue is not the queue this picture is shown from");
    if (!j2::Enabled() || j2::Paused()) return refuse("DLAA is paused");
    ComPtr<ID3D12Device> device;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device)))) return refuse("no device");
    std::lock_guard<std::mutex> lk(g_pass_m);
    if (!present_pass_ready(device.Get())) return refuse("its command list could not be made");
    const uint32_t si = g_pass.slot;
    if (g_pass.value[si] && g_pass.fence->GetCompletedValue() < g_pass.value[si]) return refuse("the GPU is four frames behind");
    auto* l = g_pass.list.Get();
    if (FAILED(g_pass.alloc[si]->Reset()) || FAILED(l->Reset(g_pass.alloc[si].Get(), nullptr))) return refuse("its list could not be reset");
    constexpr auto PRESENT = D3D12_RESOURCE_STATE_PRESENT;
    // The interface: kept out of DLSS where this frame's picture without it is ready and the shared search has settled
    // where the interface starts, otherwise through DLSS (said once per reason).
    const DXGI_FORMAT out_format = out->GetDesc().Format;
    const uint32_t encoding = na::color::ShaderMode(na::color::ForStoredPicture(out_format, hdr));
    const char* hud_why = nullptr;
    ComPtr<ID3D12Resource> split;   // this frame's picture without its interface: measured whatever is decided
    ComPtr<ID3D12Resource> hudfree; // the same one, when DLSS is given it
    if (!g_pass.paste.Ready() && g_pass.paste_door.Try(GetTickCount64()) && g_pass.paste.Init(device.Get(), /*measure_coverage=*/true))
        g_pass.paste_door.Open();
    if (!hud_why && !g_pass.paste.ScaledReady(encoding))
        hud_why = "the interface paste pass could not be made for this picture's format";
    if (!hud_why) {
        ID3D12Resource* hf = na::native11::hud_free::EffectsPicture(&hud_why);
        if (hf) {
            const auto hd = hf->GetDesc();
            if (hd.Width != rw || hd.Height != rh) hud_why = "the picture without the interface is not the size drawn";
            else if (na::color::ViewFormat(hd.Format) != na::color::ViewFormat(frame->GetDesc().Format))
                hud_why = "the picture without the interface is not the drawn picture's format";
            else split = hf;
        } else if (!hud_why || !*hud_why) hud_why = "the picture without the interface is not ready";
    }
    const uint64_t hud_epoch = present::HudEpoch(); // the copy point this frame's picture was taken at; Decide may move it
    if (split) {
        const auto use = g_pass.hud.Decide(g_pass.hud.Collect(g_pass.paste, g_pass.fence->GetCompletedValue(), split.Get(), encoding));
        if (use == na::fg::SmallHud::Use::KeepOut) hudfree = split;
        else {
            hud_why = na::fg::SmallHud::Why(use);
            if (use == na::fg::SmallHud::Use::Searching) present::UpscaleHudSearching();
        }
    }
    {
        const char* now = hudfree ? "" : hud_why;
        if (strcmp(now, g_pass.hud_said) != 0) {
            g_pass.hud_said = now;
            if (hudfree) na::eventlog::Emit("small_window11", "hud=kept_out_of_dlss (laid over the full-size picture)");
            else na::eventlog::Emit("small_window11", "hud=through_dlss why=\"%s\"", now);
        }
    }
    // The same interface drawn at the screen's size (native11/full_hud): asked for while the interface is kept out of DLSS,
    // so there from the next frame on; until then, and where it can't be had, the drawn one is enlarged.
    ComPtr<ID3D12Resource> full_drawn, full_keep;
    if (hudfree) {
        na::native11::full_hud::Want(ow, oh);
        ID3D12Resource *drawn = nullptr, *keep = nullptr;
        if (na::native11::hud_free::EffectsFullSize(&drawn, &keep)) {
            const auto fd = drawn->GetDesc();
            if (fd.Width == ow && fd.Height == oh && na::color::ViewFormat(fd.Format) == na::color::ViewFormat(out_format)) { full_drawn = drawn; full_keep = keep; }
        }
    }
    Barrier(l, frame, PRESENT, kRead);
    Barrier(l, out, kRead, kWrite);
    Barrier(l, d.motion.Get(), kWrite, kRead);
    if (full_drawn) { Barrier(l, full_drawn.Get(), D3D12_RESOURCE_STATE_COMMON, kRead); Barrier(l, full_keep.Get(), D3D12_RESOURCE_STATE_COMMON, kRead); }
    if (split) Barrier(l, split.Get(), D3D12_RESOURCE_STATE_COMMON, kRead);
    dlss::EvalDesc e{};
    e.color = hudfree ? hudfree.Get() : frame;
    e.depth = d.depth.Get();
    e.motion = d.motion.Get();
    e.output = out;
    e.render_w = e.max_render_w = rw;
    e.render_h = e.max_render_h = rh;
    e.out_w = ow;
    e.out_h = oh;
    e.quality = dlss::QualityForScale(rw, rh, ow, oh);
    e.preset = j2::PresetFor(d.preset, e.quality, j2::PresetRoute::SmallWindow);
    e.view_id = kPresentView;
    e.ordered_feature_group = kNativeView;
    e.jitter_x = d.jitter_x;
    e.jitter_y = d.jitter_y;
    e.mv_scale_x = d.mv_scale_x;
    e.mv_scale_y = d.mv_scale_y;
    e.mv_jittered = d.mv_jittered;
    e.depth_inverted = d.depth_inverted;
    e.camera_near = d.camera_near; e.camera_far = d.camera_far;
    e.vertical_fov = d.vertical_fov; e.infinite_depth = d.infinite_depth;
    e.hdr = hdr;
    e.auto_exposure = true;
    e.keep_scene_alpha = false; // the finished picture: no effect of the game reads it any more
    // The motion goes back to the inputs before these. A picture shown in between without a scene of its own (a game that
    // draws its scene for every second picture, a frame whose scene was not recognised) does not end the history; a longer
    // gap is in d.reset.
    e.reset = d.reset || !g_pass.last_count || d.count != g_pass.last_count + 1 ||
              g_pass.rw != rw || g_pass.rh != rh || g_pass.ow != ow || g_pass.oh != oh;
    bool history_reset = e.reset;
    level_change::BeforeFrame(queue, device.Get(), {e.view_id, static_cast<uint32_t>(e.quality), ow, oh}, "dx11");
    // Made on the frame on this route. Made beside the game, DLSS came after our working pictures were taken, and on a card
    // another program fills it then ran three to four times slower for good (measured twice: 21 and 24 pictures a second
    // against 44 and 49). The price: the first picture waits while NVIDIA makes it (0.3 s; seconds when a model is new).
    e.load_beside = false;
    const bool ok = dlss::Evaluate(l, e, &history_reset);
    const bool loading = !ok && dlss::Loading();
    if (ok && history_reset) {
        history::StartedOver({nr::FrameSource::Dx11, d.frame}, handover::WhyOf({e.reset != 0, d.reset != 0, d.why, !g_pass.last_count,
            g_pass.rw != rw || g_pass.rh != rh || g_pass.ow != ow || g_pass.oh != oh, true}));
    }
    if (!ok) g_pass.gap.Missed(switch_gap::Missing::Upscaler, GetTickCount64());
    // As after DLSS inside the frame: while a measured scene cut waits for its reset, the output still holds the old
    // scene, so those frames show the picture DLSS was given, enlarged. Decided on the GPU; nothing on other frames.
    if (ok) {
        D3D12_RESOURCE_BARRIER written{};
        written.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        written.UAV.pResource = out;
        l->ResourceBarrier(1, &written);
        j2::compute_flow::RecordCutShow(l, d.cut, e.color, out);
    }
    // Frame Generation on top of the smaller window: it works on the full-size picture after this upscale. Its depth and
    // motion are this frame's at render size (DLSS conventions, the same as the Fold gives it), published when this list
    // is submitted (the hooked ExecuteCommandLists below), and its picture without the interface is DLSS's output before
    // the interface is laid back on.
    if (ok && fg::WantsInputs()) {
        fg::EvalInputs fi;
        fi.engine_frame = d.frame;
        fi.picture = {nr::FrameSource::Dx11, d.frame};
        fi.depth = d.depth.Get();
        fi.motion = d.motion.Get();
        fi.render_w = rw; fi.render_h = rh;
        fi.out_w = ow; fi.out_h = oh;
        fi.jitter_x = d.jitter_x; fi.jitter_y = d.jitter_y;
        fi.mv_scale_x = d.mv_scale_x; fi.mv_scale_y = d.mv_scale_y;
        fi.mv_low_res = true;
        fi.depth_inverted = d.depth_inverted ? 1u : 0u;
        fi.mv_jittered = d.mv_jittered ? 1u : 0u;
        fi.camera_near = e.camera_near; fi.camera_far = e.camera_far;
        fi.vertical_fov = e.vertical_fov; fi.infinite_depth = e.infinite_depth;
        fi.camera_free = true;
        fi.camera_jump = d.camera_jump;
        fi.cut_word = [cut = d.cut](ID3D12GraphicsCommandList* at, ID3D12Resource* into) { return j2::compute_flow::RecordCutWord(at, cut, into); };
        fg::OnEvaluate(l, fi);
    }
    // Neural Rendering on top of the smaller window, as on the DX12 route (API parity): it works on the full-size
    // picture after this upscale, guided by this frame's depth and motion at the size drawn (the pass enlarges them).
    // Recorded on this list and published when it is submitted, like Frame Generation's inputs above. Without this the
    // pass had no inputs at Quality and Performance and stayed silent: it never started and never said why.
    if (ok && nr::WantsInputs()) {
        nr::EvalInputs ni{};
        ni.depth = d.depth.Get();
        ni.motion = d.motion.Get();
        ni.render_w = rw; ni.render_h = rh;
        ni.out_w = ow; ni.out_h = oh;
        ni.mv_scale_x = d.mv_scale_x; ni.mv_scale_y = d.mv_scale_y;
        ni.mv_low_res = 1;
        ni.depth_inverted = d.depth_inverted ? 1u : 0u;
        ni.frame = {nr::FrameSource::Dx11, d.frame};
        nr::OnEvaluate(l, ni);
    }
    // NeuralAlias Sharpening and vibrance, as after DLSS inside the frame at DLAA.
    if (ok) j2::sharpen::RecordPicture(device.Get(), g_pass.sharpening, l, out, hdr, si, kPresentRing);
    ID3D12Resource* const fg_hudfree = ok && hudfree ? present::UpscaleHudFreeTarget() : nullptr;
    if (fg_hudfree) {
        Barrier(l, out, kWrite, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Barrier(l, fg_hudfree, kRead, D3D12_RESOURCE_STATE_COPY_DEST);
        l->CopyResource(fg_hudfree, out);
        Barrier(l, fg_hudfree, D3D12_RESOURCE_STATE_COPY_DEST, kRead);
        Barrier(l, out, D3D12_RESOURCE_STATE_COPY_SOURCE, kWrite);
    }
    bool kept_out = false, measured = false;
    if (ok && hudfree) {
        kept_out = g_pass.paste.RecordScaled(l, out, frame, hudfree.Get(), rw, rh, ow, oh, out_format, si, encoding, full_drawn.Get(), full_keep.Get());
        if (kept_out) present::UpscaleHudFreeSeen();
        if (kept_out && fg_hudfree) present::UpscaleHudFreeWritten();
    }
    if (ok && split && g_pass.hud.WantsSample())
        measured = g_pass.paste.MeasureCoverage(l, frame, split.Get(), rw, rh, frame->GetDesc().Format, encoding);
    // Evidence capture, as on the DX12 route (API parity): what DLSS was given and the finished picture, interface included.
    uint32_t capture_token = 0;
    if (ok && d.capture && capture::j2::Armed()) {
        capture::j2::Planes planes;
        planes.color = e.color;
        planes.depth = e.depth;
        planes.motion = e.motion;
        planes.output = out;
        if (hudfree) planes.extra[planes.extra_count++] = {"hud_full", frame, kRead};
        capture::j2::Identity& id = *d.capture;
        id.width = rw;
        id.height = rh;
        id.color_format = static_cast<uint32_t>(e.color->GetDesc().Format);
        id.view_id = static_cast<uint32_t>(e.view_id);
        id.dlss_quality = static_cast<uint32_t>(e.quality);
        id.preset = e.preset;
        id.dlss_hdr = e.hdr;
        id.dlss_auto_exposure = e.auto_exposure;
        id.reset = history_reset;
        id.owns_present = true; // this pass's own output is the picture shown
        capture_token = capture::j2::RecordEvaluation(l, planes, id);
    }
    if (split) Barrier(l, split.Get(), kRead, D3D12_RESOURCE_STATE_COMMON);
    if (full_drawn) { Barrier(l, full_drawn.Get(), kRead, D3D12_RESOURCE_STATE_COMMON); Barrier(l, full_keep.Get(), kRead, D3D12_RESOURCE_STATE_COMMON); }
    Barrier(l, d.motion.Get(), kRead, kWrite);
    Barrier(l, frame, kRead, PRESENT);
    Barrier(l, out, kWrite, PRESENT);
    const bool closed = SUCCEEDED(l->Close());
    if (!closed || (ok && hudfree && !kept_out)) {
        capture::j2::Discard(capture_token, false); // never submitted
        return refuse(!closed ? "its list could not close" : "the interface could not be restored; keeping the complete game picture");
    }
    if (loading) return refuse("DLSS is loading beside the game; the drawn picture is stretched meanwhile");
    if (!ok) { // never submitted: `out` keeps what it had, the presenter stretches this picture
        char why[160];
        std::snprintf(why, sizeof why, "DLSS refused the frame: %s", dlss::GetStats().reason[0] ? dlss::GetStats().reason : "no reason given");
        static char said[160];
        strncpy_s(said, why, _TRUNCATE);
        return refuse(said);
    }
    g_pass.keep_depth[si] = d.depth;
    g_pass.keep_motion[si] = d.motion;
    g_pass.keep_hudfree[si] = split;
    g_pass.keep_full[si][0] = full_drawn; g_pass.keep_full[si][1] = full_keep;
    ID3D12CommandList* lists[] = {l};
    dlss::BeforeExecute(queue, 1, lists);
    {
        na::recordings::Submission submitted(queue, 1, lists);
        const observe::HostWorkScope own;
        queue->ExecuteCommandLists(1, lists);
    }
    dlss::OnExecuted(queue, 1, lists);
    // The last lists of a level kept its motion working set (over 200 MB) for as long as DLAA was on afterwards.
    na::recordings::RunsOnce(l);
    capture::j2::Submitted(capture_token, queue, d.frame);
    g_pass.value[si] = g_pass.next++;
    queue->Signal(g_pass.fence.Get(), g_pass.value[si]);
    if (measured) g_pass.hud.Submitted(g_pass.value[si], split.Get(), encoding, hud_epoch);
    if (kept_out && full_drawn) g_hud_full.fetch_add(1, std::memory_order_relaxed);
    (kept_out ? g_hud_kept_out : g_hud_through).fetch_add(1, std::memory_order_relaxed);
    g_pass.slot = (si + 1) % kPresentRing;
    g_pass.last_count = d.count;
    g_pass.rw = rw; g_pass.rh = rh; g_pass.ow = ow; g_pass.oh = oh;
    g_present_ok.fetch_add(1, std::memory_order_relaxed);
    g_present_why.store("", std::memory_order_relaxed);
    if (const uint64_t now = GetTickCount64(); g_pass.gap.WorthSaying(now, rw, rh)) {
        const auto was = g_pass.gap.Take(rw, rh);
        na::eventlog::Emit("size_gap", "api=dx11 %ux%u -> %ux%u: shown enlarged for %llu ms, %u pictures waited for the scene, %u for the upscaler",
                           rw, rh, ow, oh, static_cast<unsigned long long>(now - was.since_ms), was.scene, was.upscaler);
    } else g_pass.gap.Take(rw, rh);
    return true;
}

void PresentStatus(char* out, size_t capacity)
{
    if (!out || !capacity) return;
    const char* why = g_present_why.load(std::memory_order_relaxed);
    std::snprintf(out, capacity, "small window (DX11): DLSS at Present %llu, stretched %llu, interface kept out of DLSS %llu, through DLSS %llu, drawn at full size %llu%s%s",
                  static_cast<unsigned long long>(g_present_ok.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(g_present_refused.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(g_hud_kept_out.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(g_hud_through.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(g_hud_full.load(std::memory_order_relaxed)),
                  why && *why ? "; last: " : "", why ? why : "");
}

void ReportEffectsDeviceRemoval()
{
    ComPtr<ID3D12Device> device;
    {
        const std::unique_lock<std::mutex> lock(mutex, std::try_to_lock);
        if (lock.owns_lock()) device = State().device;
    }
    if (diag::ReportIfRemoved(device.Get())) settings::MarkSessionFailed("crash");
}

int FormatStatus(char* out, size_t capacity)
{
    // last_ms: how long ago the last frame was delivered (-1 = never). A provider-level miss leaves
    // `reason` at its last success, so this is what shows DLAA has stopped.
    const auto last = delivered_at.load(std::memory_order_relaxed);
    const long long last_ms = last ? static_cast<long long>(GetTickCount64() - last) : -1;
    // motion_supplier: delivered frames by whose motion they got. measured{}: that supplier's own
    // resets (the first picture of a pair, with the last reason code of compute_flow's Ticket::no_pair;
    // a measured scene cut), frames left alone because nothing could be measured, and jitter samples
    // kept in sequence after a frame that was not delivered.
    int n = std::snprintf(out, capacity, "native11_dlaa delivered=%llu last_ms=%lld busy=%llu slot_waits=%llu slot_wait_ms=%llu rejected=%llu preset=%u sharpness=%u raster_slot=%d history_resets{camera_cut=%llu inputs_changed=%llu frame_gap=%llu jitter_switch=%llu} "
                         "camera_cuts{reported=%llu measured_instead=%llu relative_rebindings=%llu} camera_setting=%d motion_supplier{camera=%llu measured=%llu} replay_delivered=%llu measured{reset_first_picture=%llu last_no_pair=%u reset_scene_cut=%llu unavailable=%llu jitter_kept_after_miss=%llu} "
                         "restart_ramp{frames=%u ramped=%llu} \"%s\"",
                         static_cast<unsigned long long>(delivered.load()), last_ms,
                         static_cast<unsigned long long>(busy.load()),
                         static_cast<unsigned long long>(slot_waits.load()), static_cast<unsigned long long>(slot_wait_ms.load()),
                         static_cast<unsigned long long>(rejected.load()), applied_preset.load(), applied_sharpness.load(),
                         raster_slot.load(), static_cast<unsigned long long>(resets_cut.load()),
                         static_cast<unsigned long long>(resets_changed.load()), static_cast<unsigned long long>(resets_gap.load()),
                         static_cast<unsigned long long>(resets_jitter_switch.load()),
                         static_cast<unsigned long long>(cuts_camera.load()), static_cast<unsigned long long>(cuts_measured_instead.load()),
                         static_cast<unsigned long long>(relative_rebindings.load()),
                         settings::Get().j2_camera.load(std::memory_order_relaxed),
                         static_cast<unsigned long long>(supplied_camera.load()), static_cast<unsigned long long>(supplied_measured.load()),
                         static_cast<unsigned long long>(replay_delivered.load()),
                         static_cast<unsigned long long>(resets_no_pair.load()), last_no_pair.load(),
                         static_cast<unsigned long long>(resets_measured_cut.load()),
                         static_cast<unsigned long long>(measured_unavailable.load()),
                         static_cast<unsigned long long>(jitter_kept_after_miss.load()),
                         settings::Get().j2_restart_ramp.load(std::memory_order_relaxed),
                         static_cast<unsigned long long>(restart_ramped.load()),
                         reason.load());
    // Per-stage GPU ms on this route (last/average), and the level on screen.
    if (n > 0 && static_cast<size_t>(n) + 280 < capacity) {
        const auto cs = native11::GetCoarseShadingStats();
        const int more = std::snprintf(out + n, capacity - static_cast<size_t>(n),
            " gpu_ms{motion=%.2f/%.2f fold=%.2f/%.2f dlss=%.2f/%.2f list=%.2f/%.2f samples=%llu} fold11{shown=%s asked=%s coarse_rate=%u coarse_draws=%llu coarse_frames=%llu before_lists=%llu failures=%llu sampled_motion=%llu folded_flow=%llu folded_nvidia=%llu shaders_on_surface{rewritten=%llu nothing_to_do=%llu refused=%llu}}",
            gpu_last[0].load(), gpu_avg[0].load(), gpu_last[1].load(), gpu_avg[1].load(), gpu_last[2].load(), gpu_avg[2].load(),
            gpu_last[3].load(), gpu_avg[3].load(), static_cast<unsigned long long>(gpu_samples.load()),
            na::fold::Name(na::fold::ModeFrom(g_fold_status.shown.load())), na::fold::Name(na::fold::ModeFrom(g_fold_status.asked.load())),
            cs.rate, static_cast<unsigned long long>(cs.draws), static_cast<unsigned long long>(cs.frames),
            static_cast<unsigned long long>(cs.before_lists), static_cast<unsigned long long>(cs.failures),
            static_cast<unsigned long long>(sampled_frames.load()), static_cast<unsigned long long>(folded_flow_frames.load()),
            static_cast<unsigned long long>(folded_nvidia_frames.load()),
            static_cast<unsigned long long>(cs.on_surface), static_cast<unsigned long long>(cs.on_surface_same),
            static_cast<unsigned long long>(cs.on_surface_refused));
        if (more > 0) n += more;
    }
    // The handoff cost to the 64-bit companion, as numbers, on the same line the results read.
    if (dlaa_remote::Wanted() && n > 0 && static_cast<size_t>(n) + 2 < capacity) {
        out[n++] = ' ';
        const int more = dlaa_remote::FormatStatus(out + n, capacity - static_cast<size_t>(n));
        if (more > 0) n += more;
        // How often a picture other than the shared colour was copied for the companion.
        if (static_cast<size_t>(n) + 40 < capacity) {
            const int tail = std::snprintf(out + n, capacity - static_cast<size_t>(n), " companion_shaded=%llu",
                                           static_cast<unsigned long long>(companion_shaded.load(std::memory_order_relaxed)));
            if (tail > 0) n += tail;
        }
    }
    return n;
}
bool FoldRefused(uint32_t level) { return level && g_fold_status.refused.load(std::memory_order_relaxed) == level; }
void FoldStatus(char* out, size_t capacity)
{
    // The menu runs on Present. An evaluation can hold the session lock while NVIDIA works.
    std::unique_lock<std::mutex> lock(mutex, std::try_to_lock);
    if (lock && State().last_world_level && !j2::Paused()) {
        const auto& s = State();
        const auto size = delivered_size.load();
        std::snprintf(out, capacity, "DLSS %s: world %ux%u, output %ux%u",
            s.last_world_level == 1 ? "Quality" : s.last_world_level == 2 ? "Performance" : "Balanced",
            UINT(size >> 32), UINT(size), s.optimal_w, s.optimal_h);
    } else g_fold_status.Format(out, capacity);
}

uint32_t StartFailure() { return g_start_step.load(std::memory_order_acquire); }
bool FormatMenuStatus(char* out, size_t capacity)
{
    const auto last = delivered_at.load(std::memory_order_relaxed);
    const auto size = delivered_size.load(std::memory_order_relaxed);
    const bool running = j2::Enabled() && !j2::Paused() && last && GetTickCount64() - last < 1000;
    if (running)
        std::snprintf(out, capacity, "Native DX11 DLAA running at %u x %u. %llu frames improved.%s",
                      unsigned(size >> 32), unsigned(size), static_cast<unsigned long long>(delivered.load()),
                      j2::Jitter() && raster_slot.load() < 0 ? " Jitter is waiting for a matched scene sample." : "");
    else if (j2::Paused()) {
        std::snprintf(out, capacity, "Native DX11 DLAA is off.");
    } else {
        // p47656: DLAA stopped for 36 min while this line still read "delivered" (the consumer's
        // last reason). Provider misses never reach the consumer, so name them here.
        const auto provider = native11::Stats();
        const bool provider_miss = provider.last_miss && provider.last_miss[0];
        const char* why = provider_miss ? provider.last_miss : reason.load();
        if (last)
            std::snprintf(out, capacity, "DLAA is NOT running: you are seeing the game's own picture (last DLAA frame %llu s ago). %s",
                          static_cast<unsigned long long>((GetTickCount64() - last) / 1000), why);
        else
            std::snprintf(out, capacity, "DLAA has not run yet. %s", why);
    }
    return running;
}
} // namespace na::native_d3d11
