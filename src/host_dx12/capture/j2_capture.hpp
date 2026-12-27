// J2 evidence capture.
//
// Bounded, asynchronous, per-submission capture of what live DLAA actually ran on:
// J2's colour input, depth32, motion and DLSS output (copied in the SAME command list
// right after the evaluate, so GPU order makes them exactly this evaluation's data,
// whichever route recorded it), plus the image handed to Present.
//
// Ownership rules (the request):
//   * one immutable ring slot per evaluation, with its own readback buffers and its own
//     allocator/list for the back-buffer copy: no shared allocator reset, no reuse of a
//     slot whose GPU work may still be pending;
//   * files are written by a worker thread only after the slot's fence values complete;
//     the render thread never waits on the GPU;
//   * an evaluation whose list was not submitted is discarded; if the list may still be
//     submitted later (inline: the copies live in the game's list) the slot is retired
//     for the rest of the session instead of being reused.
//
// Output: <dir>\NNNNN-{color,depth,motion,dlssout,present}.nacap, NNNNN-meta.json and a
// one-line-per-frame index.csv; NNNNN-present.jpg to look at. A .nacap is the readback footprint
// (row_pitch in meta), compressed (core/capture_codec.hpp); na_recordings turns it back into the .raw older tools read.
// Separate from capture/frame_capture (native-NGX path), which is left unchanged.
#pragma once
#include "host_dx12/capture/referee_gpu.hpp"

#include <d3d12.h>

#include <cstdint>

#include "host_dx12/diag/motion_origin.hpp"

