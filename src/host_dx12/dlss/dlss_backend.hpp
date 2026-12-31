// C6: the generic "feed DLSS" backend.
//
// Given colour, depth, motion vectors and jitter for a frame, this module
// creates and evaluates NVIDIA DLSS Super Resolution (or DLAA) and writes the
// result into an output texture. It knows nothing about any game: everything
// in Phases 3-4 (FSR/XeSS interception, generic discovery, adapters) plugs in
// by filling an EvalDesc, or an abundance::Frame plus resources (FromFrame).
//
// NGX entry points come from one of three places (Api):
//   * our own NGX instance          InitOwn()  (needs the NGX static library)
//   * a game's existing NGX runtime Attach()   (the proxy's original functions)
//   * a test fake                   Attach()
//
// GPU safety: nothing here waits on the GPU. A feature that has to be
// recreated (output size, quality, flags or a larger render size) is retired
// and released only after the host's fences prove the GPU finished EVERY
// evaluation that used it (Gate 2 R-301). Each tracked evaluation has its own
// fence, so work on independent queues can never vouch for another queue
// (Gate 1 R-202). A use whose completion can never be proven (never seen
// submitted, or Signal failed) marks the feature tainted for
// good: it is released only at Shutdown. Every created handle stays owned
// until it is released exactly once (R-305): when no feature slot is free, a
// new feature is refused for that frame instead.
//
// Views (R-303): each source of frames (an FSR/XeSS context, a game view) has
// its own view_id and therefore its own feature and temporal history. Ids must
// never be reused for a different source; ReleaseView() retires a view when its
// source is destroyed. Work recorded on one device is refused on another. If a
// view's evaluations are submitted on different queues, BeforeExecute() makes
// the later submission's queue wait (GPU-side) for the earlier evaluation, so
// one history is never used concurrently (Gate 2 R-303). Frames recorded
// ahead on separate lists use separate features with reset history while the
// predecessor is unsubmitted. This permits reversed submission without racing
// one feature's mutable GPU state. Completion-record exhaustion refuses before
// recording NGX work. Command lists must not be reset/replayed before tracking
// their submission and completion; raw list identity is not a recording epoch.
// Ordering applies per feature: a view that moves to a new feature starts
// from reset and is not ordered against the old one.
// The caller keeps every input/output resource alive until its submission
// completes; NGX does not take references.
//
// Failure policy: any NGX failure latches the backend OFF with a plain-language
// reason; Evaluate then returns false and records nothing further.
#pragma once

#include <d3d12.h>

#include "core/upscaler_choice.hpp"

#include <cstdint>

namespace abundance {
struct Frame;
}

