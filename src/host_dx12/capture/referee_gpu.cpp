#include "host_dx12/capture/referee_gpu.hpp"
#include "host_dx12/diag/coverage_motion.hpp"
#include "core/picture_log.hpp"
#include "core/referee.hpp"
#include "host_dx12/background/work.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/referee_ledger.hpp"
#include "host_dx12/observe/producers.hpp"
#include "host_dx12/settings.hpp"

#include <windows.h>
#include <wrl/client.h>
#ifdef NA_HAVE_REFEREE_SHADERS
#include "referee_thumb.h"
#include "referee_raster_field.h"
#include "referee_tiles.h"
#include "referee_points.h"
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <utility>
#include <vector>
#include "core/referee_trace.hpp"
#include "core/referee_placement.hpp"
#include "core/referee_present_times.hpp"
#include "core/referee_dropout.hpp"
#include "core/referee_coverage.hpp"
#include "host_dx12/diag/referee_recovery.hpp"
#include "core/referee_mixed_raster.hpp"
#include "core/referee_inquiry.hpp"
#include "core/referee_parity.hpp"
#include "core/referee_kind.hpp"
#include "core/referee_belief.hpp"

using Microsoft::WRL::ComPtr;

namespace na::referee::gpu {
namespace {
std::atomic<bool> g_parity_seen{false}; // referee/parity-role-swap, current presentation

constexpr auto NPSR = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
enum Img : uint32_t { kPrev, kInput, kOutput, kScreen, kMotion, kPrevOutput, kPrevScreen, kImages };
constexpr uint32_t kTraceOffset = kResultFloats + 4 * kTileFloats;
constexpr uint32_t kGeometryOffset = kTraceOffset + 4 * kThumbFloats;
constexpr uint32_t kGeometryFloats = 6 * kTileFloats; // prior input, output and up to four screen origins
constexpr unsigned kFieldOffset = kGeometryOffset + kGeometryFloats;
constexpr unsigned kFieldCapacity = 192 * 108 * mixed_values;
// Adrift: a recorded copy was not handed to the card in time and may still be; nothing is asked of its pictures.
enum class Phase { Idle, PreRecorded, PreSubmitted, MainRecorded, MainSubmitted, Computing, Scoring, Retiring, Adrift, Stopped };
constexpr uint32_t kMaxToken = 0x00ffffff; // high 24 bits of the capture token
constexpr ULONGLONG kStuckMs = 3000; // a half-taken sample is given up after this
constexpr ULONGLONG kAdriftMs = 20000; // and the pictures of one that is adrift after this
constexpr unsigned kLeftBehindMost = 2, kRenewMost = 8;

struct Copy {
    ComPtr<ID3D12Resource> tex;   // the referee's own texture, NON_PIXEL_SHADER_RESOURCE between lists
    D3D12_RESOURCE_DESC desc{};
};

struct VisualEvidence {
    const void* chain = nullptr;
    uint64_t proof = 0, ordinal = 0;
    ULONGLONG at = 0;
    uint8_t losses = 0;
    bool skipped_parity = false, pending = false;
};

struct State {
    std::mutex m;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> thumb, tiles, points, raster_field;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12Resource> results, readback;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12CommandAllocator> trace_alloc;
    ComPtr<ID3D12GraphicsCommandList> trace_list;
    D3D12_COMMAND_LIST_TYPE list_type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    // One fence for each step: the earlier picture's screen may be copied on another queue than its input, and two
    // queues signalling one fence could turn it back.
    ComPtr<ID3D12Fence> pre_fence, screen_fence, main_fence, compute_fence;
    UINT64 sample_serial = 0, pre_value = 0, screen_value = 0, main_value = 0, compute_value = 0;
    bool init_tried = false, init_ok = false;
    Copy img[kImages];
    std::vector<ComPtr<ID3D12Resource>> left_behind; // pictures a recording that never came back may still write
    unsigned left_behind_times = 0, renewed = 0;
    bool scoring = false; // collect_sample reads `readback` on its own thread
    Phase phase = Phase::Idle;
    ULONGLONG phase_at = 0, next_at = 0, window_at = 0, coverage_at = 0;
    uint64_t observed_dx12 = 0, submitted_dx12 = 0, observed_dx11 = 0, submitted_dx11 = 0;
    shadow::DeliveryContinuity continuity11, continuity12;
    uint64_t pre_ordinal = 0, main_ordinal = 0;
    // When each recent present reached its endpoint, for frame-time comparison.
    // A GPU readback published later looks its own frame up here.
    PresentTimes present_times;
    uint64_t epoch = 0, pre_epoch = 0, main_epoch = 0;
    float pre_jitter[2]{}, main_jitter[2]{}, mv_scale[2]{1, 1};
    uint8_t pre_jitter_amount = 0, main_jitter_amount = 0;
    const void* swapchain = nullptr;
    const void* screen_only_source = nullptr; // a missed pair can still supply a single exact screen
    bool screen_elapsed = false, have_motion = false, invalidated = false, single_main = false;
    bool pre_trace_output = false, pre_trace_screen = false, pre_accepted = false, adjacent = false;
    bool awaiting_result = false, trace_pair = false, trial_adjacent = false, raster_adjacent = false;
    std::array<uint64_t, 4> picture_decisions{};
    bool jitter_comparison_allowed = false;
    bool main_accepted = false;
    struct ScreenInquiry {
        Inquiry inquiry;
        shadow::Context context;
        const void* chain = nullptr;
        bool settled = false;
    };
    std::array<ScreenInquiry, 2> screen_inquiries;
    bool trace_geometry = false;
    std::array<Presentation, 4> pending_presents{};
    std::atomic<bool> pending_receipt{false};
    FlickerTransition previous_transition;
    ParityRoleSwap parity; // VARIANT: referee/parity-role-swap
    uint64_t parity_at = 0;
    shadow::Context trace_context;
    const void* trace_source = nullptr;
    uint64_t trace_ordinal = 0;
    ULONGLONG trace_next_at = 0;
    bool trace_parity_skipped = false;
    struct MotionWitness {
        const void* source = nullptr;
        shadow::Context view;
        uint64_t ordinal = 0;
        uint32_t layout = 0, width = 0, height = 0;
        TileLocations locations;
        std::array<JitterVibration, kTiles> window;
        JitterVibration::Estimate reported;
        uint8_t amount = 0;
    } geometry;
    // What kind of frames this game shows (core/referee_kind.hpp): read from every sample, both APIs.
    FrameKind kind;
    const void* kind_screen = nullptr;
    // What the last scene of each route hands to the scene after it on the same swap chain: the classes it had
    // proved and those it had put back with their waits (CoverageTrial::Carry), and how often the dropout and
    // overlay watches had reached the same answer (their waits keep growing across scenes).
    struct SceneCarry {
        CoverageCarry coverage;
        unsigned dropout_rule_outs = 0, overlay_same = 0;
        bool overlay_off = false;
        bool Any() const { return coverage.Any() || dropout_rule_outs || overlay_same; }
    };
    SceneCarry coverage_carry[2]{};
    const void* coverage_carry_source[2]{};
    ULONGLONG kind_logged_at = 0;
    // Part 11: how often DLSS's history restarts on this game, and why (both routes report here).
    na::referee::RestartLedger restarts;
    ULONGLONG restarts_logged_at = 0;
    std::atomic<bool> restarts_stale{false}; // the Referee was switched off: the account starts again
    bool kind_seeded = false;
    std::atomic<bool> kind_screen_stale{false};
    const void* history_screen = nullptr;
    shadow::Context history_scene;
    uint64_t history_last_pair = 0, history_logged_at = 0;
    unsigned history_consecutive = 0;
    struct JitterControl {
        const void* source = nullptr;
        shadow::Context scene;
        uint64_t ordinal = 0;
        JitterTrial trial;
        MixedRasterField field;
        uint8_t amount = 0;
        uint64_t field_ordinal = 0;
        // VARIANT: referee/sample-locked-dropout
        DropoutWatch dropout;
        OverlayWatch overlay; // VARIANT: jitter/scene-overlays guard
        // VARIANT: referee/coverage-trial: classes of draws left off the jitter tried on the sample; this window's
        // measured pairs, black onsets/returns and lasting black cells (the trial's black guard).
        CoverageTrial coverage;
        bool coverage_hinted = false;
        uint64_t coverage_unexplained_seen = 0;
        uint32_t win_pairs = 0;
        float win_black_events = 0, win_black_cells = 0, win_black_flashes = 0;
        FlashCount flashes;
        std::array<float, FlickerTransition::count> dropout_view{};
        bool dropout_view_known = false;
        ULONGLONG dropout_observed_at = 0;
        uint64_t dropout_events = 0, dropout_logged = 0;
        bool window_mixed = false; // the window now open holds samples of the scene before
    };
    std::array<JitterControl, 2> jitter_controls;
    std::atomic<unsigned> jitter_active{0};
    std::atomic<unsigned> still_meshes_active{0}; // bit per control: its dropout watch asks for the move
    std::atomic<unsigned> overlays_off{0};        // bit per control: its overlay watch tries or keeps the earlier rule
    // The hosts' counts of every picture (NoteSceneMeshes): the card answers later, and a picture is judged by its own.
    struct MeshCounts { uint64_t overlays_moved = 0, left_unjittered = 0; };
    PictureLog<MeshCounts> meshes[2];
    std::atomic<uint64_t> left_by_class[2][kLeftClasses]{};          // the hosts' draws left off the jitter, this window
    std::atomic<uint32_t> coverage_mask[2]{};                        // classes the hosts move onto the sample
    std::atomic<uint64_t> coverage_decisions[2]{};
    std::atomic<uint64_t> coverage_unexplained[2]{}; // windows in a row of high share with no class left, added up
    std::atomic<int> coverage_last_class[2]{-1, -1}, coverage_trial[2]{-1, -1};
    std::atomic<bool> coverage_last_kept[2]{}, coverage_last_harm[2]{};
    const char* overlay_why[2]{};
    std::atomic<uint64_t> trial_sample_ticket{0};
    uint64_t trial_last_ticket = 0, trial_last_ordinal = 0;
    const void* trial_source = nullptr;
    TrialSample trial_sample;
    uint8_t trial_tools = 0, trial_applied = 0;
    uint64_t solo_screens = 0;
    uint32_t token = 0, next_token = 0;
    ComPtr<ID3D12CommandQueue> pre_queue, screen_queue, main_queue;
    const char* trace_miss = nullptr; // why this sample cannot become a traced pair (the first reason found)
    uint32_t field_size = 0;
    bool done_screen = false, done_tiles = false, done_pair = false;
    bool scaled_tiles = false;
    uint32_t padded_layouts = 0;
    uint32_t centered_in_window = 0, outside_in_window = 0;
    RegionalTiles regional_anchor;
    shadow::Context regional_context;
    const void* regional_source = nullptr;
    uint64_t regional_ordinal = 0, regional_at = 0;
    unsigned regional_streak = 0;
    float done_jitter_change = 0, done_jitter_now[2]{}, done_jitter_before[2]{};
    RestMemory rest; // what the points of a view at rest have shown so far (core/referee_rest.hpp)
    na::referee::Window window;
    shadow::Context captured_context;
    shadow::Placement observed_alternate;
    shadow::RecentSamples recent;
    TileLocations tile_locations;
    TileLocations sampled_locations;
    shadow::Context tile_context;
    const void* tile_source = nullptr;
    shadow::Context preview_context;
    bool preview_pending = false;
    const void* preview_source = nullptr;
    uint64_t preview_last = 0;
    ULONGLONG preview_at = 0;
    bool preview_exact = false;
    std::vector<VisualEvidence> visual;
    std::atomic<bool> visual_rollback{false};
    std::vector<float> data;
    Stats stats;
    bool keep_receipt = false;
    LastSample last;
};

bool same_jitter_scene(const shadow::Context& a, const shadow::Context& b)
{
    if (!(a.placement == b.placement) || a.trial_configuration != b.trial_configuration) return false;
    if (a.generation != b.generation || !a.generation || a.depth != b.depth || !a.depth) return false;
    if (a.width != b.width || a.height != b.height || a.subresource != b.subresource) return false;
    return a.color == b.color || (a.placement.path == shadow::Path::Native11 &&
        a.native_screen_proof && b.native_screen_proof);
}
State& g = *new State; // never destroyed: its D3D12 objects must not be released by the CRT at exit

unsigned jitter_index(shadow::Path path)
{
    return path == shadow::Path::Native11 ? 0 : 1;
}

// referee/coverage-trial: what this route's scene had proved is noted before its control is given up.
void remember_coverage(unsigned index)
{
    const auto& control = g.jitter_controls[index];
    if (!control.source) return;
    State::SceneCarry out;
    out.coverage = control.coverage.CarryOut();
    out.dropout_rule_outs = control.dropout.RuleOuts();
    out.overlay_same = control.overlay.SameAnswers();
    out.overlay_off = control.overlay.LastAnswerOff();
    if (!out.Any() && g.coverage_carry_source[index] == control.source) return; // an empty scene in between forgets nothing
    g.coverage_carry[index] = out;
    g.coverage_carry_source[index] = control.source;
}

// The ledger's view of this path's four controls: the value in force and whether its judge is mid-trial.
void ledger_sync(unsigned index)
{
    using na::referee::Control;
    const auto& c = g.jitter_controls[index];
    const bool dx12 = index == 1;
    // The jitter judge only looks (it changes no value of its own), so it is never an experiment here. What it moves,
    // the still meshes, is.
    na::referee_ledger::Judge(Control::JitterAmount, dx12, c.trial.Amount(), false, false, false);
    na::referee_ledger::Judge(Control::StillMeshMove, dx12, c.dropout.MoveStillMeshes() || c.trial.MoveUnjittered() ? 1u : 0u,
        c.dropout.Current() == DropoutWatch::Phase::Trial || c.trial.MoveOnTrial(), false);
    na::referee_ledger::Judge(Control::Overlays, dx12, c.overlay.OverlaysOn() ? 1u : 0u,
        c.overlay.Current() == OverlayWatch::Phase::TrialOff, false);
    // A check of a kept class ends where it began when all is well: that is not a change taken back.
    na::referee_ledger::Judge(Control::CoverageMove, dx12, c.coverage.MoveMask(), c.coverage.Current() != CoverageTrial::Phase::Watch,
        false, !c.coverage.LastWasCheck());
}

// All writers hold g.m. A trial keeps its ticket across the settling and
// measuring windows. Late completions cannot cancel another experiment.
void publish_coverage(unsigned index, uint64_t before)
{
    const auto& control = g.jitter_controls[index];
    auto& motion = CoverageMotion(index);
    if (control.coverage.TrialClass() < 0) motion.Stop();
    else if (!motion.Current()) motion.Start();
    g.coverage_mask[index].store(control.coverage.MoveMask(), std::memory_order_release);
    g.coverage_trial[index].store(control.coverage.TrialClass(), std::memory_order_release);
    ledger_sync(index);
    if (control.coverage.Decisions() != before) {
        g.coverage_last_class[index].store(control.coverage.LastClass(), std::memory_order_relaxed);
        g.coverage_last_kept[index].store(control.coverage.LastKept(), std::memory_order_relaxed);
        g.coverage_last_harm[index].store(control.coverage.LastHarm(), std::memory_order_relaxed);
        g.coverage_decisions[index].store(control.coverage.Decisions(), std::memory_order_release);
    }
}

void discard_jitter_recipes(unsigned index)
{
    CoverageMotion(index).Stop();
    g.coverage_trial[index].store(-1, std::memory_order_release);
    g.coverage_mask[index].store(0, std::memory_order_release);
    using na::referee::Control;
    for (const auto control : {Control::JitterAmount, Control::StillMeshMove, Control::Overlays, Control::CoverageMove})
        na::referee_ledger::EndScope(control, index);
}

void publish_jitter(unsigned index)
{
    if (g.jitter_controls[index].trial.NeedsReference()) g.jitter_active.fetch_or(1u << index, std::memory_order_release);
    else g.jitter_active.fetch_and(~(1u << index), std::memory_order_release);
    const auto& c = g.jitter_controls[index];
    if (c.dropout.MoveStillMeshes() || c.trial.MoveUnjittered()) g.still_meshes_active.fetch_or(1u << index, std::memory_order_release);
    else g.still_meshes_active.fetch_and(~(1u << index), std::memory_order_release);
    if (!c.overlay.OverlaysOn()) g.overlays_off.fetch_or(1u << index, std::memory_order_release);
    else g.overlays_off.fetch_and(~(1u << index), std::memory_order_release);
    g.overlay_why[index] = c.overlay.Why();
    ledger_sync(index);
}

const char* dropout_phase(DropoutWatch::Phase phase)
{
    switch (phase) {
    case DropoutWatch::Phase::Trial: return "trial";
    case DropoutWatch::Phase::Kept: return "kept";
    case DropoutWatch::Phase::RuledOut: return "ruled_out";
    default: return "watch";
    }
}

// Says what was seen and why the Referee acted: the samples the surfaces went black on, in pixels.
void log_dropout(const DropoutWatch& watch, shadow::Path path, uint64_t frame, const DropoutPair& pair)
{
    char samples[160] = "";
    int at = 0;
    for (unsigned i = 0; i < watch.BlackSamples() && at < int(sizeof samples) - 20; ++i)
        at += std::snprintf(samples + at, sizeof samples - size_t(at), "%s%.3f,%.3f", i ? " " : "",
                            watch.BlackSample(i).x, watch.BlackSample(i).y);
    na::eventlog::Emit("referee_dropout",
        "frame=%llu path=%s phase=%s move_still_meshes=%d why=\"%s\" pair{gone=%u back=%u cells=%u} onsets=%u returns=%u "
        "black_samples_px=\"%s\" trial{pairs=%u events=%u challenges=%u} recurred=%u ruled_out_in_a_row=%u looked_at_again_in_pairs=%llu",
        static_cast<unsigned long long>(frame), path == shadow::Path::Native11 ? "native11" : "dx12",
        dropout_phase(watch.Current()), watch.MoveStillMeshes() ? 1 : 0, watch.Why(), pair.gone, pair.back, pair.cells,
        watch.Onsets(), watch.Returns(), samples, watch.TrialPairs(), watch.TrialEvents(), watch.Challenges(), watch.Recurred(),
        watch.RuleOuts(), static_cast<unsigned long long>(watch.RetryIn()));
}

void log_jitter(const JitterTrial& trial, shadow::Path path, uint64_t frame)
{
    na::eventlog::Emit("referee_jitter_trial",
        "frame=%llu path=%s phase=%s strength=%u wobble_px=%.4f why=\"%s\"",
        static_cast<unsigned long long>(frame), shadow::Name(path), trial.Name(), unsigned(trial.Amount()),
        trial.Baseline(), trial.Reason());
}

auto visual_proof(uint64_t proof)
{
    return std::find_if(g.visual.begin(), g.visual.end(), [proof](const VisualEvidence& v) {
        return v.proof == proof;
    });
}

void update_visual_pending()
{
    g.visual_rollback = std::any_of(g.visual.begin(), g.visual.end(),
        [](const VisualEvidence& v) { return v.pending; });
}

void set_phase(Phase p) { g.phase = p; g.phase_at = GetTickCount64(); }
uint64_t present_clock_us()
{
    static const LONGLONG frequency = [] { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return f.QuadPart; }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return frequency > 0 ? uint64_t(now.QuadPart / frequency) * 1000000ull +
                           uint64_t(now.QuadPart % frequency) * 1000000ull / uint64_t(frequency) : 0;
}
bool enabled() { return na::settings::Get().referee_enabled.load(std::memory_order_relaxed) != 0; }
ULONGLONG every_ms()
{
    const uint32_t v = na::settings::Get().referee_every_ms.load(std::memory_order_relaxed);
    return v < 100 ? 100 : v;
}
void clear_parity_locked()
{
    g.parity.Reset();
    g.parity_at = 0;
    g_parity_seen.store(false, std::memory_order_relaxed);
}
// Nobody watches what the judges put in force any more: all of it goes back. What was proved is kept for the next start.
void put_all_back()
{
    for (unsigned i = 0; i < g.jitter_controls.size(); ++i) {
        remember_coverage(i);
        discard_jitter_recipes(i);
    }
    g.jitter_controls = {};
    g.jitter_active.store(0, std::memory_order_release);
    g.still_meshes_active.store(0, std::memory_order_release);
    g.overlays_off.store(0, std::memory_order_release);
    g.geometry = {};
}
bool anything_in_force()
{
    return g.jitter_active.load(std::memory_order_acquire) || g.still_meshes_active.load(std::memory_order_acquire) ||
        g.overlays_off.load(std::memory_order_acquire) || g.coverage_mask[0].load(std::memory_order_acquire) ||
        g.coverage_mask[1].load(std::memory_order_acquire);
}
// For good on this device (renew()).
void stop(const char* why)
{
    clear_parity_locked();
    put_all_back();
    set_phase(Phase::Stopped);
    g.stats.stopped = true;
    g.stats.running = false;
    std::snprintf(g.stats.why, sizeof g.stats.why, "%s", why);
    na::eventlog::Emit("referee_state", "stopped why=\"%s\"", why);
}

DXGI_FORMAT view_format(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_FLOAT;
    default: return f;
    }
}
bool readable(DXGI_FORMAT f)
{
    switch (view_format(f)) {
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT: case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R32_FLOAT:
        return true;
    default: return false;
    }
}

void retire();
void reset_evidence_locked();

// VARIANT: referee/a-new-device-is-a-new-start (2026-12-27)
// The pictures are made on another device than the one everything here belongs to: a game (or our own route) made it anew
// after a lost device or a change of screen. Until now that ended the Referee for the rest of the run. True: the old
// objects are gone and init() makes them again. Only when nothing of the old ones can still be in use.
bool renew(ID3D12Device* dev)
{
    if (!g.init_tried || g.device.Get() == dev) return true;
    const bool idle = g.phase == Phase::Idle ||
        (g.phase == Phase::Stopped && (!g.init_ok || !g.device || FAILED(g.device->GetDeviceRemovedReason())));
    if (!idle || g.scoring || g.renewed >= kRenewMost) return false;
    ++g.renewed;
    put_all_back();
    reset_evidence_locked();
    for (auto& c : g.img) c = {};
    g.left_behind.clear();
    g.thumb.Reset(); g.tiles.Reset(); g.points.Reset(); g.raster_field.Reset();
    g.root.Reset(); g.heap.Reset(); g.results.Reset(); g.readback.Reset();
    g.list.Reset(); g.alloc.Reset(); g.trace_list.Reset(); g.trace_alloc.Reset();
    g.pre_queue.Reset(); g.screen_queue.Reset(); g.main_queue.Reset();
    g.pre_fence.Reset(); g.screen_fence.Reset(); g.main_fence.Reset(); g.compute_fence.Reset();
    g.pre_value = g.screen_value = g.main_value = g.compute_value = 0;
    g.token = 0;
    g.swapchain = nullptr;
    g.invalidated = g.awaiting_result = g.trace_pair = g.raster_adjacent = g.trial_adjacent = false;
    g.device.Reset();
    g.init_tried = g.init_ok = false;
    g.stats.stopped = false;
    g.stats.why[0] = 0;
    set_phase(Phase::Idle);
    na::eventlog::Emit("referee_state", "the pictures are made on a new device: starting again on it (%u)", g.renewed);
    return true;
}

bool init(ID3D12Device* dev)
{
    if (g.init_tried && g.device.Get() != dev && !renew(dev)) {
        // A sample is under way on the old device: it is given up first, and this is asked again.
        if (g.phase == Phase::PreSubmitted || g.phase == Phase::MainSubmitted) retire();
        return false;
    }
    if (g.init_tried) return g.init_ok && g.phase != Phase::Stopped;
    g.init_tried = true;
    g.device = dev;
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kImages, 0, 0, 0};
    D3D12_ROOT_PARAMETER p[3]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants = {0, 0, 12 + kTiles};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[1].DescriptorTable = {1, &range};
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[2].Descriptor = {0, 0};
    D3D12_ROOT_SIGNATURE_DESC rd{3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> sig, err;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
        FAILED(dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g.root)))) {
        stop("the referee's root signature could not be made");
        return false;
    }
