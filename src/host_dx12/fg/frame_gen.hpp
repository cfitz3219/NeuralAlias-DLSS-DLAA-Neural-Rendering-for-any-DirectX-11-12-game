// Frame Generation (A59): NVIDIA DLSS Frame Generation (NGX feature 11,
// "DLSSG") driven by NeuralAlias in a game that never asked for it.
//
// What this module does NOT do: present anything. It only produces the
// generated pictures. The presenter (src/host_dx12/overlay/presenter.cpp)
// owns the swap chain, the copies of the real frame and the output textures,
// calls Generate() once per real frame on the game's direct queue, and paces
// the extra presents on its own thread.
//
// Inputs come with our own DLSS evaluate (OnEvaluate): the depth and motion
// vectors at render size, jitter and the motion-vector scale, copied into
// NeuralAlias-owned textures because the originals rotate.
//
// Modes (na::settings, [fg]): Fixed = always `multiplier` frames shown per
// rendered frame; Dynamic = the count is chosen every frame so the shown
// rate reaches the target (display refresh by default) without exceeding
// `multiplier`. ChooseCount() is the pure controller, exposed for tests.
//
// Safety: every NGX or D3D failure latches the feature OFF with a reason and
// the presenter falls back to showing real frames only. No GPU waits here.
#pragma once

#include <d3d12.h>
#include <dxgiformat.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <wrl/client.h>
#include "host_dx12/fg/camera.hpp"
#include "host_dx12/nr/nr_pass.hpp"