namespace na::capture::j2 {

// Identity of one evaluation, as J2 knew it while recording.
struct Identity {
    uint64_t present_ordinal = 0;  // J2 frame counter (Present ordinal) at record time
    uint64_t submission = 0;       // J2 submission counter when recorded
    uint64_t recording = 0;        // producers' recording id of the list holding the copies (inline), else 0
    uint64_t view_color = 0, view_depth = 0; // selected scene colour / depth object ids
    uint32_t view_id = 0;          // DLSS view id
    uint32_t route = 0;            // 1 between, 2 inline (route_selector::Route)
    uint32_t route_mode = 0;       // 0 auto, 1 forced between, 2 forced inline
    uint32_t history_generation = 0;
    uint64_t insertion_signature = 0; // the boundary the inline trigger matched (writer pso, occurrence)
    uint64_t referee_boundary = 0; // actual sampled boundary, same identity used by the route preview
    uint32_t color_sub = 0;        // scene colour subresource copied
    uint32_t width = 0, height = 0, color_format = 0;
    float jitter_x = 0, jitter_y = 0; // pixels, as passed to DLSS
    float mv_scale_x = 1, mv_scale_y = 1;
    uint32_t reset = 0, camera_cut = 0;
    uint32_t preset = 0, sharpness = 0, debug_view = 0;
    uint64_t entry_pipeline=0,entry_root=0,entry_destination=0,entry_operation=0;
    uint32_t entry_barrier=0,entry_kind=0;
    // 2026-11-04 capture work.
    // The evaluation records its own final output (render-small: the DLSS output + HUD), so the
    // overlay's Present copy must not be attached to it (the old pairing put frame N+1's
    // presented picture into frame N's slot).
    bool owns_present = false;
    bool presentation_only=false; // HUD presentation capture; no substituted depth/motion from another frame
    bool evaluation_succeeded=true;
    uint64_t inputs_frame = 0;      // J2 frame the depth/motion/camera belong to
    bool camera_valid = false;      // the matrices below were the ones passed to the motion shader
    double vp_cur[16]{}, vp_prev[16]{}, inv_vp_cur[16]{}; // unjittered, row-major storage, row-vector algebra
    double eye[3]{};                // camera position derived from the VP (camera-relative VPs keep it ~constant)
    uint32_t camera_source = 0;     // 1 read, 2 from J1, 3 held still, 4 held, 5 extrapolated, 6 saved (Present source)
    uint64_t camera_age = 0;
    int64_t camera_offset = -1, camera_param = -1; // learned camera block slot
    uint64_t selection_version = 0; // live scene selection version the inputs used
    uint32_t tracker_restart = 0, cut_reason = 0;
    uint32_t depth_reversed = 0;
    uint32_t flow_loosen = 0, flow_ran = 0;
    na::diag::MotionOrigin motion_origin{};
    float raster_jitter_x = 0, raster_jitter_y = 0;
    uint32_t jitter_convention = 0;
    uint8_t referee_jitter_amount = 0;
    uint64_t jitter_epoch = 0;
    uint64_t hud_probe_source=0,hud_probe_generation=0;
    float flow_jitter_x=0,flow_jitter_y=0;uint32_t flow_jitter_convention=0;uint64_t flow_jitter_epoch=0;
    // What DLSS was actually given (RC 2026-11-06: flags were only inferable from source).
    bool dlss_hdr = false, dlss_depth_inverted = false, dlss_auto_exposure = false, dlss_mv_lowres = true, dlss_mv_jittered = false;
    bool dlss_bias_mask = false, jitter_shifted = false, game_motion_fed = false;
    float dlss_pre_exposure = 1.f, dlss_exposure_scale = 1.f;
    uint32_t dlss_quality = 0;
    int smear_mode = -1; // smear test variant (live_dlaa.cpp kSmearModes), -1 = not running
};

// Extra named planes (provenance, camera-only motion, flow residual/valid/mask, HUD layers...).
constexpr uint32_t kMaxExtra = 14; // + the un-blend layers L0/L1; scene/flow/provenance plus both HUD layers, scene/full snapshots and draw mask
struct ExtraPlane { const char* name = nullptr; ID3D12Resource* res = nullptr; D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; };

// Planes recorded after the evaluate, in the states they are in at that point.
struct Planes {
    ID3D12Resource* color = nullptr;  D3D12_RESOURCE_STATES color_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    ID3D12Resource* depth = nullptr;  D3D12_RESOURCE_STATES depth_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    ID3D12Resource* motion = nullptr; D3D12_RESOURCE_STATES motion_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    ID3D12Resource* output = nullptr; D3D12_RESOURCE_STATES output_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    ExtraPlane extra[kMaxExtra];
    uint32_t extra_count = 0;
};

using ExecuteFn = void(__stdcall*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);

// Arms a capture of `frames` consecutive evaluations (bounded by kMaxFrames) into `dir`.
void Request(uint32_t frames, const wchar_t* dir, uint32_t delay_ms = 0);
// Same, into %LOCALAPPDATA%\NeuralAlias\captures\j2-<timestamp> (hotkey / menu / ini).
bool RequestTimestamped(uint32_t frames, uint32_t delay_ms = 0);
enum class LightingTrial { None, Still, Turn1, Turn2, Slide };
enum class TrialStart { Started, Busy, FolderUnavailable, NotApplicable };
void SetFlatMapLightingTest(bool enabled);
bool FlatMapLightingTest();
constexpr uint32_t kLightingFrames = 30;
constexpr uint32_t kLightingDelayMs = 3000;
constexpr uint32_t kLightingWindowMs = 12000;
TrialStart StartLightingTrial(LightingTrial trial);
bool Armed(); // a capture is requested, its delay has passed, frames remain

// In J2's recording, right after a successful DLSS evaluate on `list`. Returns a token
// (0 = not captured: not armed, no free slot, allocation failed). The token also carries the
// referee's (capture/referee_gpu.hpp), so every Submitted/Discard below reaches both.
uint32_t RecordEvaluation(ID3D12GraphicsCommandList* list, const Planes& planes, const Identity& id);
// The referee alone, for an evaluation the capture is not armed for: call when Armed() is false
// and RefereeWanted() is true. Same token rules.
bool RefereeWanted();
uint32_t RecordReferee(ID3D12GraphicsCommandList* list, const Planes& planes, const Identity& id,
                       uint32_t render_w, uint32_t render_h, uint32_t output_w, uint32_t output_h,
                       na::referee::shadow::Context context);
// The list holding the token's copies was submitted on `queue` (signals the slot fence).
void Submitted(uint32_t token, ID3D12CommandQueue* queue, uint64_t submission, uint8_t tools = 0, uint8_t applied = 0);
// The token's list will not be submitted by J2. `may_still_run`: the copies are in a
// list someone else may still submit (inline) -> the slot is retired, never reused.
void Discard(uint32_t token, bool may_still_run);
// J2 closed a frame at Present: late scene writes observed after our insertion in it.
void OnFrameClosed(uint64_t present_ordinal, uint64_t late_writes);
// The image handed to Present (PRESENT state). Attached to this frame's submitted
// evaluation; copied on the slot's own list, executed with `exec` (the unhooked queue
// entry point, so J2 never observes it).
void OnPresent(ID3D12CommandQueue* queue, ID3D12Resource* presented, ExecuteFn exec,
               na::referee::gpu::Presentation frame = {});
bool NeedsPresentCapture(uint32_t token);

// Compact per-frame record kept in a ring for every frame (also frames without DLSS), so a
// capture shows the frames BEFORE and AROUND a stretch/reset, not only the evaluations.
struct FrameNote {
    uint64_t frame = 0, tick_ms = 0;
    uint32_t dlss = 0;              // 1 evaluated, 0 stretched/refused
    uint32_t reset = 0;
    float jitter_x = 0, jitter_y = 0;
    uint64_t selection_depth = 0, selection_color = 0, selection_version = 0;
    uint32_t camera_source = 0; uint64_t camera_age = 0;
    double eye[3]{};
    char why[96]{};                 // refusal / route note
};
void NoteFrame(const FrameNote& n);
// Automatic capture trigger (stretch burst, reset, fast camera motion, periodic). Arms
// `frames` evaluations unless a capture is running or the cooldown has not passed. Cheap.
void Trigger(const char* why, uint32_t frames);
void SetAutoTrigger(bool on, uint32_t max_sessions, uint32_t cooldown_ms);
// What the settings file asks to be captured by itself ([j2] capture_after_seconds, capture_auto; both 0 unless a test sets
// them). Once a run, from the first picture of either API that is ours.
void ArmFromSettings();

struct Stats {
    LightingTrial lighting_trial = LightingTrial::None;
    bool capture_busy = false; // includes the lead-in and pending frame writes
    uint32_t requested = 0, recorded = 0, submitted = 0, written = 0;
    uint32_t dropped_busy = 0, discarded = 0, retired = 0, errors = 0;
    uint32_t without_present = 0; // frames written without a presented image
    uint32_t triggers = 0, extra_skipped = 0; // automatic captures started / extra planes over the byte budget
};
Stats GetStats();
const wchar_t* Directory();
void Shutdown();

constexpr uint32_t kSlots = 8;
constexpr uint32_t kMaxFrames = 240;

} // namespace na::capture::j2
