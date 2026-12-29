// Native DX11 input provider (WWII 40-50 fps plan, track B1; interface only, 2026-11-09).
//
// Purpose: a DX11 game renders through its own D3D11 driver (no D3D11On12). This provider watches
// the game's D3D11 contexts and publishes, per frame, the facts our existing DX12 backend needs:
// which texture is the scene colour and depth, where the scene ends (the insertion point, before the
// HUD), and the camera bytes and jitter that belong to that same scene. The B2 handoff copies
// the named inputs into shared D3D12 resources, evaluates with the existing dlss::EvalDesc / motion /
// effects path, and writes the result back. One program: this module is selected by the same
// activation owner as the D3D11On12 route, never installed beside it.
//
// Ownership: The team fills this (D3D11 hooks, frame model reused from the PR #90 frame_model.hpp /
// camera_pick.hpp, which already cover the ReShade depth rule, colour-drawn-with-depth, camera
// buffer ranking, the "first read after the last scene draw" point, deferred contexts and indirect
// draws). The team consumes it (B2) and owns the camera math contract (B3 review).
//
// Threading: the provider calls the consumer on the game's immediate-context thread, inside the
// game's call, with the immediate context passed in. The consumer records its D3D11 copies/signal
// on that context there (GPU order = the game's order) and must not block on the GPU.
//
// Portable header: D3D11 objects are passed as opaque pointers so CPU tests build on Linux.
#pragma once

#include <atomic>
#include <array>
#include <cstdint>
#include <optional>
#include "core/referee_coverage.hpp"

struct ID3D11Texture2D;
struct IDXGISwapChain;

namespace na::referee { struct TrialSample; struct PlacementScope; enum class RecoveryTool : uint8_t; }