namespace na::dlss {

// Same numeric values as NVSDK_NGX_PerfQuality_Value.
enum class Quality : int {
    MaxPerformance = 0,
    Balanced = 1,
    MaxQuality = 2,
    UltraPerformance = 3,
    UltraQuality = 4,
    DLAA = 5,
};
const char* QualityName(Quality q);
// The quality mode whose scale factor is closest to output/render (DLSS uses
// the exact render size given; the mode only selects its internal model).
// Equal sizes -> DLAA.
Quality QualityForScale(uint32_t render_w, uint32_t render_h, uint32_t out_w, uint32_t out_h);

// NGX entry points, typed opaquely so this header stays SDK-free. Each is the
// matching NVSDK_NGX_D3D12_* function (EvaluateFeature may be the _C variant:
// the progress callback argument is always null).
struct Api {
    void* get_capability_parameters = nullptr; // (NVSDK_NGX_Parameter**)
    void* allocate_parameters = nullptr;       // (NVSDK_NGX_Parameter**)
    void* destroy_parameters = nullptr;        // (NVSDK_NGX_Parameter*)
    void* create_feature = nullptr;            // (list, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**)
    void* evaluate_feature = nullptr;          // (list, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, callback)
    void* release_feature = nullptr;           // (NVSDK_NGX_Handle*)
};

// What the runtime reports for DLSS Super Resolution on this device. This is
// also the per-backend capability record the frame contract consumes (A3).
struct Capabilities {
    bool attached = false;            // an NGX runtime is connected
    bool own_instance = false;        // true when InitOwn() created it
    bool available = false;           // SuperSampling.Available
    bool needs_driver_update = false; // SuperSampling.NeedsUpdatedDriver
    uint32_t min_driver_major = 0, min_driver_minor = 0;
    int32_t feature_init_result = 0;  // SuperSampling.FeatureInitResult (NGX code)
    bool optimal_settings = false;    // the DLSSOptimalSettingsCallback is present
    bool latched_off = false;
    bool start_failed = false;        // the last start did not get as far as an evaluation; reason says why
    char reason[128] = {};            // plain language when !available or latched
};

// DLSS's answer for one output size and quality mode. Render sizes between
// min and max can be used per frame without recreating the feature (dynamic
// resolution); render extents need no particular alignment.
struct OptimalSettings {
    bool valid = false;
    uint32_t render_w = 0, render_h = 0; // recommended
    uint32_t min_w = 0, min_h = 0, max_w = 0, max_h = 0;
};

struct EvalDesc {
    // Inputs in NON_PIXEL_SHADER_RESOURCE (or PIXEL|NON_PIXEL) state, output
    // in UNORDERED_ACCESS state, all on the device NGX was initialised with.
    ID3D12Resource* color = nullptr;
    ID3D12Resource* depth = nullptr;
    ID3D12Resource* motion = nullptr;
    ID3D12Resource* output = nullptr;
    ID3D12Resource* exposure = nullptr; // optional 1x1 exposure texture
    // Optional NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask: render-size single-channel
    // mask (NON_PIXEL_SHADER_RESOURCE), 1 = trust this frame's colour (HUD protection), 0 = normal.
    ID3D12Resource* bias_current_color = nullptr;
    uint32_t render_w = 0, render_h = 0; // valid region of colour/depth (top-left)
    // REVIEW-G2-001: largest render size this source will use (dynamic resolution).
    // The feature is created at this size once; per-frame render sizes up to it
    // reuse the feature and its history. 0 = use render_w/render_h.
    uint32_t max_render_w = 0, max_render_h = 0;
    uint32_t out_w = 0, out_h = 0;
    // Jitter in render-space pixels. Convention (measured on RTX hardware,
    // dlss_real_test, 2026-10-24): the colour sample for a pixel was taken at
    // (pixel centre - jitter). Passing the opposite sign blurs the result.
    float jitter_x = 0.f, jitter_y = 0.f;
    // Motion-vector scale (NGX MV.Scale): multiplying the stored motion values by
    // it gives motion in PIXELS OF THE MOTION TEXTURE'S OWN RESOLUTION, i.e.
    // render-resolution pixels when mv_display_res is false (MVLowRes) and
    // output-resolution pixels when it is true. Normalised [-1,1]-style motion
    // therefore uses that texture's width/height (see FromFrame).
    float mv_scale_x = 1.f, mv_scale_y = 1.f;
    float pre_exposure = 1.f;
    float exposure_scale = 1.f; // multiplier applied to colour before upscaling (DLSS.Exposure.Scale)
    uint64_t view_id = 0;       // source of these frames (see Views above); 0 = the default view
    // The related native and folded views share a group. A smaller feature's creation can
    // corrupt an existing larger feature with preset M, so rebuild that feature before reusing it.
    uint64_t ordered_feature_group = 0;
    Quality quality = Quality::MaxQuality;
    // DLSS render preset (NVSDK_NGX_DLSS_Hint_Render_Preset_*: 10 J, 11 K, 12 L, 13 M);
    // 0 = NVIDIA's default for the quality mode. Applied when the feature is created.
    uint32_t preset = 0;
    bool reset = false;
    bool hdr = false;            // linear HDR colour (IsHDR)
    bool depth_inverted = false; // reversed-Z
    bool mv_jittered = false;    // motion includes the jitter delta
    bool mv_display_res = false; // motion is at output resolution (MVLowRes off)
    bool auto_exposure = false;  // let DLSS compute exposure (ignored when exposure given)
    // The output goes back into the game's own scene, so its alpha must still be the game's (dlss/scene_alpha.hpp).
    // Off where the frame replaces another upscaler's: the game already expects what that one writes.
    bool keep_scene_alpha = true;
    // Perspective defaults for camera-free reconstruction. A source with measured projection
    // data supplies its actual finite planes and vertical FOV (radians).
    float camera_near = 0.1f, camera_far = 1000.f, vertical_fov = 1.04719755f;
    bool infinite_depth = false;
    // A feature this frame needs is made on a thread of its own, and until it is there Evaluate refuses the frame (Loading()
    // is then true: not a failure, nothing was recorded, nothing to log or to count). For a caller that shows the game's own
    // picture for a refused frame. Off: it is made on the frame, which waits for NVIDIA however long that takes.
    bool load_beside = false;
    // With load_beside: the picture shown meanwhile is the drawn one enlarged, and it is on screen already or the size has
    // just changed. One more of those is hardly seen, a held frame is felt: nothing is waited for.
    bool never_hold = false;
};

// Returns nullptr when the description is usable, else a plain-language reason.
const char* Validate(const EvalDesc& d);

// GPU resources for one frame, matched to an abundance::Frame by the provider.
struct FrameResources {
    ID3D12Resource* color = nullptr;
    ID3D12Resource* depth = nullptr;
    ID3D12Resource* motion = nullptr;
    ID3D12Resource* output = nullptr;
    ID3D12Resource* exposure = nullptr;
    bool depth_inverted = false;
};
// Converts a validated frame-contract Frame into an EvalDesc. Uses the core's
// validate_inputs(Feature::reconstruction) first, so every contract rule
// applies. Returns false with a reason when the frame cannot drive DLSS.
bool FromFrame(const abundance::Frame& f, const FrameResources& r, Quality q, EvalDesc* out, const char** reason);

// Our own NGX instance on `device` (games with no DLSS of their own). Needs a
// build with the NGX static library (NA_HAVE_NGX_LIB); otherwise returns false
// with a reason. `data_path` is a writable folder for NGX logs/cache.
bool UsingFsr316();
bool Fsr316GenerationAvailable();

// ---- DLSS | FSR 3.1: the player's choice (core/upscaler_choice.hpp) -----------------------------
// The family asked for ([j2] upscaler). Before the backend starts it decides what InitOwn starts.
// While our own DLSS or FSR runs, a different usable family is switched to WITH NO RESTART. The old
// family keeps rebuilding the picture while the other is got ready ahead on a thread of its own (NVIDIA's
// runtime towards DLSS, and both ways the first feature of every view in use, so the switching frame makes
// none) and while Frame Generation / Neural Rendering still hold their work (the hold probe). Leaving DLSS
// for FSR 3.1 keeps our NVIDIA runtime started, holding no feature, so the way back does not wait for it.
// Then Evaluate refuses frames (records nothing) for the moment it takes the graphics card to finish
// the old family's last uses, lets the old family go and starts the other on the same device. A switch that cannot
// be made within kUpscalerSwitchGiveUpMs is called off with its reason in the log; a family that
// fails to start is given up for this run and the one that worked is started again.
constexpr uint64_t kUpscalerSwitchGiveUpMs = 2500;
void SetUpscalerWanted(na::upscaler::Family family);
// A switch was asked for and is not made yet (Evaluate returns false meanwhile: not a failure).
bool UpscalerSwitchPending();
// The game draws on another graphics device now: lets go of the one in use, without waiting. True when nothing holds the
// upscaler to another device any more (EnsureOn can start it on `next`). False: the graphics card is still finishing work
// made with it, or Frame Generation still holds some (it lets go while this is asked); ask again a little later.
bool LeaveOtherDevice(ID3D12Device* next);
// NVIDIA's other products (Frame Generation by DLSS, Neural Rendering) must not run: FSR is the family
// in use or a switch is on its way.
bool NvidiaProductsHeld();
// True while something outside this module still holds work made with the family in use.
void SetUpscalerHoldProbe(bool (*holds)());
struct UpscalerMenu {
    bool offered = false;      // the choice exists here (our own DLSS / FSR, card known)
    bool dlss_offered = false, fsr_offered = false;
    na::upscaler::Family family = na::upscaler::Family::Dlss; // in use now
    bool pending = false;
    int did_not_start = -1;    // the family the last switch asked for, when it did not start and the other one stayed (-1: none). It can be chosen again.
};
UpscalerMenu GetUpscalerMenu();
// Tests: the facts InitOwn would read from the card and the folder.
void SetUpscalerFactsForTests(const na::upscaler::Facts* facts);
bool InitOwn(ID3D12Device* device, const wchar_t* data_path);
// Route B live Frame Generation: one extra folder NVIDIA's runtime searches (read-only) for its
// feature files (nvngx_dlssg.dll), given to our own NGX instance at start-up. Empty = none.
void SetOwnSearchFolder(const wchar_t* folder);
const wchar_t* OwnSearchFolder();
// NeuralAlias's own DLSS file (nvngx_dlss.dll) in a folder of its own, searched BEFORE the program's
// folder. A game can ship an old DLSS file it never uses (Crusader Kings III: 2.4.0.0, which refuses
// DLAA); the game's file is never replaced, ours is simply found first. Empty = none.
void SetOwnDlssFolder(const wchar_t* folder);
const wchar_t* OwnDlssFolder();
// Called once our own NGX instance is attached, with its entry points (Frame Generation uses the
// same instance). Null = none.
using OwnAttachedFn = void (*)(const Api& api);
void SetOwnAttachedListener(OwnAttachedFn fn);
// Connect an already-initialised runtime (game's NGX via the proxy, or a fake).
bool Attach(ID3D12Device* device, const Api& api);
// Releases features and parameter objects (and our NGX instance if we own
// it). The caller guarantees the GPU is idle for every queue that ran DLSS.
void Shutdown();

Capabilities GetCapabilities();
// REVIEW-G2-004: which device the backend runs on, and whether that device has
// been removed (the game will recreate it). After removal no GPU work can be
// pending, so Shutdown() is safe and the backend can start again on the new one.
bool IsBoundTo(ID3D12Device* device);
// Shuts DLSS down when it is started on `device` and nothing was ever made or recorded with it: a start that finished
// for a device the game let go of meanwhile. True when it was let go.
bool LetGoUnused(ID3D12Device* device);
bool BoundDeviceRemoved();
bool QueryOptimal(uint32_t out_w, uint32_t out_h, Quality q, OptimalSettings* out);

// Records DLSS into `list` (open, DIRECT or COMPUTE). Creates or recreates the
// feature on this list when needed. Returns false (and records nothing) on
// invalid input or while stopped after a failure (tried again: core/door.hpp); the reason is in GetStats().
bool Evaluate(ID3D12GraphicsCommandList* list, const EvalDesc& d, bool* history_reset = nullptr);
// The last Evaluate refused its frame because the feature is still being made beside the game (EvalDesc::load_beside). The
// reason in Stats says so in words for the player.
bool Loading();
// The last Evaluate was refused without a try: DLSS or FSR stopped after a failure and waits for its next one
// (core/door.hpp). What was asked for is not at fault again.
bool Resting();

// One DLSS feature at a time (coordinator 2026-11-27: a DLSS level change holds only the feature in use).
// A level change makes the next feature off the frame: PrepareFeature, called right after a frame's
// Evaluate, starts a background thread that makes the feature `d` describes (render and output size,
// quality, flags, preset, view) on its own command list and queue. NVIDIA's NGX is not thread safe, so it
// holds the backend's lock while NVIDIA makes it: an Evaluate that comes during that time waits for it.
// The view's next Evaluate whose description matches adopts the feature (its GPU work waits for the
// feature's own on the GPU, never on the CPU) and the view's old feature is retired. The caller releases
// the view that was on screen (ReleaseView) right after that Evaluate, so the old feature is never
// evaluated again after the new one exists (DLSS 310.9.16 spoils a larger feature evaluated after a
// smaller one was made; see ordered_feature_group).
enum class Prepared { None, Making, Ready, Failed };
Prepared PrepareFeature(const EvalDesc& d);
// The game's screen buffers have another size now: no feature of the size before is drawn again, so all are let go before
// the next is made (two at once need the memory of both), and at full size the one last used there is begun right away.
void ScreenSizeChanged(uint32_t w, uint32_t h);
// The state for `d` without starting anything (None: nothing is being made for it).
Prepared PreparedState(const EvalDesc& d);
// Waits a moment (core/load_wait.hpp) for the feature being made for `d`: Ready or Failed once it is made, Making when the
// moment is over (ask again next frame), None at once when nothing is being made for it. *waited_ms: how long this call waited.
Prepared WaitPrepared(const EvalDesc& d, double* waited_ms = nullptr);
// A made feature nobody adopted is retired (the request changed).
void CancelPrepared();
// Called first on each background thread of the backend (the host marks the thread's D3D12 work as its own).
void SetBackgroundThreadInit(void (*init)());
// The same for a background thread of another module that calls into NVIDIA's runtime (Frame Generation's creation).
void BackgroundThreadInit();
// Submits a background thread's own list on its own private queue without passing through the host's hook on
// ExecuteCommandLists. That hook takes the lock the game's thread holds while it waits for this very work
// (WaitPrepared, the warm-up), so a hooked submission stood still until the wait gave up: a 2 s freeze at each
// level change and 3 s at the start (DirectX 12, Dec 22). Without a host (tests) the queue is called directly.
using OwnSubmitFn = bool (*)(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists);
void SetOwnSubmit(OwnSubmitFn submit);
void SubmitOwnWork(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists);
// The last off-frame creation: how long NVIDIA took (CPU) and for which size.
struct PrepareStats {
    uint64_t made = 0, failed = 0, adopted = 0, cancelled = 0; double last_ms = 0, longest_ms = 0; uint32_t w = 0, h = 0;
    // Features no longer in use, released off the frame (their own thread): how long NVIDIA took per release,
    // and its size report after them.
    uint64_t released_off_frame = 0; double release_last_ms = 0, release_longest_ms = 0, size_query_longest_ms = 0;
    // The start-up warm-up of the levels (dlss/levels-warmed-at-start): NVIDIA's time to make each level's
    // feature and to release both, the whole warm-up, and how long first frames waited for it.
    bool warmed = false; double warm_quality_ms = 0, warm_performance_ms = 0, warm_release_ms = 0, warm_total_ms = 0, warm_waited_ms = 0;
};
PrepareStats GetPrepareStats();

// From the host's ExecuteCommandLists path, after the original call returned
// (no waits): signals completion for tracked evaluations in this submission
// and releases retired features whose last use has completed.
void OnExecuted(ID3D12CommandQueue* queue, uint32_t count, ID3D12CommandList* const* lists);

// From the host's ExecuteCommandLists path, BEFORE the original call: adds the
// GPU waits that order a view's evaluations across queues (R-303). No CPU wait, unless a queue refuses its wait.
void BeforeExecute(ID3D12CommandQueue* queue, uint32_t count, ID3D12CommandList* const* lists);

// Hardware session (G2-004): if the bound device was removed, shut DLSS down
// now and release every reference to it (true). D3D12 devices are per-adapter
// singletons: while anything holds a removed device, the game's
// D3D12CreateDevice returns that same removed device, so it could never
// recover. Called from the host's Present path (every game presents, and
// Present is where games learn of the removal) and from OnExecuted.
bool ReleaseIfDeviceRemoved();

// REVIEW-G2-004: the one DLSS start-up/recovery path for every producer (FSR,
// XeSS, ...), serialised as a single transaction. Already running on `device`
// -> true. Running on another device -> false, unless that device was removed
// (the game recreated it after a device loss), in which case the backend is
// shut down (nothing can be pending on a removed device) and started on
// `device`. Each device is tried at most once (it is kept alive while
// remembered, so a recycled pointer can never be mistaken for it).
// why (optional) gets the reason in plain language when the answer is false.
bool EnsureOn(ID3D12Device* device, const wchar_t* data_path, char* why = nullptr, size_t why_size = 0);
// EnsureOn remembers a device its start failed on and answers false for it from then on. A caller with
// its own bounded retry rule (core/door.hpp) calls this before each new try. A running DLSS is not touched.
void ForgetFailedStart();

// Test seams (never set in the product): replace our own NGX start-up and the
// device-removed check.
void SetInitOwnOverrideForTests(bool (*init)(ID3D12Device* device, const wchar_t* data_path));
// Unit tests that count creations and releases one by one: no start-up warm-up of the levels and releases done
// in place (off: the shipped behaviour, a background warm-up and releases on their own thread).
void SetInlineForTests(bool inline_work);
bool InlineForTests();
// VARIANT: dlss/levels-warmed-at-start: before the session's first DLSS feature, make the levels' features exactly
// as they will be asked for and release them again, on a background thread (the first real creation of each level
// then costs what later ones do). No feature is made on or for a frame before it is done. false: not started (no
// runtime, already warmed for these descriptions, or warming now).
bool WarmLevels(const EvalDesc& quality, const EvalDesc& performance);
void SetDeviceRemovedProbeForTests(bool (*removed)(ID3D12Device* device));

// The source of `view_id` is gone (e.g. its FSR/XeSS context was destroyed):
// its feature is retired (released once its uses complete) and the id forgotten.
void ReleaseView(uint64_t view_id);
// Test synchronization point before ReleaseView acquires the backend lock.
void SetReleaseViewHookForTests(void (*hook)());

struct Stats {
    uint64_t evaluates = 0;         // successful EvaluateFeature calls
    uint64_t features_created = 0;
    uint64_t features_released = 0; // retired handles actually released
    uint64_t features_pending = 0;  // retired, waiting for GPU completion of every use
    uint64_t features_leaked = 0;   // retired with a use that can never be proven complete; freed only at Shutdown
    uint64_t rejected = 0;          // Evaluate calls refused by validation (incl. wrong device)
    uint64_t untracked = 0;         // evaluations with no free completion record (taint their feature)
    uint64_t refused_busy = 0;      // frames refused because feature/completion capacity is full
    uint64_t order_violations = 0;  // a view's frame submitted before its previous one: next frame resets
    uint64_t queue_waits = 0;       // GPU waits added to order a view across queues
    uint32_t views_active = 0;
    uint32_t feature_render_w = 0, feature_render_h = 0, feature_out_w = 0, feature_out_h = 0;
    uint32_t feature_flags = 0;
    uint32_t feature_preset = 0; // render preset requested at creation (0 = default)
    // The last eight feature creations, for the status log (create_seq counts all of them).
    struct Create { uint64_t seq = 0, view = 0; uint32_t flags = 0, preset = 0, quality = 0, rw = 0, rh = 0, ow = 0, oh = 0; };
    Create creates[8] = {};
    uint64_t create_seq = 0;
    int32_t last_ngx_result = 0;
    char reason[128] = {};
};
Stats GetStats();

} // namespace na::dlss