#ifdef NA_HAVE_REFEREE_SHADERS
    const D3D12_SHADER_BYTECODE shaders[] = {
        {referee_thumb, sizeof referee_thumb},
        {referee_tiles, sizeof referee_tiles},
        {referee_points, sizeof referee_points},
        {referee_raster_field, sizeof referee_raster_field}
    };
    ComPtr<ID3D12PipelineState>* psos[] = {&g.thumb, &g.tiles, &g.points, &g.raster_field};
    for (unsigned i = 0; i < std::size(psos); ++i) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = g.root.Get();
        pd.CS = shaders[i];
        if (FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(psos[i]->ReleaseAndGetAddressOf())))) {
            if (i + 1 == std::size(psos)) {
                na::eventlog::Emit("referee_state", "local raster scan unavailable on this device");
                continue;
            }
            stop("the referee's card programs could not be made");
            return false;
        }
    }
#else
    stop("the referee shaders were unavailable at build time");
    return false;
#endif
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kImages, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    const UINT64 bytes = UINT64(kFieldOffset + kFieldCapacity) * sizeof(float);
    auto buffer = [&](D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags, ComPtr<ID3D12Resource>& r) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = type;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = bytes;
        d.Height = d.DepthOrArraySize = d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = flags;
        return SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)));
    };
    if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.heap))) ||
        !buffer(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, g.results) ||
        !buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE, g.readback) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.pre_fence))) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.screen_fence))) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.main_fence))) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.compute_fence)))) {
        stop("the referee's buffers could not be made");
        return false;
    }
    g.init_ok = true;
    g.stats.running = true;
    g.window_at = GetTickCount64();
    na::eventlog::Emit("referee_state", "started every_ms=%llu (sampling picture, result, motion, jitter)",
                       static_cast<unsigned long long>(every_ms()));
    return true;
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
    D3D12_RESOURCE_BARRIER x{};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition.pResource = r;
    x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    x.Transition.StateBefore = a;
    x.Transition.StateAfter = b;
    return x;
}

// The backend supplies a valid top-left rectangle. Scratch textures contain just that rectangle.
bool ensure(Img which, ID3D12Resource* src, uint32_t width = 0, uint32_t height = 0)
{
    const D3D12_RESOURCE_DESC s = src->GetDesc();
    if (s.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || s.SampleDesc.Count != 1 ||
        s.DepthOrArraySize != 1 || s.MipLevels != 1 || !readable(s.Format)) return false;
    if (!width) width = static_cast<uint32_t>(s.Width);
    if (!height) height = s.Height;
    if (width > s.Width || height > s.Height) return false;
    Copy& c = g.img[which];
    if (c.tex && c.desc.Width == width && c.desc.Height == height && c.desc.Format == s.Format) return true;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{view_format(s.Format), {}, {}};
    D3D12_FEATURE_DATA_FORMAT_INFO info{s.Format, 0};
    if (FAILED(g.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &info, sizeof info)) || info.PlaneCount != 1 ||
        FAILED(g.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)) ||
        !(support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD)) return false;
    c.tex.Reset();
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = width;
    d.Height = height;
    d.DepthOrArraySize = d.MipLevels = 1;
    d.Format = s.Format;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    if (FAILED(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, NPSR, nullptr, IID_PPV_ARGS(&c.tex)))) return false;
    c.desc = d;
    return true;
}