namespace na::native11 {

using Id = uint64_t; // identity of a game resource (its ID3D11Resource pointer); 0 = none

struct TextureFacts {
    Id resource = 0;
    uint64_t incarnation = 0;       // this object's lifetime id: a new object at a reused address gets a new value
    void* d3d11_resource = nullptr; // ID3D11Resource*, borrowed for the duration of the callback
    uint32_t width = 0, height = 0;  // base (mip 0) extent of the texture; mip/array_slice pick the subresource
    uint32_t active_x = 0, active_y = 0; // the scene viewport's origin inside that subresource
    uint32_t active_w = 0, active_h = 0; // the scene viewport's extent inside it (dynamic resolution)
    uint32_t format = 0;             // DXGI_FORMAT as created (may be typeless)
    uint32_t view_format = 0;        // DXGI_FORMAT of the view the scene used (RTV/DSV), typed
    uint32_t samples = 1;
    uint32_t mip = 0, array_slice = 0; // the subresource the scene rendered to
};

struct CameraFacts {
    Id buffer = 0;                 // the constant buffer the scene draws read the camera from
    int vs_slot = -1;              // VS slot it was bound at (-1 when it is a pixel-shader block)
    int ps_slot = -1;              // PS slot it was bound at (-1 when it is a vertex-shader block)
    uint32_t first_constant = 0;   // offset binding (VS/PSSetConstantBuffers1), in 16-byte constants
    uint32_t num_constants = 0;    // constants readable from first_constant (0 = whole buffer, plain bind)
    uint64_t version = 0;          // content version of the bytes below (bumps on every update)
    const uint8_t* bytes = nullptr; // CPU copy of the bytes the game uploaded (Map/Unmap or UpdateSubresource
    uint32_t size = 0;              // source data), never a GPU readback; valid for the callback only
    uint32_t bytes_first_constant = 0; // position of bytes[0] within the buffer
    bool held = false;             // this frame's camera range could not be read: the previous frame's camera, at most 3 frames
    bool raster_jitter_qualified = false; // this vertex binding and layout support the jitter write
    bool viewport_jitter = false;  // the raster sample is external to the camera matrix
    float viewport_border = 0.f; // executed scene viewport includes this border on each side, in pixels (0: none)
    bool jitter_applied = false;   // the provider wrote this frame's jitter into the scene camera
    float jitter_px[2] = {0, 0};   // the jitter written, in pixels of the scene extent (DLSS convention)
    struct RelativePose {
        std::array<double, 16> projection{};
        std::array<double, 3> origin{};
    };
    std::optional<RelativePose> split_pose; // projection and origin corroborated on the same scene draws
    // The camera's view-projection when the game uploads no inverse beside it: admitted by the shared
    // start or continue rule (providers/camera/camera_admission.hpp), or re-read at the place learned
    // from one. The consumer uses it as given; it cannot repeat a proof that spans several frames.
    std::optional<std::array<double, 16>> no_inverse_pose;
    // Exact normalized pair chosen from this binding. A second scan might
    // return another camera from the same buffer.
    std::optional<std::array<double, 16>> paired_pose;
    uint64_t paired_offset = 0;
    bool withhold_pair = false;
};

// The raster sample of this frame's scene: how the scene was drawn, known whether or not any camera
// was found (2026-11-16: moved out of CameraFacts, whose copies stay filled for its readers).
struct RasterFacts {
    bool qualified = false;  // a sample asked for with SetNextJitter can reach the next frame's scene draws
    bool viewport = false;   // the sample moves the game's viewports: no camera is involved
    float border = 0.f;      // executed scene viewport includes this border on each side, in pixels (0: none)
    bool applied = false;    // this frame's scene draws carried jitter_px (false: the picture is exactly unjittered)
    float jitter_px[2] = {0, 0}; // the sample, in pixels of the scene extent (DLSS convention): everything that is in the
                                 // picture, ours and the game's own (core/temporal_aa.hpp)
    float camera_px[2] = {0, 0}; // the part of it the camera's matrix holds, taken out of the camera for the motion
    float game_px[2] = {0, 0};   // the part of it that is the game's own
    float held_px[2] = {0, 0};     // the game's own shift as its vertex shaders' positions hold it (none when it moves its viewport)
    float viewport_px[2] = {0, 0}; // what moves the picture through the viewport: ours on that route, and the game's when it does so
    bool in_positions = false;   // the positions hold a sample that cannot be taken out of them again: no draw replay
    bool shader_depth_aligned = false; // full grid shared by the depth layer and its material draws
    uint32_t still_meshes_moved = 0;   // untested meshes that took the sample at the Referee's ask
    bool mixed_translation = false;    // jitter_px is then the most frequently used scene offset
};

enum class Boundary : uint8_t {
    BeforeRead,  // before the first read of the scene colour after its last scene draw (preferred)
    BeforeList,  // before ExecuteCommandList whose first colour read is that read (deferred contexts);
                 // only when the scene's draws were all submitted before the list and the list writes
                 // nothing to the scene colour before that read. Otherwise the frame is unplaceable.
    BeforeHud,   // scene-in-back-buffer games: before the first non-scene draw into the colour
};

// Recorded at the draw only after its marked scene texels reached the presented picture.
struct ScaledReaderFacts {
    uint64_t target = 0, shader = 0; // object incarnations on this device
    uint32_t slot = 0, width = 0, height = 0;
    bool display_size = false; // a reduced-size pass can feed a later compositor
};
struct SceneFrame {
    const void* presentation_source = nullptr; // identity only, valid for this provider frame
    uint64_t frame = 0;            // provider frame counter (advances at Present)
    uint64_t stream = 0;           // input stream id: stays while colour/depth/camera objects stay; new on any change
    TextureFacts color, depth;
    // Which end of the depth is near: the camera's own answer when a camera is known (as before);
    // with no camera, proven from the depth's own scene writes (depth_direction.hpp). A frame with
    // neither is not handed over.
    bool reversed_depth = false;
    // No camera is needed for a frame to be handed over (SetCameraUse). false: none was looked for,
    // or none was found, and `camera` is empty; everything else in the frame is still this scene's.
    bool camera_known = false;
    CameraFacts camera;
    RasterFacts raster;            // independent of `camera`
    // The scene's own identity: stays while the colour and depth objects stay. A camera buffer that
    // changes, appears or goes does not move it (it moves `stream`, which the camera's consumer reads).
    uint64_t scene_stream = 0;
    uint64_t screen_proof = 0;     // current verified reader, or zero for ordinary placement
    ScaledReaderFacts scaled_reader{};
    // Physical world inputs and a separate, native-size destination. The original picture already
    // contains the spatial fallback if the evaluator declines this frame.
    TextureFacts native_output{};
    uint32_t world_level = 0, world_draws = 0;
    uint64_t trial_ticket = 0;     // valid only in a measured, post-warmup trial window
    referee::RecoveryTool recovery_tool{};
    uint64_t recovery_configuration = 0;
    uint32_t recovery_region = 0;
    float recovery_floor = 0;
    bool scene_changed = false;    // scene_stream differs from the previous fired frame
    Boundary boundary = Boundary::BeforeRead;
    uint32_t scene_draws = 0;      // scene draws this frame before the boundary
    bool selection_changed = false; // stream differs from the previous fired frame (reset history)
    // DLAA working with the game's own TAA (core/temporal_aa.hpp Way). `taa_way` 0: the game has none. 1 (Under): this
    // frame is handed over as always, before the game's temporal pass; `raster` holds the game's own sample too. 2
    // (Cover) and 3 (StandIn): this frame is handed over at that pass, DLAA's picture goes into the pass's
    // output instead of back into the scene colour, and the provider leaves the pass out (3) or has just let it run (2).
    // A refusal must leave `taa_output` untouched: the game's own result then stands. Its active rectangle is the part
    // the pass writes; larger than the colour's, the pass also scales the picture up and DLSS does so in its place.
    // `color` is then the picture that pass blends: the scene colour, or one made from it.
    uint32_t taa_way = 0;
    TextureFacts taa_output{};
    // Set while the game's temporal pass is listened to (core/taa_sharpness.hpp): the finished picture is shown to this instead
    // of being copied into `taa_output`, on the same context and in the copy's place.
    void (*taa_look)(void* context, void* picture) = nullptr; // ID3D11DeviceContext*, ID3D11Resource*
    // The game's own motion picture: two channels, the scene's size, read by the game's temporal pass (resource 0: none
    // seen). What its values mean, and whether they are motion at all, is proven on the pictures (j2/game_motion.hpp).
    TextureFacts game_motion{};
    uint32_t game_motion_seat = 0; // which of the pictures that may be motion at that pass (GameMotionTurn)
    // The game emptied the scene's depth after drawing the world and drew what is held in front into it: the pass that
    // puts the world's depth back into the consumer's copy (na::world_depth::Pass11*, world_depth_pass.hpp); null: none.
    void* world_depth = nullptr;
};

// The game's temporal pass may read two pictures of a motion format (its motion, and noise or an older one). One at a
// time is proven; when the one at hand never predicts the picture, the consumer asks for the next.
inline std::atomic<uint32_t> g_game_motion_turn{0};
inline void GameMotionTurn() { g_game_motion_turn.fetch_add(1, std::memory_order_relaxed); }

// The consumer (B2). It copies what it keeps (COM refs, camera bytes) during the callback. Return false if this frame was not evaluated (the provider counts the reason).
// `context` is the game's ID3D11DeviceContext* (immediate). The consumer may record D3D11 work on it.
using SceneCallback = bool (*)(void* user, void* context, const SceneFrame& frame);

struct ProviderStats {
    uint64_t frames = 0, fired = 0, missed = 0, unplaceable = 0, contradictions = 0, selection_changes = 0;
    uint64_t twin_across_ranges = 0; // frames whose camera was the positioned copy found in another range
    uint64_t camera_found = 0, camera_missing = 0, jitter_written = 0;
    // The delivered camera's path, frame to frame: `steps` moved, `reversals` moved back against the
    // previous step (a camera that hops between two sources), `jumps` moved more than 50 units.
    uint64_t camera_steps = 0, camera_reversals = 0, camera_jumps = 0;
    uint64_t camera_held = 0; // frames delivered with the previous frame's camera (at most three in a row)
    uint64_t pose_native = 0, pose_legacy = 0, pose_generic = 0, pose_split = 0;
    // Cameras without an inverse beside them, by the shared rule that admitted them, and re-reads of
    // the place learned from one.
    uint64_t pose_started = 0, pose_continued = 0, pose_no_inverse = 0;
    // Missed frames, by what the no-inverse rules saw (camera_admission.hpp NotAdmitted).
    uint64_t start_no_candidate = 0, start_waiting = 0, start_inverse_game = 0, start_position_game = 0;
    uint64_t pair_visits = 0;  // pictures the camera stayed at its own place though a pair showed it elsewhere (camera_pick.hpp PairVisitor)
    uint64_t start_zoomed = 0; // cameras these rules kept through a change of lens (camera/zoom-keeps-its-shape)
    uint64_t pose_no_packet = 0, pose_extent = 0, pose_repeat = 0, pose_origin = 0, pose_shape = 0;
    // The relative camera's layout learned from this game's draws, and attempts that found a projection
    // but no world range witnessing a position (providers/camera/relative_camera.hpp RelativeLearner).
    uint64_t relative_learned = 0, relative_learn_failed = 0, relative_ambiguous = 0;
    // Frames on which the relative-camera vote gave no camera, by reason (relative_camera.hpp RelativeVerdict).
    uint64_t split_no_votes = 0, split_no_projection = 0, split_few_draws = 0, split_no_majority = 0, split_small_share = 0;
    // Frames handed over with no camera: because none is looked for (SetCameraUse Off), or because
    // none was found and one is not required (Optional).
    uint64_t camera_off = 0, camera_absent = 0;
    // Depth direction with no camera (depth_direction.hpp): frames not handed over because it is not
    // proven yet, and frames on which a proven direction and the camera's own answer disagreed.
    uint64_t depth_unproven = 0, depth_camera_disagrees = 0;
    uint64_t screen_confirmed = 0, screen_refuted = 0, screen_pairs = 0, screen_delivered = 0;
    uint64_t scaled_compositor_confirmed = 0, scaled_compositor_refuted = 0, scaled_compositor_draws = 0;
    const char* last_miss = "";
};

// Installs the D3D11 hooks on `device` (ID3D11Device*) and its immediate context. Idempotent.
using TrialReader = bool (*)(uint64_t ticket, referee::TrialSample& sample);
bool Install(void* device, SceneCallback cb, void* user, bool host_owns_present = false,
             TrialReader trial_reader = nullptr);
// VARIANT: referee/parity-role-swap
// The host's Referee says whether it has
// recognized the parity signature (admission for referee/proved-roles-kept).
using ParitySignal = bool (*)(const void* swapchain, const referee::PlacementScope& scope);
void SetParitySignal(ParitySignal seen);
// The hosted path receives DXGI events through the overlay's existing hooks.
void SetScreenCheck(bool on, uint32_t scale_level = 0);
// VARIANT: world/visibility-checks-go-small (default on). The game's occlusion queries no longer hold the
// world's draws at full size: draws inside them go small and a pixel count is given back to the game in
// full-size pixels. Off: every raster-counting query holds the world (world/after-visibility-queries).
void SetVisibilityChecksSmall(bool on);
bool PrepareWorldRaster(void* context, const SceneFrame& frame, uint32_t level, uint32_t width, uint32_t height);
// ---- The world drawn small: where it stands, and WHY it is not small when it is not ----------------
// Why a world draw (or the whole world) kept its full size. One reason is named in the log, in RESULTS and
// on the menu whenever the smaller picture is not being delivered.
enum class WorldHold : uint8_t {
    None,
    Preparing,      // the smaller pictures are being made, or the draws are still being counted
    HelperProgram,  // DLSS runs in the separate helper program for this game
    NoRenderSize,   // DLSS gave no render size for this level
    Reader,         // the draw that puts the 3D picture on screen is not proven yet
    OnScreen,       // the 3D picture is drawn straight onto the screen
    OtherSize,      // the 3D picture is not the size of the screen
    PictureKind,    // multisampled, an array, a mip, part of a larger picture, or a depth format without a copy
    NoWorldDraws,   // no draw into the 3D picture was seen on the game's main thread
    RecordedLists,  // the world is drawn through recorded command lists
    SeveralTargets, // an incompatible or unprepared render-target or depth attachment
    Viewports,      // several viewports at once
    Uavs,           // world draws write through unordered-access views
    Predicated,     // world draws are predicated
    FullSizeInput,  // a world draw reads a full-size picture that cannot be made small
    Interleaved,    // too many draws that must stay full size sit between the world's draws
    PictureCheck,   // the Referee saw a wrong picture with every way of drawing it small
    Uncompared,     // motion prevented a trustworthy comparison
    Evaluator,      // DLSS refused the smaller picture three times
    Shelved,        // the world drawn small is switched off (settings world_small_offered)
    kCount
};
const char* WorldHoldText(WorldHold why);
struct WorldRouteStatus {
    enum class State : uint8_t { Off, Preparing, Checking, Small, Held } state = State::Off;
    WorldHold why = WorldHold::None;
    uint32_t level = 0;                   // the level the world is being drawn small for
    uint64_t small_frames = 0, reference_frames = 0, held_frames = 0;
    uint32_t small_draws = 0, held_draws = 0, breaks = 0; // the last frame
    uint32_t looks = 0;                   // Referee looks finished
    const char* inputs = "";              // how draws that read a full-size picture are served
    uint64_t corner_fills = 0;
};
WorldRouteStatus WorldRoute();
// Our own sample for the frame counted `frame` (SceneFrame::frame), beside the game's own: all of it without a TAA of the
// game (core/temporal_aa.hpp OwnSampleOf). `qx`, `qy`: that frame's place in DLSS's own pattern, in shares of a block;
// `centre_*`: what the draws carry besides (fold::KeptPixelCentring). `block_border`: fold::RasterBorder.
struct TaaSample {
    float x = 0.f, y = 0.f; // pixels, with the centring
    float border = 0.f;     // how far the scene's viewport is widened for it on each side
    bool stay_wide = false; // also where the sample lies on the pixel's middle: the scene may not change its size from frame to frame
};
TaaSample TaaOwnSample(uint64_t frame, double qx, double qy, uint32_t block_x, uint32_t block_y, float centre_x, float centre_y,
                       bool small_window, bool small_world, float block_border);
// The caller's own reason for not asking (PrepareWorldRaster was not called this frame).
void NoteWorldHold(WorldHold why);
void RejectScreenProof(uint64_t proof);
// The native provider closes the frame on the same hook that samples it.
struct PresentReceipt {
    uint64_t ordinal = 0;
    bool scene = false;
    bool submitted = false;
    bool evaluation_paused = false;
    bool jittered = false, stale_recording = false;
    bool EligibleForDlaa() const { return submitted || (scene && !evaluation_paused); }
};
void SetComparisonRecording(bool enabled);
bool ObservePresent(void* swapchain, PresentReceipt* receipt = nullptr, uint64_t generation = 0);
void ObservePresentResult(void* swapchain, uint64_t ordinal, bool accepted);
// Processor stopwatch for a DX11 game presented through our D3D12 proxy chain: the overlay calls these around the
// real present call, so native11_cpu_frame_split sees the game's frames on that route too. Log only.
// [diagnostics] dx11_proxy_present_clock (on).
void PresentClockBegin();
void PresentClockEnd();
void SetProxyPresentClock(bool enabled);
void BeforeResize(void* swapchain);
void AfterResize(void* swapchain, long result);
class OwnWorkScope {
public:
    OwnWorkScope();
    ~OwnWorkScope();
    OwnWorkScope(const OwnWorkScope&) = delete;
    OwnWorkScope& operator=(const OwnWorkScope&) = delete;
private:
    bool was_;
};
// The device that presents is not to be watched: why, for the status and the log. Nothing is hooked for it.
void StandBack(const char* why);
bool StoodBack(); // until a device is watched again
bool IsGameWork(void* context);
bool IsOwnWork();
void Uninstall();
// Jitter for the NEXT frame's scene camera, in pixels (the backend's sequence). Covers that one frame
// only: a frame with no request (missed or failed evaluation) renders with the game's own camera. The provider writes
// it into the camera bytes the game uploads (the same write the DX12 route makes) and reports it back
// in CameraFacts so colour, depth, camera and jitter always belong to one scene.
// border: how far a scene viewport covering its whole target is widened on each side while it carries the
// sample, the largest offset the sample can have (core/fold_shading.hpp RasterBorder; half a pixel for DLAA).
void SetNextJitter(float x_px, float y_px, float border_px = .5f, bool stay_wide = false);
// VARIANT: scene/deliverable-picture-first. The consumer has no path for this colour picture as it is stored (its
// format): the scene choice passes it over while another picture is drawn with the same depth. Identities as handed over.
void PictureRefusedAsStored(Id color, Id depth);
// Variant jitter/screen-pass-on-the-game-grid: a depth-tested pass of two triangles or fewer keeps the game's own
// viewport (on by default); how many were left so.
void SetScreenPassStill(bool on);
uint64_t ScreenPassesLeftStill();
// VARIANT: referee/sample-locked-dropout
// The Referee's ask (referee::gpu::SceneStillMeshes): while true, a scene mesh drawn with the depth
// test off and the scene depth bound takes the frame's full sample too (core/temporal_jitter.hpp,
// StillMeshTakesJitter). The DX11 side of na::observe::SetStillMeshJitter.
void SetStillMeshJitter(bool asked);
// VARIANT: jitter/scene-overlays (core/temporal_jitter.hpp SceneOverlayTakesJitter): on by default; off chooses
// jitter/depth-tested-only (logged with `why`). The last frame's scene meshes that kept the game's grid.
void SetSceneOverlayJitter(bool on, const char* why);
bool SceneOverlayJitter();
void ForceSceneOverlayJitterForTests(int forced); // -1: the Referee decides; 0: the earlier rule; 1: overlays
uint32_t UnjitteredSceneMeshes();
// VARIANT: referee/coverage-trial (core/referee_coverage.hpp): this frame's untested scene-colour draws left off
// the jitter by the Referee's class; the classes the Referee moves onto the sample, the one on trial, and its last
// decision (the draw signatures of a trial that did harm stay on the game's grid from then on).
void LeftByClass(uint64_t (&out)[na::referee::kLeftClasses]);
void SetCoverage(uint32_t mask, int trial, uint64_t decisions, int last_class, bool last_kept, bool last_harm);
// The Referee's coverage trial found edges that ignore the jitter and no class of draws to try (`count` rises
// each time): one frame's passes, and who painted the far and near pixels, are written to the log
// (core/referee_painter.hpp). A few times a run at most.
void AskWhoPainted(uint64_t count);
struct CoverageStats { uint32_t mask = 0; int trial = -1; uint64_t moved_draws = 0, left_by_signature = 0; size_t still_signatures = 0;
                       uint64_t left_total[na::referee::kLeftClasses] = {}; };
CoverageStats GetCoverageStats();
uint32_t OverlayMeshesMoved(); // this frame's overlay meshes that took the sample
// Coarse shading on the scene's draws (the fold, core/fold_shading.hpp; native11/coarse11.hpp): from the
// next frame, the draws that take the scene's sample (or, with no sample, the depth-tested draws into
// the scene depth until the scene is handed over) are shaded once per block. 0 = one shading per pixel,
// 4 = 2x1 blocks, 5 = 2x2 blocks. Every other draw, and every command list the immediate context runs,
// is switched back to one shading per pixel first.
void SetSceneCoarseShading(uint32_t rate);
// Whether the game's device can shade in blocks; `why` in plain words when it cannot.
bool CoarseShadingAvailable(const char** why = nullptr);
struct CoarseShadingStats {
    uint32_t rate = 0; uint64_t draws = 0, sets = 0, restores = 0, failures = 0, before_lists = 0, frames = 0;
    // Pixel shaders made to shade a block on the surface (core/dxbc_centroid.hpp): rewritten, nothing to
    // rewrite, and rewritten but refused by the driver (the game's own program was used).
    uint64_t on_surface = 0, on_surface_same = 0, on_surface_refused = 0;
};
CoarseShadingStats GetCoarseShadingStats();
// How SetNextJitter's sample reaches the picture.
//  Matrix (default):  written into the scene camera's ViewProjection at the game's upload. Needs a
//                     camera layout the adapter has qualified for the raster transform.
//  Viewport:          the game's viewports are moved by the sample on every depth-tested draw into
//                     the scene depth (the DX12 host's viewport jitter). Needs no camera layout;
//                     CameraFacts::jitter_applied then means this frame's scene draws carried it.
enum class JitterRoute { Matrix, Viewport };
void SetJitterRoute(JitterRoute route);
void SetDepthReads(bool enabled);
// native11/quick-draw-records ([diagnostics] dx11_quick_draw_records, on): a scene draw whose slots hold what the draw
// before it had updates the same records without searching for them. The records are identical either way.
void SetQuickDrawRecords(bool enabled);
// Per-draw and per-upload work that changes no decision is skipped ([diagnostics] dx11_lean_records, on).
// Proof: native11_lean_records{on empty_tables_skipped driver_size_asks_skipped} in native11_draw_records.
void SetLeanRecords(bool enabled);
// A scene draw's viewport is filed inside its event's lock, and the sampler policy is asked again after the event only when
// it handed the picture over ([diagnostics] dx11_lean_draw_events, on). Proof: native11_lean_draw_events in native11_draw_records.
void SetLeanDrawEvents(bool enabled);
// A draw with the same facts as the draw before it is counted, and the run is filed at once before anything reads the
// frame's record ([diagnostics] dx11_draw_runs, on). Proof: native11_draw_runs in the event log.
void SetDrawRuns(bool enabled);
// Once the camera has come from its learned place for 8 frames in a row, only that buffer's uploads are kept, except on
// the search's wider-look frames ([diagnostics] dx11_camera_narrow, on). Proof: native11_camera_narrow in the event log.
void SetCameraNarrow(bool enabled);
// Draw replay asks for rarely changing state only after the game set it ([diagnostics] dx11_replay_note, on).
void SetReplayNote(bool enabled);
// The same for a camera kept relative to itself (no position in its matrix), keeping the buffers the relative layout's
// votes read ([diagnostics] dx11_camera_narrow_relative, on; needs dx11_camera_narrow). Proof: by_form{relative=} in
// the native11_camera_narrow line.
void SetCameraNarrowRelative(bool enabled);
// The per-draw derivation of the camera's position from each object's world block (the relative layout's votes) stands
// down after 120 scene frames that gave no camera while another route gives a positioned one, and votes again one frame
// in 120, after a scene change, and when that camera is lost ([diagnostics] dx11_camera_derive_standdown, on).
// Proof: native11_camera_derive in the event log.
void SetCameraDeriveStandDown(bool enabled);
// [diagnostics] dx11_gpu_frame_split (on): times one whole frame in about 30 s, by kind of work (gpu_frame_split.hpp).
void SetGpuFrameSplit(bool enabled);
// Whether a frame needs a camera to be handed over.
//  Required (default here): as before 2026-11-16, a frame with no camera is a miss. Kept as the
//             provider's default so its own tests and any consumer that cannot work without a
//             camera see no change; the live host asks for one of the other two.
//  Optional:  the camera is looked for exactly as before and handed over when found; a frame
//             without one is handed over all the same (SceneFrame::camera_known = false).
//  Off:       nothing camera-related runs: no constant buffer bytes are kept or read, no search,
//             no matrix write. Every frame is handed over without a camera.
// Live: takes effect on the next frame, either way round.
enum class CameraUse : uint8_t { Required = 0, Optional = 1, Off = 2 };
void SetCameraUse(CameraUse use, bool rank_scene = true);
void SetEvaluationPaused(bool paused);
// Whether the hooks may stop watching while evaluation is paused: the player switched the program off (a comparison's
// pause is short and must go on where it was). The last step, some presents later, is taken only when nothing of ours is
// left in the game's calls ([diagnostics] dx11_rest_while_off, on). Proof: native11_rest in the event log.
void AllowRest(bool allowed);
void SetRestWhileOff(bool enabled);
// Called on the presenting thread at the start of every present the provider sees, outside its lock and before
// the next frame's jitter sample is read: a consumer that asks for the sample after the hand-over asks here.
void SetPresentStart(void (*fn)());
// Called at the start of every resize the provider sees (BeforeResize and its own ResizeBuffers hook), outside its
// lock and before anything size-dependent is released: a consumer still using the frame's work finishes it here.
void SetResizeStart(void (*fn)());
// The size of the back buffer the game draws into for a chain NeuralAlias serves (on12's native proxy: the smaller
// window gives the game a smaller one than the real chain). False for any other chain; its own description is used.
void SetGameScreenSource(bool (*fn)(IDXGISwapChain*, unsigned*, unsigned*));
// A frame handed over as delivered whose work was refused later (on the consumer's own thread), told before the
// frame's present: the frame counts as not delivered, as if the hand-over had answered false (the screen reader's
// delivery count, already taken, is left).
void NoteLateRefusal(uint64_t frame);
ProviderStats Stats();
int FormatStatus(char* out, unsigned long n); // one status line: "native11 frames= fired= ..."

} // namespace na::native11