namespace na::fg {

// NGX runtime entry points (the ORIGINAL functions, not our detours).
struct Runtime {
    void* create_feature = nullptr;
    void* evaluate_feature = nullptr;
    void* release_feature = nullptr;
    void* allocate_parameters = nullptr;
    void* destroy_parameters = nullptr;
    void* get_capability_parameters = nullptr;
};
void SetRuntime(const Runtime& rt);
bool HasRuntime();

// Seen at the DLSS evaluate (render-size depth/motion, DLSS conventions:
// motion value * mv_scale = render pixels; jitter in render pixels).
struct EvalInputs {
    uint64_t engine_frame = 0;
    Camera camera{};
    bool camera_valid = false;
    ID3D12Resource* depth = nullptr;   // NPSR at call time; plane 0 copied
    ID3D12Resource* motion = nullptr;  // NPSR at call time
    uint32_t render_w = 0, render_h = 0, out_w = 0, out_h = 0;
    float jitter_x = 0, jitter_y = 0;
    float mv_scale_x = 1, mv_scale_y = 1;
    uint32_t depth_base_x = 0, depth_base_y = 0, mv_base_x = 0, mv_base_y = 0;
    bool mv_low_res = true;
    uint32_t reset = 0;
    uint32_t depth_inverted = 0;
    uint32_t mv_jittered = 0;
    // Route B (DLSS added by NeuralAlias): no game camera exists. The motion is our own measured
    // screen motion, so the runtime gets the all-zero camera that was proven offline
    // (fg_capture_replay "zero", 2026-11-25) instead of being refused for having none.
    bool camera_free = false;
    // Why `reset` is set (counted for the results log): 1 our confirmed scene cut, 2 any other
    // DLSS history restart (resize, mode change, first frame of a pair, resume).
    uint32_t reset_reason = 0;
    float camera_near = 0.1f, camera_far = 1000.f, vertical_fov = 1.04719755f;
    bool infinite_depth = false;
    // Where our own measurement can find a scene cut on the graphics card: writes one word (1: this picture follows a cut)
    // into the buffer it is given, on the list it is given, and says whether it did. The reset itself comes a picture or
    // two later, so until then this word keeps the generated pictures off the screen (CutWord).
    std::function<bool(ID3D12GraphicsCommandList*, ID3D12Resource*)> cut_word;
    bool camera_jump = false; // the game's camera jumped on this picture (handover::CameraJumps says whether that counts)
    nr::GameFrame picture{};
    bool whole_grid = false; // set from the actual depth and motion textures at capture
};
// Route B: where the package keeps NVIDIA's Frame Generation file (read-only; nothing is copied).
// Used for the plain-words reason when the runtime is missing or too old.
void SetRuntimeFolder(const wchar_t* folder);
// What the menu can say before Frame Generation is switched on: false + reason when it cannot run
// here (file missing or too old, GPU or driver unsupported). Cheap; reads NVIDIA's capability record.
bool Available(char* reason, size_t reason_size);
// The nvngx_dlssg.dll that was loaded (after the feature was created) or found (before).
struct RuntimeFile { char path[260]; char version[32]; bool loaded; };
RuntimeFile GetRuntimeFile();
constexpr uint32_t kNeededMajor = 310, kNeededMinor = 9; // driver-store 310.2.1 fails (Backbuffer extent)
bool WantsInputs(); // enabled, runtime present, not latched
// Releasing while the game keeps running (another count or model chosen with Frame Generation on): the
// depth and motion copies are written by lists the game's side records and submits, so they may not be
// released on the presenter's word alone. HoldInputs(true) stops new recordings; InputsQuiet() says that
// every recorded list was submitted and the graphics card finished the last one. Only then Shutdown().
// `unsubmitted`: how many recorded lists have not been submitted yet (for the log).
void HoldInputs(bool hold);
bool InputsQuiet(uint32_t* unsubmitted = nullptr);
bool Holding();     // something made on a device is still held (released by Shutdown), or a feature or provider is being made
// NVIDIA's feature is made beside the game, on a thread of its own (never inside Generate: The RTX run
// 2026-12-03 measured 1.4 s there). Before NVIDIA's runtime itself is let go, wait for a running creation. AMD's
// provider is made in the same way: this waits for that one too, also when nobody wants it any more.
bool WaitIdle(uint32_t timeout_ms);
uint64_t OfferedCount();   // frames DLAA offered in total, also those whose depth or motion could not be used (never reset)
bool Latched();            // the runtime refused or stopped; the next choice in the menu tries again
uint64_t GeneratedCount(); // pictures generated in total, both families (never reset)
void OnEvaluate(ID3D12GraphicsCommandList* list, const EvalInputs& in);
// The Present of this picture is over: inputs that still wait for it are not needed any more.
void PictureShown(const nr::GameFrame& shown);
// The game starts this list again: what was recorded on it and not submitted never will be.
void OnCommandListReset(ID3D12GraphicsCommandList* list);
// Publish recorded inputs only after their actual queue submission. Nested
// inside NR's submission wrapper; its small input lock never calls into NR.
using ExecuteFn = void (STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
void Execute(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*, ExecuteFn);

// One real frame, as the presenter sees it.
struct FrameInfo {
    ID3D12Resource* color = nullptr;   // NeuralAlias copy of the finished frame, NON_PIXEL_SHADER_RESOURCE
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t width = 0, height = 0;
    bool hdr = false;                  // colour buffer is HDR (PQ or scRGB)
    float base_frame_ms = 0;           // smoothed interval between the game's presents
    float display_hz = 0;              // refresh rate of the display the game is on (0 = unknown)
    uint64_t frame_id = 0;             // increments once per real frame
    ID3D12CommandQueue* queue = nullptr; // queue on which Generate's list will execute
    // Optional, A62: a >= 4-byte buffer (UNORDERED_ACCESS at rest) the runtime
    // sets to non-zero in its first byte when the generated pictures should
    // NOT be shown this frame (its own full-screen-menu detection). The
    // presenter reads it back and shows the real frame only.
    ID3D12Resource* disable_flag = nullptr;
    // Optional: the finished frame WITHOUT the HUD (back-buffer format and size,
    // NON_PIXEL_SHADER_RESOURCE). Given, the runtime is told it has HUD-less colour;
    // the feature is created again when this choice changes. Null = as before.
    ID3D12Resource* hudless = nullptr;
    // Optional, with hudless: the HUD for NVIDIA's own UI recomposition (UserInterfaceRecompositionEnabled=1).
    // ui: four channels, colour pre-multiplied by alpha (backbuffer = ui + (1 - alpha) * hudless);
    // ui_alpha: one channel, 0..1. Either is enough. Both NON_PIXEL_SHADER_RESOURCE, back-buffer size.
    ID3D12Resource* ui = nullptr;
    ID3D12Resource* ui_alpha = nullptr;
    float min_luminance = 0.f, max_luminance = 1000.f; // display nits when available
    nr::GameFrame picture{};
    bool submitted_scene = false; // this chain's provider delivered the current scene
};

enum class InputMatch { Exact, ScaledScene, WrongFrame, WrongSize };

// A game can enlarge the reconstructed scene before drawing its interface.
// The depth and motion stay on the render grid. Only accept a uniform enlargement
// of a complete, submitted scene with the very same provider and frame ordinal.
inline InputMatch MatchInputs(const FrameInfo& f, const EvalInputs& in)
{
    if (!f.picture.Matches(in.picture)) return InputMatch::WrongFrame;
    if (f.picture.source == nr::FrameSource::External ||
        (f.width == in.out_w && f.height == in.out_h)) return InputMatch::Exact;
    if (!f.submitted_scene || !in.camera_free || !in.mv_low_res || !in.whole_grid ||
        in.depth_base_x || in.depth_base_y || in.mv_base_x || in.mv_base_y) return InputMatch::WrongSize;
    return nr::UniformEnlargement(in.render_w, in.render_h, in.out_w, in.out_h, f.width, f.height)
        ? InputMatch::ScaledScene : InputMatch::WrongSize;
}

// Start asynchronous setup only, using the current owned scene while the HUD is checked.
void PrepareDuringSearch(ID3D12Device* device, const FrameInfo& f);

// Records the generated frames for `f` on `list` (open, ours, executed by
// the caller on the game's direct queue AFTER the game's frame). Writes
// outputs[0..n-1] (UNORDERED_ACCESS at rest, back-buffer format, display
// size) and returns n (0 when off, starting, paused or latched; `reason`
// then says why in plain words). Never more than `capacity`. NVIDIA's feature is never created
// inside this call: while it is being made beside the game the answer is 0 ("starting").
uint32_t Generate(ID3D12GraphicsCommandList* list, ID3D12Device* device, const FrameInfo& f,
                  ID3D12Resource* const* outputs, uint32_t capacity);

// After a Generate that returned > 0: the word of the picture it generated from (EvalInputs::cut_word; a buffer in COMMON
// between lists), or null where nothing was measured.
Microsoft::WRL::ComPtr<ID3D12Resource> CutWord();

// Pure controller for Dynamic mode (A72, per NVIDIA's DLSS-G contract): how
// many frames to generate so that (count + 1) * base rate reaches
// `target_fps` (the display's refresh rate unless the user set a target),
// never below 1 (2x) and never above `max_count`; `previous` adds hysteresis
// so the count does not flicker on a borderline base rate. An unknown rate
// or target yields 1. Only max_count == 0 yields 0.
uint32_t ChooseCount(float base_frame_ms, float target_fps, uint32_t max_count, uint32_t previous);

struct Stats {
    uint32_t runtime_present;
    uint32_t enabled;
    uint32_t active;            // feature created, generating
    uint32_t latched_off;
    uint32_t mode;              // 0 fixed, 1 dynamic
    uint32_t multiplier;        // configured (fixed value / dynamic maximum)
    uint32_t max_supported;     // frames the runtime can generate per real frame (0 = unknown)
    uint32_t last_count;        // generated for the last real frame
    uint32_t width, height;     // feature extent
    uint64_t evaluates;         // DLSS-G evaluates submitted
    uint64_t generated;         // frames generated in total
    uint64_t real_frames;       // real frames offered to Generate
    uint64_t skipped;           // real frames with no generation (no fresh inputs, starting, ...)
    uint64_t inputs_recorded, inputs_submitted, inputs_overwritten, missing_inputs;
    uint64_t inputs_forgotten;  // recorded on lists the game threw away without submitting them
    uint64_t resets_cut, resets_other; // runtime resets: our confirmed scene cut / any other history restart
    float target_fps;           // what dynamic mode aims for
    char reason[112];
};
Stats GetStats();
// Route B (camera_free), after a Generate that returned > 0: the motion Frame Generation used, for the
// still-area steadying on the same list. `filled` = the motion with "nothing known" (exactly zero) vectors
// filled from neighbours, without the dead zone (NON_PIXEL_SHADER_RESOURCE, render size, value * mv_scale =
// render pixels). `reset`: the runtime was told to restart its history for this frame. Null `filled` when
// the last Generate did not use prepared motion (Route A, or the format has no typed UAV stores).
struct UsedMotion { ID3D12Resource* filled; float mv_scale_x, mv_scale_y; uint32_t reset; uint64_t frame_id; };
UsedMotion LastUsedMotion(); // call on the presenter's thread right after Generate (same lock order)
void SubmittedGeneration(ID3D12GraphicsCommandList*, ID3D12Fence*, uint64_t value);
void ResetLatch();
// Route B live Frame Generation, the one place both Home menus set it: generated pictures per
// rendered frame (0 = Off, 1 = x2, 2 = x3), clamped to what this build offers. Applies at once
// (no restart), remembered for this game, and logged.
void SetLiveChoice(uint32_t generated);
void Shutdown(); // releases the feature and resources (game exit / tests)
// A73: the presenter is not offering frames right now for a reason of its
// own (the NeuralAlias menu is open, the format allows no generation): the
// status text says so instead of showing the last message from before.
void NotePaused(const char* why);

} // namespace na::fg