// src (in `state`) -> our texture, in `l`. Both end in the states they started in.
void copy(ID3D12GraphicsCommandList* l, Img which, ID3D12Resource* src, D3D12_RESOURCE_STATES state)
{
    ID3D12Resource* dst = g.img[which].tex.Get();
    D3D12_RESOURCE_BARRIER b[3]{};
    UINT n = 0;
    if (state & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        b[n].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        b[n++].UAV.pResource = src;
    }
    if (state != D3D12_RESOURCE_STATE_COPY_SOURCE) b[n++] = transition(src, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    b[n++] = transition(dst, NPSR, D3D12_RESOURCE_STATE_COPY_DEST);
    l->ResourceBarrier(n, b);
    D3D12_TEXTURE_COPY_LOCATION from{}, to{};
    from.pResource = src;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.pResource = dst;
    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    const auto& extent = g.img[which].desc;
    const D3D12_BOX box{0, 0, 0, static_cast<UINT>(extent.Width), extent.Height, 1};
    l->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
    n = 0;
    if (state != D3D12_RESOURCE_STATE_COPY_SOURCE) b[n++] = transition(src, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    b[n++] = transition(dst, D3D12_RESOURCE_STATE_COPY_DEST, NPSR);
    l->ResourceBarrier(n, b);
}

void forget_kind_screen_locked()
{
    g.history_screen = nullptr;
    g.history_consecutive = 0;
    g.history_last_pair = g.history_logged_at = 0;
    na::referee_ledger::CancelRecipe(Control::SceneTraits, kLaneShared, g.kind.Traits());
    g.kind.ForgetScreen();
    g.kind_screen = nullptr;
    na::referee::belief::ClearInterface();
    na::referee::belief::Publish(g.kind.Traits(), -1.f);
}

void emit_window(bool force)
{
    const ULONGLONG now = GetTickCount64();
    const uint32_t log_s = na::settings::Get().referee_log_s.load(std::memory_order_relaxed);
    if (!g.window.samples || (!force && now - g.window_at < ULONGLONG(log_s < 1 ? 1 : log_s) * 1000)) return;
    char line[2048];
    const auto verdicts = na::referee::Judge(g.window);
    na::referee::Format(line, sizeof line, g.window, verdicts);
    na::eventlog::Emit("referee", "%s centered_screen_samples=%u picture_outside_screen_own_cells_samples=%u", line, g.centered_in_window,
                       g.outside_in_window);
    {   // What the Referee believes about this game's frames: said when it changes, and once a minute.

        const bool changed = g.kind.Close();
        // The notice board other libraries read (core/referee_belief.hpp): the HUD-free picture's judge, both APIs.
        na::referee::belief::Publish(g.kind.Traits(), g.kind.Windows() ? g.kind.Last().value[unsigned(Trait::Interface)] : -1.f);
        if (changed) na::referee_ledger::ObserveRecipe(Control::SceneTraits, kLaneShared, g.kind.Traits());
        if (changed || now - g.kind_logged_at >= 60000) {
            char kind[512];
            g.kind.Format(kind, sizeof kind);
            na::eventlog::Emit("referee_kind", "%s changed=%d", kind, changed ? 1 : 0);
            g.kind_logged_at = now;
        }
    }
    {   // VARIANT: referee/coverage-trial: one window of the scene on screen.
        const unsigned index = jitter_index(g.captured_context.placement.path);
        auto& control = g.jitter_controls[index];
        const auto& t = g.window.total;
        const uint32_t decided = t.jitter_follows + t.jitter_reverse + t.jitter_none;
        CoverageWindow cw;
        // On points at rest only (core/referee_coverage.hpp, still-share).
        cw.judged = verdicts.motion != na::referee::Verdict::Fail && verdicts.picture != na::referee::Verdict::Fail && g.window.RestJudged();
        cw.failed_check = verdicts.motion == na::referee::Verdict::Fail ||
            verdicts.picture == na::referee::Verdict::Fail || verdicts.result == na::referee::Verdict::Fail ||
            (decided >= 32 && t.jitter_reverse * 2 > decided);
        cw.share = g.window.OffTheJitter();
        cw.black_events = control.win_pairs ? control.win_black_events / float(control.win_pairs) : 0.f;
        cw.black_cells = control.win_pairs ? control.win_black_cells / float(control.win_pairs) : 0.f;
        cw.black_flashes = control.win_pairs ? control.win_black_flashes / float(control.win_pairs) : 0.f;
        cw.black_measured = control.win_pairs != 0;
        cw.dark = g.kind.Has(Trait::Dark); // black is the picture here: only flashes of black count against a class
        for (unsigned c = 0; c < kLeftClasses; ++c) cw.left[c] = g.left_by_class[index][c].exchange(0, std::memory_order_relaxed);
        control.win_pairs = 0;
        control.win_black_events = control.win_black_cells = control.win_black_flashes = 0;
        if (!control.coverage_hinted) {
            control.coverage_hinted = true;
            na::referee::memory::Apply(control.coverage, index);
        }
        // A new source may arrive before it can provide its first screen pair.
        // Do not spend a pending confirmation from the old scene on that source.
        const bool same_scene = control.source && control.source == g.swapchain &&
            same_jitter_scene(control.scene, g.captured_context);
        cw.confirmed_wobble = same_scene && control.trial.ClassTrialFresh(now, CoverageTrial::kEvidenceMs);
        control.trial.ClassTrialTaken();
        // Nor judge one that began in this window: some of its samples, and draws counted, were the old scene's.
        if (std::exchange(control.window_mixed, false) || (control.source && !same_scene)) cw.judged = cw.failed_check = false;
        const uint64_t before = control.coverage.Decisions();
        // One experiment at a time: the trial begins only when no other judge is in the middle of one.
        const auto permission = na::referee_ledger::Permission(na::referee::Control::CoverageMove, index);
        const bool expired = na::referee_ledger::Expired(na::referee::Control::CoverageMove, index) ||
            (control.coverage.TrialClass() >= 0 && !same_scene);
        const bool current = na::referee_ledger::SampleFor(na::referee::Control::CoverageMove,
            index, g.picture_decisions[unsigned(na::referee::Control::CoverageMove)]);
        const bool coverage_changed = CoverageMotion(index).Failed() ? control.coverage.RejectMotion(now) :
            expired ? control.coverage.CancelTrial(now) :
            current && control.coverage.Observe(cw, now, permission);
        if (const uint64_t unexplained = control.coverage.Unexplained(); unexplained != control.coverage_unexplained_seen) {
            // A new scene starts its count again: only a rise is passed on.
            if (unexplained > control.coverage_unexplained_seen) g.coverage_unexplained[index].fetch_add(1, std::memory_order_relaxed);
            control.coverage_unexplained_seen = unexplained;
        }
        if (!control.coverage.HeldBack()) na::referee_ledger::Withdraw(na::referee::Control::CoverageMove, index);
        if (!coverage_changed && control.coverage.HeldBack()) ledger_sync(index);
        if (coverage_changed) {
            publish_coverage(index, before);
            char left[400] = "";
            int at = 0;
            for (unsigned c = 0; c < kLeftClasses && at < int(sizeof left) - 32; ++c)
                at += std::snprintf(left + at, sizeof left - size_t(at), "%s%s=%llu", c ? " " : "", LeftClassName(c),
                                    static_cast<unsigned long long>(cw.left[c]));
            na::eventlog::Emit("referee_coverage_trial",
                "path=%s phase=%s trial=%s moved_mask=0x%02x share_pct=%.3f judged=%d baseline_pct=%.3f measured_pct=%.3f "
                "black{events_per_pair=%.3f lasting_cells_per_pair=%.3f flashes_per_pair=%.3f dark_picture=%d} left{%s} why=\"%s\"",
                index == 0 ? "native11" : "dx12", control.coverage.Name(), LeftClassName(unsigned(control.coverage.TrialClass())),
                control.coverage.MoveMask(), cw.share * 100.f, cw.judged ? 1 : 0, control.coverage.Baseline() * 100.f,
                control.coverage.Measured() * 100.f, cw.black_events, cw.black_cells, cw.black_flashes, cw.dark ? 1 : 0, left,
                control.coverage.Why());
        }
    }
    if (g.preview_pending) {
        uint64_t first;
        const auto evidence = g.recent.For(g.preview_context, first);
        const auto choice = g.recent.Choose(evidence);
        na::eventlog::Emit("referee_choice",
                           "mode=preview first=%llu last=%llu current=%s generation=%llu samples=%u output=%u input=%u action=%s candidate=%s boundary=%llu why=\"%s\"",
                           static_cast<unsigned long long>(first), static_cast<unsigned long long>(g.preview_last),
                           shadow::Name(evidence.context.placement.path),
                           static_cast<unsigned long long>(evidence.context.generation), evidence.measured.samples,
                           evidence.measured.output_frames, evidence.measured.input_frames, choice.action,
                           shadow::Name(choice.candidate.path), static_cast<unsigned long long>(choice.candidate.boundary), choice.reason);
        g.preview_pending = false;
    }
    ++g.stats.logged;
    g.window = na::referee::Window();
    g.centered_in_window = 0;
    g.outside_in_window = 0;
    g.window_at = now;
}

bool completed(ID3D12Fence* fence, UINT64 value)
{
    if (!value) return true;
    const UINT64 done = fence->GetCompletedValue();
    if (done == UINT64_MAX) { stop("the device was removed"); return false; }
    return done >= value;
}

void retire()
{
    g.token = 0;
    set_phase(Phase::Retiring);
}

uint32_t sample_floats()
{
    if (g.field_size) return kFieldOffset + g.field_size;
    if (g.jitter_comparison_allowed) return kGeometryOffset + (2 + (std::max)(1u, g.padded_layouts)) * kTileFloats;
    if (g.trace_pair) return kGeometryOffset;
    return kResultFloats + g.padded_layouts * kTileFloats;
}

void inquire_delivered_picture(shadow::ScreenVote vote, uint64_t now)
{
    if (g.invalidated || !g.main_accepted || !g.preview_exact || g.main_epoch != g.epoch ||
        g.captured_context.placement.path == shadow::Path::None || vote == shadow::ScreenVote::Unknown) return;
    auto& question = g.screen_inquiries[jitter_index(g.captured_context.placement.path)];
    constexpr Unknown unknown = Unknown::DidEffectReachWorld;
    const auto emit = [&](const char* event, const char* why) {
        char line[160];
        question.inquiry.Format(line, sizeof line);
        na::eventlog::Emit("referee_inquiry", "pid=%lu path=%s frame=%llu event=\"%s\" %s cost_ms=unmeasured why=\"%s\"",
            GetCurrentProcessId(), shadow::Name(g.captured_context.placement.path),
            static_cast<unsigned long long>(g.main_ordinal), event, line, why);
    };
    const bool new_context = question.chain != g.swapchain || !question.context.SameTemporalSequence(g.captured_context);
    if (new_context || !question.inquiry.Chosen(unknown) ||
        (question.inquiry.Chosen(unknown)->id == 1 && vote == shadow::ScreenVote::Output)) {
        question = {};
        question.chain = g.swapchain;
        question.context = g.captured_context;
        question.inquiry.Open(unknown, {{0, .5f, true}, {1, .5f, true}});
        question.inquiry.Choose(0);
        emit("opened", "the requested effect has a scene recording; its delivery still needs an accepted picture");
        constexpr std::array<Check, 1> checks{{{0, 0.f, 3, true, Control::WorldRoute}}};
        if (question.inquiry.Next(checks) >= 0)
            emit("check chosen", "compare the accepted screen against the evaluated result and its original input");
    }
    const bool output = vote == shadow::ScreenVote::Output;
    const uint8_t supported = Inquiry::Bit(output ? 0u : 1u);
    const uint8_t contradicted = output ? 0 : Inquiry::Bit(0);
    if (question.inquiry.Result(0, supported, contradicted, now))
        emit("choice withdrawn", "the accepted pixels matched the input rather than the evaluated result");
    const auto* choice = question.inquiry.Chosen(unknown);
    if (choice && !choice->on_probation && !question.settled) {
        question.settled = true;
        emit("settled", choice->id == 0 ? "three accepted comparisons support delivery to the observed world region" :
                                        "three accepted comparisons support the original picture in the observed region");
    }
}

void collect_sample()
{
    void* p = nullptr;
    D3D12_RANGE r{0, SIZE_T(sample_floats()) * sizeof(float)};
    const bool mapped = SUCCEEDED(g.readback->Map(0, &r, &p)) && p;
    na::referee::SampleScore score;
    uint32_t layout = 0;
    bool scaled_matches = false;
    TileLocations suggested_tiles;
    bool relocate = false;
    FlickerTransition transition;
    TrialSample trial;
    bool trial_valid = false;
    RegionalTiles regions;
    std::vector<float> raster_field;
    std::array<JitterDisplacement, kTiles> geometry{};
    if (mapped) {
        const auto* samples = static_cast<const float*>(p);
        const auto* padded = samples + kResultFloats;
        layout = RegisterScreenTiles(samples, padded, g.padded_layouts, scaled_matches);
        const float* screen_tiles = layout ? padded + (layout - 1) * kTileFloats : nullptr;
        const bool comparable = g.scaled_tiles || scaled_matches || layout != 0;
        Sample observations{samples, g.done_screen, comparable, g.done_pair, g.done_jitter_change, screen_tiles};
        observations.rest = &g.rest;
        std::copy(g.done_jitter_now, g.done_jitter_now + 2, observations.jitter_now);
        std::copy(g.done_jitter_before, g.done_jitter_before + 2, observations.jitter_before);
        if (g.kind_screen_stale.exchange(false, std::memory_order_acq_rel) ||
            (g.done_screen && g.kind_screen && g.kind_screen != g.swapchain)) {
            forget_kind_screen_locked();
        }
        if (g.done_screen) g.kind_screen = g.swapchain;
        score = na::referee::Score(observations);
        if (g.done_screen && g.done_pair && g.preview_exact && !g.invalidated) {
            const auto history = ScoreTransientHistory(samples + BlockOffset(kPoints));
            const auto now = GetTickCount64();
            const bool same = g.history_screen == g.swapchain && g.history_scene.SameTemporalSequence(g.captured_context);
            if (!same || now - g.history_last_pair > 6500) {
                g.history_consecutive = 0;
                g.history_logged_at = 0;
            }
            g.history_screen = g.swapchain;
            g.history_scene = g.captured_context;
            g.history_last_pair = now;
            if (history.Present()) {
                g.history_consecutive = (std::min)(g.history_consecutive + 1, 3u);
                if (g.history_consecutive == 3 && (!g.history_logged_at || now - g.history_logged_at >= 15000)) {
                    g.history_logged_at = now;
                    na::eventlog::Emit("referee_transient_history",
                                       "frame=%llu departed=%u retained=%u why=\"Old highlights remain after the current scene lost them. Check for a separate effects pass before choosing a reconstruction point.\"",
                                       static_cast<unsigned long long>(g.main_ordinal), history.departed, history.retained);
                }
            } else {
                g.history_consecutive = 0;
            }
        }
        if (!g.kind_seeded) {
            g.kind_seeded = true;
            const uint32_t remembered = na::referee::memory::RememberedKind();
            if (remembered) {
                g.kind.Seed(remembered);
                na::referee::belief::Publish(g.kind.Traits(), -1.f);
                char kind[512];
                g.kind.Format(kind, sizeof kind);
                na::eventlog::Emit("referee_kind", "%s changed=1 why=\"remembered from earlier launches of this game; measured again from now on\"", kind);
            }
        }
        g.kind.Add(samples, g.done_screen, g.done_pair, uint32_t(g.img[kInput].desc.Width), uint32_t(g.img[kInput].desc.Height), score);
        // Judge the current screen outside its panels and bars using the same
        // mask for both candidates. An empty comparison stays unknown.
        if (g.done_screen && g.kind.ComparesOutsideOwnCells()) {
            score.picture = g.kind.PictureOutsideOwnCells(samples, kThumbInput);
            score.picture_output = g.kind.PictureOutsideOwnCells(samples, kThumbOutput);
            if (std::isfinite(score.picture)) ++g.outside_in_window;
        }
        shadow::ScreenVote vote = shadow::ScreenVote::Unknown;
        if (g.done_screen && comparable && (!g.padded_layouts || layout || scaled_matches) &&
            (g.trial_adjacent || g.raster_adjacent || (score.local.input && score.local.output))) {
            TileVotes local;
            const auto width = uint32_t((std::min)(g.img[kInput].desc.Width, g.img[kScreen].desc.Width));
            const auto height = (std::min)(g.img[kInput].desc.Height, g.img[kScreen].desc.Height);
            vote = shadow::DistinguishTrialOutput(score, observations, width, height, g.sampled_locations, &local);
            regions.Set(local, width, height, g.sampled_locations);
            const float* presented = screen_tiles ? screen_tiles : samples + BlockOffset(kTileScreen);
            for (unsigned i = 0; i < kTiles; ++i) if (regions.output & (1u << i))
                regions.detail[i] = EdgeEnergy(presented + i * kTile * kTile, kTile, kTile);
        }
        if (g.trace_pair && (!g.padded_layouts || layout)) {
            if (g.adjacent)
                transition = LocateTransition(samples + kTraceOffset, samples + BlockOffset(kThumbInput),
                    g.padded_layouts ? samples + kTraceOffset + 3 * kThumbFloats : nullptr,
                    g.captured_context.recovery_region, g.captured_context.recovery_floor);
            if (g.trial_adjacent || g.raster_adjacent) {
                const float* screen = g.padded_layouts ? samples + kTraceOffset + 3 * kThumbFloats : samples + BlockOffset(kThumbScreen);
                trial_valid = MeasureTrialScreen(samples + kTraceOffset + 2 * kThumbFloats, screen, trial);
                trial.comparable = trial_valid;
                trial.ordinal = g.trial_adjacent ? g.main_ordinal : 0;
                trial.context = g.captured_context;
                trial.alternate = g.observed_alternate;
                trial.configuration = g.captured_context.trial_configuration;
                trial.width = uint32_t(g.img[kScreen].desc.Width);
                trial.height = g.img[kScreen].desc.Height;
                trial.layout = layout;
                trial.origin = transition;
                trial.tools = g.trial_tools;
                trial.applied = g.trial_applied;
                if (g.have_motion && score.textured >= 64) {
                    const float* points = samples + BlockOffset(kPoints);
                    float total = 0;
                    unsigned count = 0;
                    for (unsigned i = 0; i < kGridW * kGridH; ++i) {
                        const float* point = points + i * kPointValues;
                        if (point[kStill] < 0 || point[kContrast] < Params{}.point_contrast) continue;
                        total += point[kFollows];
                        ++count;
                    }
                    if (count) trial.motion_error = total / count;
                }
                trial.tiles = regions;
                trial.bypassed = vote == shadow::ScreenVote::Input;
                trial.delivered = vote == shadow::ScreenVote::Output;
            }
            if (g.trace_geometry && trial.delivered && trial.screen_structure >= .90f && g.field_size)
                raster_field.assign(samples + kFieldOffset, samples + kFieldOffset + g.field_size);
            if (g.jitter_comparison_allowed && trial.delivered && trial.screen_structure >= .90f) {
                const float* earlier = samples + kGeometryOffset;
                const float* earlier_screen = earlier + (2 + (layout ? layout - 1 : 0)) * kTileFloats;
                const float* present = screen_tiles ? screen_tiles : samples + BlockOffset(kTileScreen);
                for (unsigned i = 0; i < kTiles; ++i) {
                    if (!(regions.output & (1u << i))) continue;
                    const unsigned at = i * kTile * kTile;
                    geometry[i] = {
                        MeasureTileShift(earlier + at, samples + BlockOffset(kTileInput) + at),
                        MeasureTileShift(earlier + kTileFloats + at, samples + BlockOffset(kTileOutput) + at),
                        MeasureTileShift(earlier_screen + at, present + at),
                        g.main_jitter[0] - g.pre_jitter[0], g.main_jitter[1] - g.pre_jitter[1]};
                }
            }
        }
        // VARIANT: referee/shared-texture-probes
        const bool ambiguous = g.done_tiles && score.tiles_textured >= kTiles / 2 &&
            score.tiles_input + score.tiles_output < 2 && !trial.delivered && !trial.bypassed;
        relocate = g.done_tiles && (score.tiles_textured < kTiles / 2 || ambiguous);
        // Probes are never moved under the screen's own cells (a panel's text over scene texture is not shared detail).
        if (relocate) suggested_tiles = FindTexturedTiles(samples, ambiguous, g.sampled_locations,
                                                          g.kind.OwnCells().empty() ? nullptr : g.kind.OwnCells().data());
        bool keep_receipt;
        {
            std::lock_guard<std::mutex> lock(g.m);
            keep_receipt = g.keep_receipt;
        }
        if (keep_receipt) {
            g.data.assign(samples, samples + kResultFloats);
            if (screen_tiles) std::copy_n(screen_tiles, kTileFloats, g.data.data() + BlockOffset(kTileScreen));
        }
        const D3D12_RANGE none{0, 0};
        g.readback->Unmap(0, &none);
    }
    std::lock_guard<std::mutex> lock(g.m);
    if (mapped) {
        FlickerStage trace = FlickerStage::Unknown;
        if (g.trace_geometry && enabled() && g.preview_exact && !g.invalidated && g.main_epoch == g.epoch) {
            auto& w = g.geometry;
            const auto& scene = g.captured_context;
            const uint8_t amount = g.pre_jitter_amount == g.main_jitter_amount ? g.main_jitter_amount : 0;
            if (w.source != g.swapchain || !w.view.SameTemporalSequence(g.captured_context) ||
                w.layout != layout || w.width != g.img[kScreen].desc.Width || w.height != g.img[kScreen].desc.Height ||
                w.amount != amount ||
                g.main_ordinal <= w.ordinal || g.main_ordinal - w.ordinal > 240 ||
                !std::equal(std::begin(w.locations.cell), std::end(w.locations.cell), std::begin(g.sampled_locations.cell))) {
                w = {};
                w.source = g.swapchain;
                w.view = g.captured_context;
                w.layout = layout;
                w.width = uint32_t(g.img[kScreen].desc.Width);
                w.height = g.img[kScreen].desc.Height;
                w.locations = g.sampled_locations;
                w.amount = amount;
            }
            w.ordinal = g.main_ordinal;
            unsigned tile = 0;
            JitterVibration::Estimate best;
            for (unsigned i = 0; i < kTiles; ++i) {
                if (!g.jitter_comparison_allowed) break;
                w.window[i].Add(geometry[i]);
                const auto current = w.window[i].Measure(false);
                if (current.valid && (!best.valid || (current.locked && !best.locked) ||
                    (current.locked == best.locked && std::fabs(current.shift) > std::fabs(best.shift)))) {
                    tile = i;
                    best = current;
                }
            }
            if (best.valid && (!w.reported.valid || best.locked != w.reported.locked ||
                std::fabs(best.shift - w.reported.shift) >= .03f)) {
                w.reported = best;
                na::eventlog::Emit("referee_jitter_geometry",
                    "frame=%llu tile_xy=%d,%d samples=%u phase_residual_screen_px=%.4f phase_residual_dlaa_px=%.4f locked=%u",
                    (unsigned long long)g.main_ordinal, regions.at[tile].x, regions.at[tile].y,
                    w.window[tile].count, best.shift, w.window[tile].Measure(true).shift, unsigned(best.locked));
            }
            // Keep the layer/region, settings and recording scope stable
            // throughout the comparison. Other live recovery tools own
            // their own frames and cannot supply evidence for this test.
            if (amount && scene.placement.path != shadow::Path::None && trial.screen_structure >= .90f &&
                (trial.delivered || trial.bypassed) && !g.trial_applied && RouteTrial::WatchTicket(scene.trial_ticket)) {
                const unsigned index = jitter_index(scene.placement.path);
                auto& control = g.jitter_controls[index];
                if (control.source != g.swapchain || !same_jitter_scene(control.scene, scene)) {
                    // A result belongs to the scene that supplied its evidence. The classes of draws it had
                    // proved go with the game picture to the next scene, on probation.
                    remember_coverage(index);
                    discard_jitter_recipes(index);
                    control = {};
                    control.source = g.swapchain;
                    control.scene = scene;
                    control.window_mixed = g.window.samples != 0;
                    g.rest.Forget();
                    for (auto& left : g.left_by_class[index]) left.store(0, std::memory_order_relaxed);
                    if (g.coverage_carry_source[index] == g.swapchain && g.coverage_carry[index].Any()) {
                        const State::SceneCarry& from = g.coverage_carry[index];
                        control.coverage.Carry(from.coverage, GetTickCount64());
                        control.dropout.CarryRuleOuts(from.dropout_rule_outs);
                        control.overlay.CarrySameAnswers(from.overlay_same, from.overlay_off);
                        g.coverage_mask[index].store(control.coverage.MoveMask(), std::memory_order_release);
                        uint32_t waiting = 0;
                        for (unsigned c = 0; c < kLeftClasses; ++c)
                            if (control.coverage.VerdictOf(c) == CoverageTrial::Verdict::Still) waiting |= 1u << c;
                        na::eventlog::Emit("referee_coverage_trial", "path=%s phase=watch carried_mask=0x%02x still_waiting_mask=0x%02x "
                            "dropout_rule_outs=%u overlay_same_answers=%u why=\"%s\"",
                            index == 0 ? "native11" : "dx12", control.coverage.Carried(), waiting, from.dropout_rule_outs, from.overlay_same,
                            control.coverage.Carried() ? control.coverage.Why() : "what the scene before this one had learned goes with the game picture");
                    }
                    publish_jitter(index);
                }
                control.ordinal = g.main_ordinal;
                using na::referee::Control;
                const bool move_expired = na::referee_ledger::Expired(Control::StillMeshMove, index);
                const bool overlay_expired = na::referee_ledger::Expired(Control::Overlays, index);
                if (move_expired || overlay_expired) {
                    if (move_expired) { control.trial.CancelMove(); control.dropout.CancelTrial(); }
                    if (overlay_expired) control.overlay.CancelTrial();
                    na::eventlog::Emit("referee_expired", "lane=%u still_mesh=%d overlays=%d why=\"the comparison deadline expired; the previous policy is restored\"",
                        index, move_expired, overlay_expired);
                    publish_jitter(index);
                }
                // VARIANT: referee/sample-locked-dropout
                // Every measured pair of this scene is looked at, whatever the strength trial is doing.
                if (trial.delivered && !raster_field.empty()) {
                    const auto pair = CountDropouts(raster_field.data(), unsigned(raster_field.size() / mixed_values),
                                                    mixed_values, mixed_black_before, mixed_black_now);
                    const bool same_view = control.dropout_view_known && SameJitterPicture(control.dropout_view, trial.image);
                    ++control.win_pairs;
                    control.win_black_events += pair.Any() ? 1.f : 0.f;
                    control.win_black_cells += float(pair.black);
                    const bool flash = control.flashes.Note(pair, same_view);
                    if (flash) control.win_black_flashes += 1.f;
                    // Surfaces a moved class turns black are looked for on every pair, not once a window.
                    if (control.coverage.TrialClass() >= 0 && na::referee_ledger::SampleFor(na::referee::Control::CoverageMove,
                            index, g.picture_decisions[unsigned(na::referee::Control::CoverageMove)])) {
                        const uint64_t before = control.coverage.Decisions();
                        if (control.coverage.NotePair(pair.Any(), float(pair.black), flash, g.kind.Has(Trait::Dark), GetTickCount64())) {
                            publish_coverage(index, before);
                            na::eventlog::Emit("referee_coverage_trial", "path=%s phase=watch moved_mask=0x%02x black_on_a_pair=1 why=\"%s\"",
                                               index == 0 ? "native11" : "dx12", control.coverage.MoveMask(), control.coverage.Why());
                        }
                    }
                    {   // The frame kind (core/referee_kind.hpp): in a dark picture black coming and going is the picture.
                        const bool dark = g.kind.Has(Trait::Dark);
                        control.overlay.BlackIsNormal(dark);
                        control.dropout.BlackIsNormal(dark);
                    }
                    // Keep comparing against the symptom's picture until the trial ends.
                    if (control.dropout.Current() != DropoutWatch::Phase::Trial) {
                        control.dropout_view = trial.image;
                        control.dropout_view_known = true;
                    }
                    control.dropout_observed_at = GetTickCount64();
                    // VARIANT: jitter/scene-overlays: its guard first; the still-mesh move waits while it tries.
                    const auto overlay_permit = na::referee_ledger::Permission(na::referee::Control::Overlays, index);
                    const bool current_overlay = na::referee_ledger::SampleFor(na::referee::Control::Overlays,
                        index, g.picture_decisions[unsigned(na::referee::Control::Overlays)]);
                    State::MeshCounts counts{}; // nothing noted: the draws were not moved in that picture
                    g.meshes[index].Find(g.main_ordinal, counts);
                    const bool overlay_changed = current_overlay && control.overlay.Observe(pair, same_view, counts.overlays_moved != 0, overlay_permit);
                    if (!control.overlay.HeldBack()) na::referee_ledger::Withdraw(na::referee::Control::Overlays, index);
                    if (overlay_changed) {
                        na::eventlog::Emit("referee_overlays", "frame=%llu path=%s phase=%s why=\"%s\" pair{gone=%u back=%u cells=%u} same_answer_in_a_row=%u",
                            static_cast<unsigned long long>(g.main_ordinal), scene.placement.path == shadow::Path::Native11 ? "native11" : "dx12",
                            control.overlay.Name(), control.overlay.Why(), pair.gone, pair.back, pair.cells, control.overlay.SameAnswers());
                        publish_jitter(index);
                    }
                    const auto dropout_permit = na::referee_ledger::Permission(na::referee::Control::StillMeshMove, index);
                    const bool current_move = na::referee_ledger::SampleFor(na::referee::Control::StillMeshMove,
                        index, g.picture_decisions[unsigned(na::referee::Control::StillMeshMove)]);
                    const bool changed = current_move && !control.overlay.Busy() && !control.trial.MoveOnTrial() &&
                        control.dropout.Observe(pair, {g.pre_jitter[0], g.pre_jitter[1]},
                        {g.main_jitter[0], g.main_jitter[1]}, same_view, dropout_permit);
                    if (!control.dropout.HeldBack()) na::referee_ledger::Withdraw(na::referee::Control::StillMeshMove, index);
                    if (pair.Any() && same_view) ++control.dropout_events;
                    if (changed) publish_jitter(index);
                    else if (control.overlay.HeldBack() || control.dropout.HeldBack()) ledger_sync(index);
                    // The jitter trial's own mesh move is judged on the same pairs (not while the dropout
                    // judge's move is being tried: black then could not be told apart between the two).
                    if (current_move && !control.dropout.MoveStillMeshes() &&
                        control.trial.NoteBlack(pair.black, same_view, g.kind.Has(Trait::Dark), GetTickCount64())) {
                        na::eventlog::Emit("referee_jitter_move", "frame=%llu path=%s put_back=1 why=\"%s\" pair{black=%u cells=%u}",
                            static_cast<unsigned long long>(g.main_ordinal), scene.placement.path == shadow::Path::Native11 ? "native11" : "dx12",
                            control.trial.Reason(), pair.black, pair.cells);
                        publish_jitter(index);
                    }
                    // The first few events of a scene are written out too, so a run that never reaches a
                    // trial still says what was seen.
                    if (changed || (pair.Any() && same_view && control.dropout_logged < 8)) {
                        ++control.dropout_logged;
                        log_dropout(control.dropout, scene.placement.path, g.main_ordinal, pair);
                    }
                }
                auto& test = control.trial;
                const auto phase = test.Current();
                const auto before_strength = test.Amount();
                const auto now = GetTickCount64();
                test.Tick(now);
                {   // Pairs taken while another judge's experiment changes the picture say nothing about these edges.
                    uint64_t since = 0, ended = 0, clock = 0;
                    const bool experiment = na::referee_ledger::PictureTrial(since, ended, clock);
                    if (trial.delivered) test.NotePair(trial.image, experiment);
                    if (experiment) control.field.pairs = 0;
                }
                if (g.jitter_comparison_allowed && trial.delivered && test.NeedsReference()) {
                    const auto ref = test.Reference().at;
                    for (tile = 0; tile < kTiles; ++tile)
                        if (ref.x == regions.at[tile].x && ref.y == regions.at[tile].y) break;
                }
                bool field_measured = false;
                const auto move_permit = na::referee_ledger::Permission(na::referee::Control::StillMeshMove, index);
                // Edges are asked only while the view stands still (MixedRasterField::LeastEdges says why).
                const bool at_rest = score.textured >= 64 && score.rest_textured * 10 >= score.textured * 9;
                const bool current_jitter = g.jitter_comparison_allowed && at_rest;
                if (!at_rest) control.field.pairs = 0;
                {
                    State::MeshCounts counts{};
                    g.meshes[index].Find(g.main_ordinal, counts);
                    test.NoteUnjittered(counts.left_unjittered);
                }
                if (current_jitter && trial.delivered && !raster_field.empty() &&
                    (!test.NeedsReference() || test.Reference().field)) {
                    if (control.amount != amount || g.main_ordinal <= control.field_ordinal ||
                        g.main_ordinal - control.field_ordinal > 240) control.field.pairs = 0;
                    control.amount = amount;
                    control.field_ordinal = g.main_ordinal;
                    control.field.Add(raster_field.data(), trial.width, trial.height,
                        g.main_jitter[0]-g.pre_jitter[0], g.main_jitter[1]-g.pre_jitter[1], trial.image, amount);
                    JitterTrial::Measurement candidate;
                    if (control.field.Measure(test.NeedsReference() ? &test.Reference() : nullptr, candidate, nullptr, amount)) {
                        candidate.layout = layout;
                        candidate.controls = regions;
                        candidate.locations = g.sampled_locations;
                        candidate.image = trial.image;
                        if (g.keep_receipt && test.NeedsReference())
                            na::eventlog::Emit("referee_field_comparison",
                                "samples=%u strength=%u before=%.4f now=%.4f detail=%.4f ref_detail=%.4f compared=%u improved=%u worse=%u baseline=%zu",
                                control.field.pairs, unsigned(amount),test.Baseline(),candidate.shift,candidate.detail,
                                test.Reference().detail,candidate.regional_checks,candidate.regional_improved,candidate.regional_worse,
                                test.Reference().witnesses.size());
                        test.Observe(candidate, amount, now, move_permit);
                        field_measured = true;
                        if (phase != test.Current() || before_strength != test.Amount()) {
                            control.field.pairs = 0; // required even when Confirm uses the same strength
                            na::eventlog::Emit("referee_mixed_raster", "frame=%llu center=%d,%d screen_phase_px=%.4f detail=%.4f compared=%u improved=%u baseline_edges=%zu",
                                (unsigned long long)g.main_ordinal,candidate.at.x,candidate.at.y,candidate.shift,candidate.detail,
                                candidate.regional_checks,candidate.regional_improved,test.Reference().witnesses.size());
                        }
                    }
                }
                if (!field_measured && (!test.NeedsReference() || !test.Reference().field) &&
                    trial.delivered && tile < kTiles && geometry[tile].Valid()) {
                    const auto screen = w.window[tile].Measure(false);
                    const auto output = w.window[tile].Measure(true);
                    if (current_jitter && screen.valid && output.valid)
                        test.Observe({regions.at[tile], layout, screen.shift, output.shift,
                                      regions.detail[tile], screen.locked, trial.image}, amount, now, move_permit);
                }
                if (phase != test.Current() || before_strength != test.Amount()) {
                    // A confirmation must be independent of its first observation.
                    if (test.Current() == JitterTrial::Phase::Confirm) {
                        w.window = {};
                        w.reported = {};
                    }
                    log_jitter(test, scene.placement.path, control.ordinal);
                }
                publish_jitter(index);
            }
        }
        if (g.trace_pair && g.trial_adjacent && g.preview_exact && !g.invalidated) {
            ++g.stats.trial_pairs;
            if (trial_valid) ++g.stats.trial_comparable;
        }
        if (trial.ordinal && enabled() && g.preview_exact && !g.invalidated) {
            g.trial_sample = trial;
            g.trial_sample.observed_at = GetTickCount64();
            g.trial_sample.presented_us = g.present_times.At(g.swapchain, trial.ordinal);
            g.trial_source = g.swapchain;
            g.trial_last_ticket = g.captured_context.trial_ticket;
            g.trial_sample_ticket.store(g.trial_last_ticket, std::memory_order_release);
            g.trial_last_ordinal = trial.ordinal;
            // After a non-witness, move the next probe slightly later. A
            // seven-frame render cycle sampled every 21 frames otherwise
            // repeats the same pair even when its parity alternates.
            if (!g.keep_receipt && (!trial.comparable || !trial.delivered)) {
                const uint64_t phase = trial.ordinal * 11400714819323198485ull;
                g.trace_next_at += 20u * ((phase >> 60) + 1);
            }
        }
        if (g.trace_pair && (!g.padded_layouts || layout) && g.main_epoch == g.epoch && g.preview_exact)
            ++g.stats.trace_pairs;
        if (enabled() && g.preview_exact && !g.invalidated && g.main_epoch == g.epoch && transition.stage != FlickerStage::Unknown) {
            if (g.trace_source == g.swapchain && g.trace_context.SameTemporalSequence(g.captured_context) &&
                g.main_ordinal > g.trace_ordinal && g.main_ordinal - g.trace_ordinal <= 240 &&
                Reverses(g.previous_transition, transition)) {
                trace = transition.stage;
                ++g.stats.trace_reversals;
                na::eventlog::Emit("referee_trace", "frames=%llu,%llu first_stage=%s region=%u,%u "
                    "change_stops=%.3f/%.3f/%.3f color=%llu depth=%llu reader=%llu generation=%llu",
                    (unsigned long long)g.pre_ordinal, (unsigned long long)g.main_ordinal, StageName(trace),
                    transition.region % FlickerTransition::columns, transition.region / FlickerTransition::columns,
                    transition.stops[0], transition.stops[1], transition.stops[2],
                    (unsigned long long)g.captured_context.color, (unsigned long long)g.captured_context.depth,
                    (unsigned long long)g.captured_context.native_screen_proof, (unsigned long long)g.captured_context.generation);
            }
            const auto now = GetTickCount64();
            if (g.trace_source != g.swapchain || !g.trace_context.SameScene(g.captured_context) ||
                g.trace_context.generation != g.captured_context.generation ||
                !(g.trace_context.placement == g.captured_context.placement) ||
                g.trace_context.trial_configuration != g.captured_context.trial_configuration ||
                g.main_ordinal <= g.trace_ordinal || g.main_ordinal - g.trace_ordinal > 240)
                clear_parity_locked();
            const auto matched = g.parity.Matched();
            if (g.parity.Observe(g.pre_ordinal, g.main_ordinal, transition.stops)) {
                ++g.stats.parity_recognitions;
                na::eventlog::Emit("referee_parity_swap", "frames=%llu,%llu region=%u,%u change_stops=%.3f/%.3f/%.3f "
                    "matched=%llu brighter=%s color=%llu generation=%llu why=\"the screen flips brightness with frame parity, "
                    "opposite to the DLAA input: the scene targets exchange roles every frame, follow the role\"",
                    (unsigned long long)g.pre_ordinal, (unsigned long long)g.main_ordinal,
                    transition.region % FlickerTransition::columns, transition.region / FlickerTransition::columns,
                    transition.stops[0], transition.stops[1], transition.stops[2],
                    (unsigned long long)g.parity.Matched(), g.parity.Phase() > 0 ? "odd" : "even",
                    (unsigned long long)g.captured_context.color, (unsigned long long)g.captured_context.generation);
            }
            if (g.parity.TakeRingNews())
                na::eventlog::Emit("referee_parity_swap", "frames=%llu,%llu region=%u,%u change_stops=%.3f/%.3f/%.3f period=3 acted=0 "
                    "color=%llu generation=%llu why=\"the screen flips brightness opposite to the DLAA input in step with every third "
                    "frame: three scene pictures take turns. Reported only: the routes follow a pair of roles, not a ring of three\"",
                    (unsigned long long)g.pre_ordinal, (unsigned long long)g.main_ordinal,
                    transition.region % FlickerTransition::columns, transition.region / FlickerTransition::columns,
                    transition.stops[0], transition.stops[1], transition.stops[2],
                    (unsigned long long)g.captured_context.color, (unsigned long long)g.captured_context.generation);
            if (g.parity.Matched() != matched) g.parity_at = now;
            g.stats.parity_matched = g.parity.Matched();
            g.trace_source = g.swapchain;
            g.trace_context = g.captured_context;
            g.previous_transition = transition;
            g.trace_ordinal = g.main_ordinal;
            g_parity_seen.store(g.parity.Recognized(), std::memory_order_relaxed);
        }
        if (enabled() && g.preview_exact && !g.invalidated && g.main_epoch == g.epoch && regions.Mixed()) {
            const auto now = GetTickCount64();
            const bool same = g.regional_streak && g.regional_source == g.swapchain &&
                g.captured_context.SameTemporalSequence(g.regional_context) && g.main_ordinal > g.regional_ordinal &&
                g.main_ordinal - g.regional_ordinal <= 240 && now - g.regional_at <= 4000 &&
                g.regional_anchor.Compare(regions) == RegionalTiles::Match::Original;
            g.regional_streak = same ? (std::min)(g.regional_streak + 1, 4u) : 1;
            if (!same) g.regional_anchor = regions;
            if (g.regional_streak == 3) {
                unsigned i = 0, c = 0;
                while (!(regions.input & (1u << i))) ++i;
                while (!(regions.output & (1u << c))) ++c;
                na::eventlog::Emit("referee_composite",
                    "frame=%llu path=%s input_xy=%d,%d control_xy=%d,%d tile_size=%u input_mask=%u output_mask=%u",
                    (unsigned long long)g.main_ordinal, shadow::Name(g.captured_context.placement.path),
                    regions.at[i].x, regions.at[i].y, regions.at[c].x, regions.at[c].y, kTile,
                    unsigned(regions.input), unsigned(regions.output));
            }
            g.regional_context = g.captured_context;
            g.regional_source = g.swapchain;
            g.regional_at = now;
            g.regional_ordinal = g.main_ordinal;
        } else g.regional_streak = 0;
        score.verified_mixed = g.regional_streak >= 3;
        if (layout) ++g.centered_in_window;
        g.window.Add(score);
        if (relocate && g.preview_exact && g.main_epoch == g.epoch) {
            g.tile_locations = suggested_tiles;
            g.tile_source = g.swapchain;
            g.tile_context = g.captured_context;
        }
        if (g.captured_context.placement.path != shadow::Path::None && g.main_epoch == g.epoch) {
            const ULONGLONG now = GetTickCount64();
            if (g.preview_source != g.swapchain || now - g.preview_at > every_ms() * shadow::RecentSamples::capacity + kStuckMs)
                g.recent.Clear();
            g.preview_at = now;
            g.preview_source = g.swapchain;
            g.preview_context = g.captured_context;
            const bool exact = g.done_screen && g.preview_exact;
            g.recent.Add(g.preview_context, g.main_ordinal, exact ? score : SampleScore{}, exact ? g.observed_alternate : shadow::Placement{});
            g.preview_pending = true;
            g.preview_last = g.main_ordinal;
        }
        inquire_delivered_picture(trial.delivered ? shadow::ScreenVote::Output :
            trial.bypassed ? shadow::ScreenVote::Input : shadow::VoteScreen(score), GetTickCount64());
        const uint64_t proof = g.captured_context.native_screen_proof;
        if (enabled() && g.main_epoch == g.epoch && proof && g.captured_context.placement.path == shadow::Path::Native11 &&
            g.done_screen && g.preview_exact && !g.invalidated) {
            const auto vote = shadow::VoteScreen(score);
            const ULONGLONG now = GetTickCount64();
            auto it = visual_proof(proof);
            if (it == g.visual.end()) {
                if (g.visual.size() >= 24) {
                    const auto oldest = std::min_element(g.visual.begin(), g.visual.end(),
                        [](const VisualEvidence& a, const VisualEvidence& b) { return a.at < b.at; });
                    g.visual.erase(oldest);
                }
                g.visual.push_back({g.swapchain, proof});
                it = g.visual.end() - 1;
            }
            auto& evidence = *it;
            if (evidence.chain != g.swapchain || now - evidence.at > every_ms() * 4 + kStuckMs)
                evidence = {g.swapchain, proof};
            evidence.ordinal = g.main_ordinal;
            evidence.skipped_parity = false;
            if (vote != shadow::ScreenVote::Unknown) {
                evidence.at = now;
                evidence.losses = uint8_t(((evidence.losses << 1) | (vote == shadow::ScreenVote::Input)) & 15u);
                // Two input votes from the same reader, even when another
                // independently verified order appears between these samples.
                evidence.pending = (evidence.losses & (evidence.losses - 1)) != 0;
            }
            update_visual_pending();
        }
        ++g.stats.samples;
        if (!g.data.empty()) {
            g.last.local_phase = std::move(raster_field);
            g.last.local_picture = trial.image;
            g.last.data.swap(g.data);
            g.data.clear();
            g.last.screen = g.done_screen; g.last.tiles = g.scaled_tiles || scaled_matches || layout != 0; g.last.pair = g.done_pair;
            g.last.jitter_change = g.done_jitter_change;
            g.last.number = g.stats.samples;
            g.last.centered_layout = layout;
            g.last.flicker_stage = static_cast<uint8_t>(trace);
        }
        if (g.done_pair) ++g.stats.pairs;
        if (g.done_screen) {
            ++g.stats.screens;
            if (g.single_main) ++g.solo_screens;
        }
    } else {
        ++g.stats.failed;
    }
    emit_window(!enabled());
    g.scoring = false;
    if (g.phase != Phase::Stopped) retire();
    g.next_at = GetTickCount64() + every_ms();
}

void maintain()
{
    if (g.phase == Phase::Computing && !g.awaiting_result && completed(g.compute_fence.Get(), g.compute_value)) {
        if (na::background::Submit(collect_sample)) { g.scoring = true; set_phase(Phase::Scoring); }
    }
    if (g.phase == Phase::Retiring && completed(g.pre_fence.Get(), g.pre_value) && completed(g.screen_fence.Get(), g.screen_value) &&
        completed(g.main_fence.Get(), g.main_value) && completed(g.compute_fence.Get(), g.compute_value)) {
        g.pre_value = g.screen_value = g.main_value = g.compute_value = 0;
        g.pre_queue.Reset();
        g.screen_queue.Reset();
        g.main_queue.Reset();
        g.swapchain = nullptr;
        g.invalidated = false;
        g.awaiting_result = g.trace_pair = g.raster_adjacent = g.trial_adjacent = false;
        g.stats.why[0] = 0;
        set_phase(Phase::Idle);
    }
}

void log_coverage_if_due()
{
    const auto now = GetTickCount64();
    if (now < g.coverage_at) return;
    const auto scene12 = g.observed_dx12, submitted12 = g.submitted_dx12;
    const auto presents11 = g.observed_dx11, submitted11 = g.submitted_dx11;
    const auto dx11 = g.continuity11, dx12 = g.continuity12;
    const auto solo = g.solo_screens;
    const auto pairs = g.stats.trace_pairs, reversals = g.stats.trace_reversals, rejected = g.stats.rejected_presents;
    const auto trial_pairs = g.stats.trial_pairs, comparable = g.stats.trial_comparable;
    const auto asked = g.stats.trace_asked, missed = g.stats.trace_missed, late = g.stats.late_screens;
    const char* why = g.stats.trace_why;
    if (na::background::Submit([scene12, submitted12, presents11, submitted11, dx11, dx12,
                                solo, pairs, reversals, rejected, trial_pairs, comparable, asked, missed, late, why] {
        na::eventlog::Emit("referee_coverage", "dx12_scene=%llu dx12_submitted=%llu dx11_presents=%llu dx11_submitted=%llu "
                           "dx12_submission_changes=%llu dx12_longest_miss=%llu dx11_submission_changes=%llu dx11_longest_miss=%llu solo_screens=%llu "
                           "trace_pairs=%llu trace_reversals=%llu rejected_presents=%llu trial_pairs=%llu trial_comparable=%llu "
                           "trace_asked=%llu trace_missed=%llu late_screens=%llu trace_why=\"%s\"",
                           static_cast<unsigned long long>(scene12), static_cast<unsigned long long>(submitted12),
                           static_cast<unsigned long long>(presents11), static_cast<unsigned long long>(submitted11),
                           static_cast<unsigned long long>(dx12.changes), static_cast<unsigned long long>(dx12.longest_miss),
                           static_cast<unsigned long long>(dx11.changes), static_cast<unsigned long long>(dx11.longest_miss),
                           static_cast<unsigned long long>(solo), static_cast<unsigned long long>(pairs),
                           static_cast<unsigned long long>(reversals), static_cast<unsigned long long>(rejected),
                           static_cast<unsigned long long>(trial_pairs), static_cast<unsigned long long>(comparable),
                           static_cast<unsigned long long>(asked), static_cast<unsigned long long>(missed),
                           static_cast<unsigned long long>(late), why);
    })) {
        const uint32_t seconds = na::settings::Get().referee_log_s.load(std::memory_order_relaxed);
        g.coverage_at = now + 1000ull * (std::max)(seconds, 1u);
    } else {
        g.coverage_at = now + 1000;
    }
}

// The first reason a sample cannot become a traced pair is kept for the log.
bool trace_missed(const char* why)
{
    if (!g.trace_miss) g.trace_miss = why;
    return false;
}

// The reduction, on our own list, on the presenting queue.
void compute(ID3D12CommandQueue* queue, ID3D12Resource* presented, ExecuteFn exec)
{
    const D3D12_COMMAND_LIST_TYPE type = queue->GetDesc().Type;
    if (!g.alloc || g.list_type != type) {
        g.alloc.Reset();
        g.list.Reset();
        if (FAILED(g.device->CreateCommandAllocator(type, IID_PPV_ARGS(&g.alloc))) ||
            FAILED(g.device->CreateCommandList(0, type, g.alloc.Get(), nullptr, IID_PPV_ARGS(&g.list)))) {
            stop("the referee's command list could not be made");
            return;
        }
        g.list->Close();
        g.list_type = type;
    }
    if (FAILED(g.alloc->Reset()) || FAILED(g.list->Reset(g.alloc.Get(), nullptr))) { stop("the referee's command list could not reset"); return; }
    ID3D12GraphicsCommandList* l = g.list.Get();
    const bool screen = presented && ensure(kScreen, presented);
    if (screen) {
        D3D12_RESOURCE_BARRIER b[2] = {transition(presented, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                       transition(g.img[kScreen].tex.Get(), NPSR, D3D12_RESOURCE_STATE_COPY_DEST)};
        l->ResourceBarrier(2, b);
        D3D12_TEXTURE_COPY_LOCATION from{}, to{};
        from.pResource = presented;
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to.pResource = g.img[kScreen].tex.Get();
        to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        l->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        b[0] = transition(presented, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
        b[1] = transition(g.img[kScreen].tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, NPSR);
        l->ResourceBarrier(2, b);
    }
    // Views: a missing image is stood in for by the input (never read: its pass is not run).
    const UINT inc = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE h = g.heap->GetCPUDescriptorHandleForHeapStart();
    for (uint32_t i = 0; i < kImages; ++i) {
        const Copy& c = (g.img[i].tex && (i != kScreen || screen) && (i != kMotion || g.have_motion)) ? g.img[i] : g.img[kInput];
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = view_format(c.desc.Format);
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        g.device->CreateShaderResourceView(c.tex.Get(), &v, h);
        h.ptr += inc;
    }
    ID3D12DescriptorHeap* heaps[] = {g.heap.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(g.root.Get());
    l->SetComputeRootDescriptorTable(1, g.heap->GetGPUDescriptorHandleForHeapStart());
    l->SetComputeRootUnorderedAccessView(2, g.results->GetGPUVirtualAddress());
    D3D12_RESOURCE_BARRIER rb = transition(g.results.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    l->ResourceBarrier(1, &rb);
    struct K { uint32_t src, base, w, h, mw, mh, pad0, pad1; float sx, sy, djx, djy; TileLocations locations; };
    static_assert(sizeof(K) == (12 + kTiles) * sizeof(uint32_t));
    auto size = [](Img which, uint32_t& sw_, uint32_t& sh_) { sw_ = uint32_t(g.img[which].desc.Width); sh_ = g.img[which].desc.Height; };
    auto run = [&](ID3D12PipelineState* pso, const K& k, UINT gx, UINT gy) {
        l->SetPipelineState(pso);
        l->SetComputeRoot32BitConstants(0, 12 + kTiles, &k, 0);
        l->Dispatch(gx, gy, 1);
    };
    using namespace na::referee;
    K k{};
    const Img thumbs[3] = {kInput, kOutput, kScreen};
    const Block thumb_blocks[3] = {kThumbInput, kThumbOutput, kThumbScreen}, tile_blocks[3] = {kTileInput, kTileOutput, kTileScreen};
    uint32_t ow = 0, oh = 0, sw = 0, shh = 0;
    size(kOutput, ow, oh);
    if (screen) size(kScreen, sw, shh);
    uint32_t iw = 0, ih = 0;
    size(kInput, iw, ih);
    const bool aligned = screen && ow == sw && oh == shh && iw == sw && ih == shh;
    // Native DLAA may feed a game's own display resample (e.g. supersampling).
    // Compare like-aspect pictures on the smaller pixel grid. A small border can
    // instead preserve native pixels; the shared tile vote checks both origins.
    const double scene_aspect = double(iw) / ih;
    const bool resampled = screen && g.captured_context.placement.path == shadow::Path::Native11 &&
                           iw == ow && ih == oh && sw >= kTile && shh >= kTile &&
                           std::abs(double(sw) / shh - scene_aspect) < scene_aspect * .01;
    g.padded_layouts = screen && iw == ow && ih == oh ? PaddedLayouts(iw, ih, sw, shh) : 0;
    const bool tiles = aligned || resampled || g.padded_layouts;
    // Only compare consistent native grids. Centered padding requires the
    // independent full-resolution registration vote before scoring.
    g.trace_pair = (aligned || g.padded_layouts) && (g.adjacent || g.trial_adjacent) &&
        g.pre_trace_screen && g.pre_trace_output && g.pre_accepted &&
        g.img[kPrevOutput].desc.Width == ow && g.img[kPrevOutput].desc.Height == oh &&
        g.img[kPrevOutput].desc.Format == g.img[kOutput].desc.Format &&
        g.img[kPrevScreen].desc.Width == sw && g.img[kPrevScreen].desc.Height == shh &&
        g.img[kPrevScreen].desc.Format == g.img[kScreen].desc.Format;
    if (g.pre_trace_output && !g.single_main) {
        ++g.stats.trace_asked;
        if (!g.trace_pair) {
            ++g.stats.trace_missed;
            trace_missed(!screen ? "the current picture was shown without its image" :
                !(aligned || g.padded_layouts) ? "the screen has another size than the picture DLSS was given" :
                !(g.adjacent || g.trial_adjacent) ? "the two pictures did not follow each other in one scene" :
                !g.pre_trace_screen ? "the earlier picture's screen was not copied" :
                !g.pre_accepted ? "Windows had not confirmed the earlier picture" : "a picture changed its size or format");
            g.stats.trace_why = g.trace_miss;
        }
    }
    g.trace_geometry = g.trace_pair && g.adjacent && (g.trial_adjacent || g.raster_adjacent) &&
        g.img[kPrev].desc.Width == iw && g.img[kPrev].desc.Height == ih &&
        g.img[kPrev].desc.Format == g.img[kInput].desc.Format &&
        std::hypot(g.main_jitter[0] - g.pre_jitter[0], g.main_jitter[1] - g.pre_jitter[1]) >= .25f * (g.main_jitter_amount ? g.main_jitter_amount * .01f : 1.f);
    g.sampled_locations = g.swapchain == g.tile_source && g.captured_context.SameTemporalSequence(g.tile_context)
        ? g.tile_locations : TileLocations{};
    const auto& jitter_control = g.jitter_controls[jitter_index(g.captured_context.placement.path)];
    const bool reference = jitter_control.source == g.swapchain &&
        same_jitter_scene(jitter_control.scene, g.captured_context) && jitter_control.trial.NeedsReference();
    // Looking at known edges again costs what the search for them costs on every pair, and pairs come 750 ms apart at
    // most often. (Until 2026-12-27 the second look also needed a place in the look budget, one picture in 50: at 60
    // pictures a second every other pair was refused, and a view rarely stands still for twice as long.)
    g.jitter_comparison_allowed = g.trace_geometry;
    if (g.jitter_comparison_allowed && reference && jitter_control.trial.Reference().field) {
        g.sampled_locations = jitter_control.trial.Reference().locations;
    }
    for (int i = 0; screen && i < 3; ++i) {
        k = {};
        k.src = thumbs[i];
        size(thumbs[i], k.w, k.h);
        k.base = BlockOffset(thumb_blocks[i]);
        run(g.thumb.Get(), k, (kThumbW + 7) / 8, (kThumbH + 7) / 8);
        if (tiles) {
            k.locations = g.sampled_locations;
            k.base = BlockOffset(tile_blocks[i]);
            k.mw = (std::min)(iw, sw);
            k.mh = (std::min)(ih, shh);
            run(g.tiles.Get(), k, kTiles, 1);
            if (i == 2 && g.padded_layouts) {
                k.base = kResultFloats;
                k.pad0 = 1;
                run(g.tiles.Get(), k, kTiles, g.padded_layouts);
            }
        }
    }
    if (g.trace_pair) {
        const Img earlier[3]{kPrev, kPrevOutput, kPrevScreen};
        for (uint32_t i = 0; i < 3; ++i) {
            k = {};
            k.src = earlier[i];
            size(earlier[i], k.w, k.h);
            k.base = kTraceOffset + i * kThumbFloats;
            if (i == 2 && g.padded_layouts) { k.pad0 = 1; k.mw = iw; k.mh = ih; }
            run(g.thumb.Get(), k, (kThumbW + 7) / 8, (kThumbH + 7) / 8);
        }
        if (g.padded_layouts) {
            k.src = kScreen;
            k.base = kTraceOffset + 3 * kThumbFloats;
            run(g.thumb.Get(), k, (kThumbW + 7) / 8, (kThumbH + 7) / 8);
        }
        if (g.jitter_comparison_allowed) {
            for (unsigned i = 0; i < 3; ++i) {
                k = {};
                k.src = earlier[i];
                size(earlier[i], k.w, k.h);
                k.base = kGeometryOffset + i * kTileFloats;
                k.mw = iw;
                k.mh = ih;
                k.locations = g.sampled_locations;
                k.pad0 = i == 2 && g.padded_layouts;
                run(g.tiles.Get(), k, kTiles, k.pad0 ? g.padded_layouts : 1);
            }
        }
    }
    g.field_size = 0;
    if (g.raster_field && g.trace_geometry && aligned && !g.trial_applied &&
        RouteTrial::WatchTicket(g.captured_context.trial_ticket) &&
        g.main_jitter_amount && g.main_jitter_amount == g.pre_jitter_amount) {
        k = {};
        k.w = iw; k.h = ih; k.mw = mixed_cols(iw); k.mh = mixed_rows(ih);
        k.base = kFieldOffset;
        k.djx = g.main_jitter[0]-g.pre_jitter[0]; k.djy = g.main_jitter[1]-g.pre_jitter[1];
        run(g.raster_field.Get(), k, k.mw, k.mh);
        g.field_size = k.mw * k.mh * mixed_values;
    }
    uint32_t pw = 0, ph = 0;
    size(kPrev, pw, ph);
    const bool pair = g.have_motion && pw == iw && ph == ih;
    if (pair) {
        k = {};
        k.src = kInput;
        k.base = BlockOffset(kPoints);
        k.w = iw; k.h = ih;
        size(kMotion, k.mw, k.mh);
        k.sx = g.mv_scale[0]; k.sy = g.mv_scale[1];
        k.djx = g.main_jitter[0] - g.pre_jitter[0];
        k.djy = g.main_jitter[1] - g.pre_jitter[1];
        // Native-grid input and output use the same sample locations. A
        // rescaled output needs its own comparison footprint.
        k.pad0 = aligned ? 1u : 0u;
        std::memcpy(k.locations.cell, g.pre_jitter, sizeof g.pre_jitter);
        std::memcpy(k.locations.cell + 2, g.main_jitter, sizeof g.main_jitter);
        run(g.points.Get(), k, (kGridW + 7) / 8, (kGridH + 5) / 6);
    }
    D3D12_RESOURCE_BARRIER after[2]{};
    after[0].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    after[0].UAV.pResource = g.results.Get();
    after[1] = transition(g.results.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    l->ResourceBarrier(2, after);
    l->CopyBufferRegion(g.readback.Get(), 0, g.results.Get(), 0,
                        UINT64(sample_floats()) * sizeof(float));
    rb = transition(g.results.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    l->ResourceBarrier(1, &rb);
    if (FAILED(l->Close())) { stop("the referee's command list could not close"); return; }
    ID3D12CommandList* one[] = {l};
    exec(queue, 1, one);
    g.compute_value = g.sample_serial;
    if (FAILED(queue->Signal(g.compute_fence.Get(), g.compute_value))) {
        stop("the referee reduction could not be fenced");
        return;
    }
    g.done_screen = screen;
    g.done_tiles = tiles;
    g.scaled_tiles = aligned || resampled;
    g.done_pair = pair;
    g.done_jitter_change = pair ? std::hypot(g.main_jitter[0] - g.pre_jitter[0], g.main_jitter[1] - g.pre_jitter[1]) : 0.f;
    std::copy(g.main_jitter, g.main_jitter + 2, g.done_jitter_now);
    std::copy(g.pre_jitter, g.pre_jitter + 2, g.done_jitter_before);
    if (!pair) ++g.stats.unpaired;
    set_phase(Phase::Computing);
}

// VARIANT: referee/one-lost-recording-is-not-the-end (2026-12-27)
// A game may record a list and hand it over much later (a loading screen, Alt+Tab) or never. Its copies into our pictures
// may then still run at any time, so the pictures cannot be used for anything else. Until now that ended the Referee for the
// rest of the run. Now it waits; when the list is handed over or recorded anew the pictures are free again (Submitted,
// Discard), and when nothing is heard they are left to that list and new ones are made.
void leave_pictures_behind()
{
    if (++g.left_behind_times > kLeftBehindMost) { stop("recorded diagnostic copies keep getting lost"); return; }
    for (auto& c : g.img) {
        if (c.tex) g.left_behind.push_back(std::move(c.tex));
        c = {};
    }
    na::eventlog::Emit("referee_state", "a recorded sample was never handed to the card: its pictures are left to it and new ones are made (%u)",
                       g.left_behind_times);
    ++g.stats.discarded;
    retire();
    g.next_at = GetTickCount64() + every_ms();
}

void watchdog()
{
    const ULONGLONG now = GetTickCount64();
    if (now - g.phase_at < kStuckMs) return;
    switch (g.phase) {
    case Phase::PreRecorded: case Phase::MainRecorded:
        ++g.stats.unpaired;
        set_phase(Phase::Adrift);
        na::eventlog::Emit("referee_state", "a recorded sample has not been handed to the card in time: waiting for it");
        break;
    case Phase::Adrift:
        if (now - g.phase_at >= kAdriftMs) leave_pictures_behind();
        break;
    case Phase::PreSubmitted: case Phase::MainSubmitted:
        ++g.stats.unpaired;
        retire();
        g.next_at = now + every_ms();
        break;
    case Phase::Computing: {
        const char* why = g.awaiting_result ? "the picture's native Present did not finish" :
            !completed(g.compute_fence.Get(), g.compute_value) ? "the GPU did not finish the diagnostic sample" :
            "the diagnostic worker did not accept the sample";
        ++g.stats.unpaired;
        std::snprintf(g.stats.why, sizeof g.stats.why, "%s", why);
        na::eventlog::Emit("referee_state", "sample expired why=\"%s\"", why);
        // Discard the evidence while keeping the resources owned until the fences retire.
        retire();
        g.next_at = now + every_ms();
        break;
    }
    default: break;
    }
}

void reset_evidence_locked()
{
    ++g.epoch;
    g.screen_inquiries = {};
    g.tile_source = nullptr;
    g.recent.Clear();
    g.preview_pending = false;
    g.visual.clear();
    g.visual_rollback.store(false, std::memory_order_relaxed);
    g.trace_source = nullptr;
    clear_parity_locked();
    g.geometry = {};
    for (auto& control : g.jitter_controls) control.field.pairs = 0;
}

} // namespace

bool Supported()
{
#ifdef NA_HAVE_REFEREE_SHADERS
    return true;
#else
    return false;
#endif
}

// With g.m held: a window of the restart account closed.
static void restarts_closed_locked(ULONGLONG now)
{
    const auto& w = g.restarts.Last();
    na::referee::belief::PublishRestarts(w.per_minute, g.restarts.Storm(), g.restarts.StormLead());
    // Said when a storm starts or ends, and once a minute while there is anything to say.
    if (g.restarts.StormChanged() || ((w.total || g.restarts.Storm()) && now - g.restarts_logged_at >= 60000)) {
        char line[640];
        g.restarts.Format(line, sizeof line);
        na::eventlog::Emit("referee_restarts", "%s changed=%d", line, g.restarts.StormChanged() ? 1 : 0);
        g.restarts_logged_at = now;
    }
}

void NoteRestart(RestartWhy why)
{
    if (!enabled()) return;
    std::lock_guard<std::mutex> lock(g.m);
    const ULONGLONG now = GetTickCount64();
    if (g.restarts_stale.exchange(false, std::memory_order_acq_rel)) g.restarts.Clear();
    if (g.restarts.Note(why, now)) restarts_closed_locked(now);
}

void NotifyEvaluationReset()
{
    if (!enabled()) return;
    std::lock_guard<std::mutex> lock(g.m);
    reset_evidence_locked();
}

bool Wanted()
{
    if (!enabled()) {
        na::referee::belief::Clear(); // no part acts on a belief the Referee is no longer checking
        g.kind_screen_stale.store(true, std::memory_order_release);
        g.restarts_stale.store(true, std::memory_order_release);
        if (anything_in_force()) {
            std::lock_guard<std::mutex> lock(g.m);
            put_all_back();
        }
        return false;
    }
    std::lock_guard<std::mutex> lock(g.m);
    watchdog();
    maintain();
    {   // The restart account closes its windows also when nothing restarts (a storm has to be able to end).
        const ULONGLONG now = GetTickCount64();
        if (g.restarts_stale.load(std::memory_order_relaxed) && g.restarts_stale.exchange(false, std::memory_order_acq_rel)) g.restarts.Clear();
        if (g.restarts.Tick(now)) restarts_closed_locked(now);
    }
    if (g.phase == Phase::Idle) return GetTickCount64() >= g.next_at;
    if (g.phase == Phase::Stopped) return g.renewed < kRenewMost && GetTickCount64() >= g.next_at; // is there another device? (Record)
    // The current picture is taken from the frame right after the earlier one, whether or not the earlier one has
    // been shown by then: with generated frames the presenter shows it about one frame late. (Waiting for it lost
    // nine pairs of ten.)
    return g.phase == Phase::PreSubmitted;
}

uint32_t Record(ID3D12GraphicsCommandList* l, const Evaluation& e)
{
    if (!l || !e.color || !e.output || e.owns_present || !enabled()) return 0;
    const auto color_desc = e.color->GetDesc();
    const auto output_desc = e.output->GetDesc();
    const auto rw = e.render_w ? e.render_w : static_cast<uint32_t>(color_desc.Width);
    const auto rh = e.render_h ? e.render_h : color_desc.Height;
    const auto ow = e.output_w ? e.output_w : static_cast<uint32_t>(output_desc.Width);
    const auto oh = e.output_h ? e.output_h : output_desc.Height;
    if (rw > color_desc.Width || rh > color_desc.Height || ow > output_desc.Width || oh > output_desc.Height) return 0;
    std::lock_guard<std::mutex> lock(g.m);
    ComPtr<ID3D12Device> dev;
    if (FAILED(l->GetDevice(IID_PPV_ARGS(&dev)))) return 0;
    if (g.phase == Phase::Stopped) {
        g.next_at = GetTickCount64() + 5000;
        if (g.device.Get() == dev.Get() || !renew(dev.Get())) return 0;
        g.next_at = 0;
    }
    if (e.reset) reset_evidence_locked();
    watchdog();
    if (g.next_token == kMaxToken) { stop("the referee's recording identities are exhausted"); return 0; }
    const bool due = g.phase == Phase::Idle && GetTickCount64() >= g.next_at;
    if (!due && g.phase != Phase::PreSubmitted) return 0;
    if (!init(dev.Get())) return 0;
    // VARIANT: referee/isolated-evaluation
    const bool screen_only = due && g.screen_only_source;
    // Vary parity only when opening a probe. Once it has a preceding Present,
    // skipping its partner can starve a trial whose two readers alternate.
    if (due && e.context.native_screen_proof) {
        const uint64_t screen_ordinal = screen_only ? e.present_ordinal : e.present_ordinal + 1;
        const auto v = visual_proof(e.context.native_screen_proof);
        if (v != g.visual.end() && ((screen_ordinal ^ v->ordinal) & 1u) == 0 &&
            !v->skipped_parity) {
            // Prefer the other parity, but an order that only runs every
            // other frame must still be sampled.
            v->skipped_parity = true;
            return 0;
        }
    }
    if (due && !screen_only) {
        const auto now = GetTickCount64();
        const bool trace_due = (g.keep_receipt || now >= g.trace_next_at) &&
            rw == ow && rh == oh && e.context.generation;
        const bool same_trial = e.context.trial_ticket && e.context.trial_ticket == g.trial_last_ticket;
        const bool ordinary_trace = !e.context.trial_ticket && g.trace_source && g.trace_context.SameTemporalSequence(e.context);
        const auto last = same_trial ? g.trial_last_ordinal : g.trace_ordinal;
        if (!g.keep_receipt && trace_due && (same_trial || ordinary_trace) &&
            ((e.present_ordinal + 1) & 1) == (last & 1) && !g.trace_parity_skipped) {
            g.trace_parity_skipped = true;
            return 0;
        }
        g.trace_parity_skipped = false;
        if (!ensure(kPrev, e.color, rw, rh)) { ++g.stats.failed; return 0; }
        copy(l, kPrev, e.color, e.color_state);
        g.pre_accepted = g.pre_trace_screen = false;
        g.trace_miss = nullptr;
        if (rw != ow || rh != oh) g.stats.trace_why = "DLSS enlarges the picture here: such pairs are not compared yet";
        // Limit the additional texture copies to native-resolution pairs.
        g.pre_trace_output = trace_due && ensure(kPrevOutput, e.output, ow, oh);
        if (trace_due) g.trace_next_at = now + (e.context.trial_ticket && !RouteTrial::WatchTicket(e.context.trial_ticket) ? 400 : 750);
        if (g.pre_trace_output) copy(l, kPrevOutput, e.output, e.output_state);
        g.captured_context = e.context;
        g.pre_ordinal = e.present_ordinal;
        g.pre_epoch = g.epoch;
        g.pre_jitter[0] = e.jitter_x;
        g.pre_jitter[1] = e.jitter_y;
        g.pre_jitter_amount = e.scene_jitter_amount;
        ++g.sample_serial;
        ++g.stats.pre;
        set_phase(Phase::PreRecorded);
        return g.token = ++g.next_token;
    }
    if (!screen_only && e.present_ordinal <= g.pre_ordinal) return 0;
    // Only temporal measurements depend on the previous picture.
    const bool adjacent = !screen_only && g.pre_epoch == g.epoch && e.present_ordinal - g.pre_ordinal == 1 && !e.reset &&
        g.captured_context.SameTemporalSequence(e.context) && color_desc.Format == g.img[kPrev].desc.Format &&
        rw == g.img[kPrev].desc.Width && rh == g.img[kPrev].desc.Height;
    g.adjacent = adjacent;
    // A history reset or a different physical scene texture can be part of
    // the artifact. Compare only the presentation for a ticketed trial;
    // motion and stage attribution still require the same render sequence.
    g.trial_adjacent = !screen_only && e.present_ordinal - g.pre_ordinal == 1 && e.context.trial_ticket &&
        e.context.trial_ticket == g.captured_context.trial_ticket &&
        e.context.trial_configuration == g.captured_context.trial_configuration &&
        e.context.placement.path == g.captured_context.placement.path &&
        rw == g.img[kPrev].desc.Width && rh == g.img[kPrev].desc.Height;
    // Jitter is a separate comparison. A healthy route need not hold a
    // placement trial ticket. Both Presents must still return successfully.
    g.raster_adjacent = adjacent && !e.context.trial_ticket && !g.captured_context.trial_ticket &&
        e.context.placement.path != shadow::Path::None && e.scene_jitter_amount &&
        e.scene_jitter_amount == g.pre_jitter_amount;
    const uint32_t mw = e.mv_display_res ? ow : rw, mh = e.mv_display_res ? oh : rh;
    g.have_motion = adjacent && !e.mv_jittered && e.motion && ensure(kMotion, e.motion, mw, mh);
    if (!ensure(kInput, e.color, rw, rh) || !ensure(kOutput, e.output, ow, oh)) { ++g.stats.failed; return 0; }
    if (screen_only) {
        ++g.sample_serial;
        g.swapchain = g.screen_only_source;
        g.screen_only_source = nullptr;
    }
    g.single_main = screen_only;
    g.captured_context = e.context;
    copy(l, kInput, e.color, e.color_state);
    copy(l, kOutput, e.output, e.output_state);
    if (g.have_motion) copy(l, kMotion, e.motion, e.motion_state);
    g.main_ordinal = e.present_ordinal;
    g.main_accepted = false;
    for (unsigned i = 0; i < g.picture_decisions.size(); ++i)
        g.picture_decisions[i] = na::referee_ledger::Decision(na::referee::Control(i), jitter_index(e.context.placement.path));
    g.main_epoch = g.epoch;
    g.main_jitter[0] = e.jitter_x;
    g.main_jitter[1] = e.jitter_y;
    g.main_jitter_amount = e.scene_jitter_amount;
    // The point shader predicts in input pixels; display-resolution vectors use output pixels.
    g.mv_scale[0] = e.mv_scale_x * (float(rw) / float(mw));
    g.mv_scale[1] = e.mv_scale_y * (float(rh) / float(mh));
    g.screen_elapsed = false;
    g.preview_exact = false;
    ++g.stats.main;
    set_phase(Phase::MainRecorded);
    return g.token = ++g.next_token;
}

void Submitted(uint32_t token, ID3D12CommandQueue* queue, uint8_t tools, uint8_t applied)
{
    if (!token || !queue) return;
    std::lock_guard<std::mutex> lock(g.m);
    if (token != g.token) return;
    ComPtr<ID3D12Device> dev;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev))) || dev.Get() != g.device.Get()) {
        stop("the referee copies were submitted on another device");
        return;
    }
    if (g.phase == Phase::PreRecorded) {
        g.trial_tools = tools;
        g.trial_applied = applied;
        g.pre_value = g.sample_serial;
        if (FAILED(queue->Signal(g.pre_fence.Get(), g.pre_value))) { stop("the previous input could not be fenced"); return; }
        g.pre_queue = queue;
        set_phase(Phase::PreSubmitted);
    } else if (g.phase == Phase::MainRecorded) {
        g.trial_tools &= tools;
        g.trial_applied &= applied;
        g.main_value = g.sample_serial;
        if (FAILED(queue->Signal(g.main_fence.Get(), g.main_value))) { stop("the current inputs could not be fenced"); return; }
        g.main_queue = queue;
        set_phase(Phase::MainSubmitted);
    } else if (g.phase == Phase::Adrift) { // here it is after all: too late to compare, but the pictures are free once it ran
        g.main_value = g.sample_serial;
        if (FAILED(queue->Signal(g.main_fence.Get(), g.main_value))) { stop("a late sample could not be fenced"); return; }
        g.main_queue = queue;
        retire();
        g.next_at = GetTickCount64() + every_ms();
    }
    g.token = 0;
    if (g.invalidated) retire();
}

void Discard(uint32_t token, bool may_still_run)
{
    if (!token) return;
    std::lock_guard<std::mutex> lock(g.m);
    if (token != g.token || (g.phase != Phase::PreRecorded && g.phase != Phase::MainRecorded && g.phase != Phase::Adrift)) return;
    if (may_still_run) { leave_pictures_behind(); return; }
    ++g.stats.discarded;
    retire();
    g.next_at = GetTickCount64() + 50;
}

// The earlier picture of the sample has not been shown yet (the current one may already be recorded).
static bool earlier_unshown()
{
    return !g.swapchain && (g.phase == Phase::PreSubmitted || g.phase == Phase::MainRecorded || g.phase == Phase::MainSubmitted);
}

bool NeedsScreen(Presentation frame)
{
    if (!enabled() || !frame.swapchain) return false;
    std::lock_guard<std::mutex> lock(g.m);
    if (!frame.submitted || frame.native11 != (g.captured_context.placement.path == shadow::Path::Native11)) return false;
    if (earlier_unshown() && frame.ordinal == g.pre_ordinal) return frame.await_result && g.pre_trace_output;
    return g.phase == Phase::MainSubmitted && !g.screen_elapsed &&
        frame.ordinal == g.main_ordinal && (!g.swapchain || frame.swapchain == g.swapchain);
}

// All callers hold the referee lock. Window accounting is attached to a
// returned Present, including the gaps caused by rejected submissions.
static void ObserveDelivery(Presentation frame)
{
    (frame.native11 ? g.continuity11 : g.continuity12).Observe(frame.swapchain, frame.ordinal, frame.eligible, frame.submitted);
    if (frame.eligible) {
        if (frame.native11) { ++g.observed_dx11; if (frame.submitted) ++g.submitted_dx11; }
        else { ++g.observed_dx12; if (frame.submitted) ++g.submitted_dx12; }
    }
}

// Whether what `queue` runs next may read the copies `source` was given. The presenter shows every picture on a
// queue of its own, which already waits for that picture; waiting for our copies of the same picture adds no new
// order. Any other queue is never made to wait for a sample: there the copies must be finished by now.
static bool follows_copies(ID3D12CommandQueue* queue, ID3D12CommandQueue* source, ID3D12Fence* fence, UINT64 value, bool presenter_owned)
{
    return queue == source || completed(fence, value) || (presenter_owned && SUCCEEDED(queue->Wait(fence, value)));
}

// Copied on the queue that shows it, whichever that is: the screen's copy stands beside the input's and needs
// nothing from it. (Refused on every queue but DLSS's own, no pair was ever complete behind the presenter, and the
// judges that compare whole pictures never had anything to judge.)
static bool CopyPreviousScreen(ID3D12CommandQueue* queue, ID3D12Resource* image, ExecuteFn exec)
{
    if (!image) return trace_missed("the earlier picture was shown without its image");
    if (!queue || !exec || queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return trace_missed("the earlier picture was shown on a queue that cannot copy it");
    ComPtr<ID3D12Device> dev;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev))) || dev.Get() != g.device.Get())
        return trace_missed("the earlier picture was shown by another graphics device");
    const auto desc = image->GetDesc();
    const auto in = g.img[kPrev].desc;
    if ((desc.Width != in.Width || desc.Height != in.Height) &&
        !PaddedLayouts(uint32_t(in.Width), in.Height, uint32_t(desc.Width), desc.Height))
        return trace_missed("the screen has another size than the picture DLSS was given");
    if (!ensure(kPrevScreen, image)) return trace_missed("the screen's picture format cannot be copied");
    if (!g.trace_alloc) {
        if (FAILED(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.trace_alloc)))) return false;
        if (FAILED(g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.trace_alloc.Get(), nullptr, IID_PPV_ARGS(&g.trace_list)))) {
            g.trace_alloc.Reset();
            return false;
        }
        if (FAILED(g.trace_list->Close())) { g.trace_list.Reset(); g.trace_alloc.Reset(); return false; }
    }
    if (FAILED(g.trace_alloc->Reset()) || FAILED(g.trace_list->Reset(g.trace_alloc.Get(), nullptr))) return false;
    copy(g.trace_list.Get(), kPrevScreen, image, D3D12_RESOURCE_STATE_PRESENT);
    if (FAILED(g.trace_list->Close())) return false;
    ID3D12CommandList* lists[]{g.trace_list.Get()};
    exec(queue, 1, lists);
    g.screen_queue = queue;
    g.screen_value = g.sample_serial;
    if (FAILED(queue->Signal(g.screen_fence.Get(), g.screen_value))) {
        stop("the previous presentation copy could not be fenced");
        return false;
    }
    return true;
}

void OnPresent(Presentation frame, ID3D12CommandQueue* queue, ID3D12Resource* presented, ExecuteFn exec)
{
    if (!enabled() || !frame.swapchain) return;
    std::lock_guard<std::mutex> lock(g.m);
    // A frame that waits for its result is timed only by that accepted result.
    g.present_times.Presented(frame.swapchain, frame.ordinal, frame.await_result, present_clock_us());
    if (frame.await_result) {
        const auto existing = std::find_if(g.pending_presents.begin(), g.pending_presents.end(),
            [&](const Presentation& p) { return p.swapchain == frame.swapchain && p.ordinal == frame.ordinal; });
        if (existing != g.pending_presents.end()) return;
        const auto slot = std::find_if(g.pending_presents.begin(), g.pending_presents.end(),
            [](const Presentation& p) { return !p.swapchain; });
        if (slot == g.pending_presents.end()) return; // An unacknowledgeable image must not supply proof.
        *slot = frame;
        g.pending_receipt.store(true, std::memory_order_release);
    } else {
        ObserveDelivery(frame);
        log_coverage_if_due();
    }
    watchdog();
    maintain();
    if (g.phase == Phase::PreSubmitted || earlier_unshown()) {
        if (frame.native11 != (g.captured_context.placement.path == shadow::Path::Native11)) return;
        if (g.swapchain && frame.swapchain != g.swapchain) return;
        if (frame.ordinal == g.pre_ordinal && !g.swapchain && frame.submitted) {
            g.swapchain = frame.swapchain;
            g.pre_accepted = false;
            if (frame.await_result && g.pre_trace_output) g.pre_trace_screen = CopyPreviousScreen(queue, presented, exec);
        }
        else if (g.phase == Phase::PreSubmitted ? frame.ordinal > g.pre_ordinal
                                                : g.phase == Phase::MainSubmitted && frame.ordinal > g.main_ordinal) {
            g.screen_only_source = g.swapchain;
            ++g.stats.unpaired;
            retire();
        }
        else if (g.phase == Phase::MainSubmitted && frame.ordinal == g.main_ordinal && frame.submitted) {
            // The presenter passed over the earlier picture for a newer one. The current one still says what
            // reached the screen, and its motion was measured between the two evaluations.
            g.swapchain = frame.swapchain;
            trace_missed("the earlier picture was never shown");
        }
    }
    if (g.phase != Phase::MainSubmitted || frame.ordinal < g.main_ordinal) return;
    if (frame.swapchain != g.swapchain || frame.native11 != (g.captured_context.placement.path == shadow::Path::Native11)) return;
    const bool screen = !g.screen_elapsed && frame.ordinal == g.main_ordinal && frame.submitted;
    g.screen_elapsed = true;
    if (!queue || !exec) return;
    ComPtr<ID3D12Device> dev;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev))) || dev.Get() != g.device.Get() ||
        queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
    if (!follows_copies(queue, g.pre_queue.Get(), g.pre_fence.Get(), g.pre_value, frame.presenter_owned) ||
        !follows_copies(queue, g.screen_queue.Get(), g.screen_fence.Get(), g.screen_value, frame.presenter_owned) ||
        !follows_copies(queue, g.main_queue.Get(), g.main_fence.Get(), g.main_value, frame.presenter_owned)) {
        if (screen) ++g.stats.late_screens;
        trace_missed("the graphics card had not finished the copies when the picture was shown");
        return;
    }
    if ((!screen || !presented) && !g.have_motion) { retire(); return; }
    if (!frame.await_result) g.trial_adjacent = g.raster_adjacent = false;
    g.preview_exact = screen;
    g.awaiting_result = screen && frame.await_result;
    const auto& current = g.captured_context;
    frame.alternate.width = current.width;
    frame.alternate.height = current.height;
    g.observed_alternate = g.preview_exact && current.SameScene(frame.alternate) &&
        current.generation == frame.alternate.generation ? frame.alternate.placement : shadow::Placement{};
    compute(queue, screen ? presented : nullptr, exec);
}

void PresentResult(const void* swapchain, uint64_t ordinal, bool accepted)
{
    if (!swapchain || !g.pending_receipt.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(g.m);
    const auto slot = std::find_if(g.pending_presents.begin(), g.pending_presents.end(),
        [&](const Presentation& p) { return p.swapchain == swapchain && p.ordinal == ordinal; });
    // The real presentation endpoint. A duplicate or unknown result times nothing.
    const bool matched = slot != g.pending_presents.end();
    g.present_times.Acknowledged(swapchain, ordinal, matched, accepted, present_clock_us());
    if (!matched) return;
    auto frame = *slot;
    *slot = {};
    g.pending_receipt.store(std::any_of(g.pending_presents.begin(), g.pending_presents.end(),
        [](const Presentation& p) { return p.swapchain != nullptr; }), std::memory_order_release);
    if (!accepted) {
        frame.eligible = frame.submitted = false;
        ++g.stats.rejected_presents;
    }
    ObserveDelivery(frame);
    log_coverage_if_due();
    if (accepted) {
        na::referee_ledger::Frame(); // the ledger's clock: one accepted real presentation
        na::observe::TickSamplerAf();
    }
    if (swapchain != g.swapchain) return;
    if ((g.phase == Phase::PreSubmitted || g.phase == Phase::MainRecorded || g.phase == Phase::MainSubmitted) &&
        ordinal == g.pre_ordinal) {
        g.pre_accepted = accepted;
        if (!accepted && g.phase == Phase::PreSubmitted) retire(); // with the current picture taken, only the pair is lost
    } else if (g.phase == Phase::Computing && g.awaiting_result && ordinal == g.main_ordinal) {
        g.main_accepted = accepted;
        g.awaiting_result = false;
        if (!accepted) retire();
    }
}

uint64_t TakeNativeScreenLoss(const void* swapchain)
{
    if (!enabled() || !g.visual_rollback.load(std::memory_order_relaxed)) return 0;
    std::lock_guard<std::mutex> lock(g.m);
    const auto next = std::find_if(g.visual.begin(), g.visual.end(), [swapchain](const VisualEvidence& v) {
        return v.chain == swapchain && v.pending;
    });
    if (next == g.visual.end()) return 0;
    const uint64_t proof = next->proof;
    g.visual.erase(next);
    update_visual_pending();
    return proof;
}

bool TakeTrialSample(uint64_t ticket, TrialSample& sample)
{
    if (!ticket || ticket != g.trial_sample_ticket.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lock(g.m);
    if (ticket != g.trial_sample_ticket.load(std::memory_order_relaxed)) return false;
    sample = g.trial_sample;
    g.trial_sample_ticket.store(0, std::memory_order_relaxed);
    return true;
}

uint8_t SceneJitterAmount(const void* swapchain, shadow::Path path, uint64_t color,
                         uint64_t depth, uint64_t generation, uint64_t frame, uint64_t screen_proof)
{
    if (!swapchain || !color || !depth || !generation || !enabled()) return normal_jitter;
    const unsigned index = jitter_index(path);
    if (!(g.jitter_active.load(std::memory_order_acquire) & (1u << index))) return normal_jitter;
    std::lock_guard<std::mutex> lock(g.m);
    auto& control = g.jitter_controls[index];
    const auto& scene = control.scene;
    const bool rotating = path == shadow::Path::Native11 && screen_proof && scene.native_screen_proof;
    if (control.source != swapchain || path != scene.placement.path || depth != scene.depth ||
        generation != scene.generation || (color != scene.color && !rotating) || frame < control.ordinal)
        return normal_jitter;
    const auto phase = control.trial.Current();
    control.trial.Tick(GetTickCount64());
    if (phase != control.trial.Current()) {
        if (control.trial.Current() == JitterTrial::Phase::Cooldown) log_jitter(control.trial, path, frame);
        publish_jitter(index);
    }
    return control.trial.Amount();
}

bool SceneOverlays(const void* swapchain, shadow::Path path, const char** why)
{
    const unsigned index = jitter_index(path);
    const bool off = swapchain && enabled() && (g.overlays_off.load(std::memory_order_acquire) & (1u << index));
    if (why) *why = off && g.overlay_why[index] ? g.overlay_why[index] : "overlays on the frame's sample (scene content drawn without the depth test)";
    return !off;
}

void NoteSceneMeshes(shadow::Path path, uint64_t ordinal, uint64_t overlays_moved, uint64_t left_unjittered)
{
    g.meshes[jitter_index(path)].Note(ordinal, {overlays_moved, left_unjittered});
}

void NoteLeftByClass(shadow::Path path, const uint64_t (&left)[kLeftClasses])
{
    const unsigned index = jitter_index(path);
    for (unsigned c = 0; c < kLeftClasses; ++c)
        if (left[c]) g.left_by_class[index][c].fetch_add(left[c], std::memory_order_relaxed);
}

uint32_t CoverageMoveMask(shadow::Path path)
{
    return enabled() ? g.coverage_mask[jitter_index(path)].load(std::memory_order_acquire) : 0u;
}

CoverageDecision LastCoverageDecision(shadow::Path path)
{
    const unsigned index = jitter_index(path);
    // Both hosts ask here before setting the next draw mask. A retired
    // motion warning need not wait several seconds for another window.
    if (CoverageMotion(index).Failed()) {
        std::lock_guard<std::mutex> lock(g.m);
        auto& coverage = g.jitter_controls[index].coverage;
        const uint64_t before = coverage.Decisions();
        if (CoverageMotion(index).Failed() && coverage.RejectMotion(GetTickCount64())) {
            publish_coverage(index, before);
            na::eventlog::Emit("referee_coverage_trial", "path=%s phase=watch moved_mask=0x%02x motion_rejected=1 why=\"%s\"",
                               index == 0 ? "native11" : "dx12", coverage.MoveMask(), coverage.Why());
        }
    }
    CoverageDecision d;
    d.decisions = g.coverage_decisions[index].load(std::memory_order_acquire);
    d.cls = g.coverage_last_class[index].load(std::memory_order_relaxed);
    d.kept = g.coverage_last_kept[index].load(std::memory_order_relaxed);
    d.harm = g.coverage_last_harm[index].load(std::memory_order_relaxed);
    d.trial = g.coverage_trial[index].load(std::memory_order_relaxed);
    d.unexplained = g.coverage_unexplained[index].load(std::memory_order_relaxed);
    return d;
}

void SetCoverageMaskForTests(shadow::Path path, uint32_t mask)
{
    g.coverage_mask[jitter_index(path)].store(mask, std::memory_order_release);
}

// VARIANT: referee/sample-locked-dropout
// Whether the meshes of this scene that kept the game's own viewport should take the frame's
// sample: the dropout watch is trying that, or has proved it on this scene.
bool SceneStillMeshes(const void* swapchain, shadow::Path path, uint64_t color, uint64_t depth,
                      uint64_t generation, uint64_t frame, uint64_t screen_proof)
{
    if (!swapchain || !color || !depth || !generation || !enabled()) return false;
    const unsigned index = jitter_index(path);
    if (!(g.still_meshes_active.load(std::memory_order_acquire) & (1u << index))) return false;
    std::lock_guard<std::mutex> lock(g.m);
    const auto& control = g.jitter_controls[index];
    const auto& scene = control.scene;
    // A move that is still being tried needs its judge, and there is none while the view moves. One that was proved on this
    // scene stays: until 2026-12-27 it too was taken away after some five seconds of movement, and the dropouts came back.
    const bool proved = control.dropout.Current() == DropoutWatch::Phase::Kept || (control.trial.MoveUnjittered() && !control.trial.MoveOnTrial());
    if (control.source != swapchain || path != scene.placement.path || frame < control.ordinal ||
        (!proved && (!control.dropout_observed_at || GetTickCount64() - control.dropout_observed_at > 4 * every_ms() + kStuckMs))) return false;
    const bool rotating = path == shadow::Path::Native11 && screen_proof && scene.native_screen_proof;
    if (depth != scene.depth || generation != scene.generation || (color != scene.color && !rotating)) return false;
    return control.dropout.MoveStillMeshes() || control.trial.MoveUnjittered();
}

void InvalidatePresentation(const void* swapchain)
{
    std::lock_guard<std::mutex> lock(g.m);
    if (swapchain && g.kind_screen == swapchain) forget_kind_screen_locked();
    for (unsigned i = 0; i < g.jitter_controls.size(); ++i) {
        if (g.jitter_controls[i].source == swapchain) {
            discard_jitter_recipes(i);
            g.jitter_controls[i] = {};
            publish_jitter(i);
        }
        // The swap chain is gone: nothing of it is carried to another one.
        if (i < 2 && g.coverage_carry_source[i] == swapchain) { g.coverage_carry_source[i] = nullptr; g.coverage_carry[i] = {}; }
    }
    if (g.trial_source == swapchain) {
        g.trial_source = nullptr;
        g.trial_last_ticket = g.trial_last_ordinal = 0;
        g.trial_sample_ticket.store(0, std::memory_order_release);
    }
    for (auto& p : g.pending_presents) if (p.swapchain == swapchain) p = {};
    g.pending_receipt.store(std::any_of(g.pending_presents.begin(), g.pending_presents.end(),
        [](const Presentation& p) { return p.swapchain != nullptr; }), std::memory_order_release);
    if (g.trace_source == swapchain) {
        g.trace_source = nullptr;
        clear_parity_locked();
    }
    g.visual.erase(std::remove_if(g.visual.begin(), g.visual.end(),
        [swapchain](const VisualEvidence& v) { return v.chain == swapchain; }), g.visual.end());
    update_visual_pending();
    if (g.screen_only_source == swapchain) g.screen_only_source = nullptr;
    if (g.tile_source == swapchain) g.tile_source = nullptr;
    if (g.preview_source == swapchain) {
        g.recent.Clear();
        g.preview_pending = false;
        g.preview_source = nullptr;
    }
    if (g.swapchain && swapchain != g.swapchain) return;
    g.preview_exact = false;
    switch (g.phase) {
    case Phase::PreRecorded: case Phase::MainRecorded:
        g.invalidated = true;
        break;
    case Phase::PreSubmitted: case Phase::MainSubmitted:
        ++g.stats.unpaired;
        retire();
        break;
    default: break;
    }
}

bool ParityRoleSwapSeen(const void* swapchain, const PlacementScope& scope)
{
    if (!swapchain || !scope || !enabled() || !g_parity_seen.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> lock(g.m);
    return g.trace_source == swapchain && scope.OwnsPicture(g.trace_context) &&
        g.parity.Recognized() && GetTickCount64() - g.parity_at <= 20000;
}
Stats GetStats()
{
    std::lock_guard<std::mutex> lock(g.m);
    return g.stats;
}

LastSample GetLastSample()
{
    std::lock_guard<std::mutex> lock(g.m);
    return g.last;
}

void EnableSampleReceiptForTests()
{
    std::lock_guard<std::mutex> lock(g.m);
    g.keep_receipt = true;
}

} // namespace na::referee::gpu
