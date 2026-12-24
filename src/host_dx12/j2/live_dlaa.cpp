#include "host_dx12/diag/coverage_motion.hpp"
#include "host_dx12/game_msaa.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/referee_ledger.hpp"
#include "host_dx12/background/work.hpp"
#include "host_dx12/diag/vram_ledger.hpp"
#include "host_dx12/diag/memory_watch.hpp"
#include "host_dx12/diag/referee_recovery.hpp"
#include "host_dx12/diag/camera_trust.hpp"
#include "host_dx12/diag/flow_pairs.hpp"
#include "host_dx12/diag/flow_ladder.hpp"
#include "host_dx12/diag/replay_auto.hpp"
#include "host_dx12/gpu/mem_alloc.hpp"
#include "host_dx12/gpu/services.hpp"
#include "host_dx12/diag/gpu_breadcrumbs.hpp"
#include "host_dx12/diag/level_change.hpp"
#include "core/frame_history.hpp"
#include "host_dx12/capture/scene_blend.hpp"
#include "host_dx12/j2/live_dlaa.hpp"
#include "host_dx12/j2/fold_shader.hpp"
#include "host_dx12/native11/input_provider.hpp"
#include "host_dx12/j2/camera_interloper.hpp"
#include "host_dx12/j2/game_motion.hpp"
#include "host_dx12/j2/sharpen_pipeline.hpp"
#include "host_dx12/j2/see_through.hpp"
#include "host_dx12/j2/late_input.hpp"
#include "host_dx12/j2/replay_motion.hpp"
#include "host_dx12/j2/depth_reads.hpp"
#include <unordered_map>
#include <map>
#include <utility>
#include "host_dx12/capture/capture_session.hpp"
#include "host_dx12/j2/msaa_resolve.hpp"
#include "host_dx12/j2/nis_scaler.hpp"
#include "host_dx12/j2/native_hud.hpp"
#include "host_dx12/j2/hud_unblend.hpp"
#include "host_dx12/j2/hud_picture.hpp"
#include "core/jitter_domain.hpp"
#include "core/referee_jitter.hpp"
#include "host_dx12/j2/route_selector.hpp"
#include "host_dx12/j2/consumer_profile.hpp"
#include "host_dx12/j2/post_entry.hpp"
#include "host_dx12/j2/jitter_writes.hpp"
#include "host_dx12/j2/j2_flow.hpp"
#include "host_dx12/j2/compute_flow.hpp"
#include "host_dx12/ngx_observe/gpu_timing.hpp"
#include "host_dx12/fg/frame_gen.hpp"
#include "host_dx12/fg/hud_paste.hpp"
#include "host_dx12/fg/small_hud.hpp"
#include "host_dx12/color/color_space.hpp"
#include "host_dx12/overlay/presenter.hpp"
#include "host_dx12/nr/nr_pass.hpp"
#include "core/live_frame_gen.hpp"
#include "core/retry_ladder.hpp"
#include "core/first_setup.hpp"
#include "host_dx12/nr/fg_states.hpp"
#include "host_dx12/native11/depth_direction.hpp"
#include "host_dx12/capture/j2_capture.hpp"
#include "host_dx12/capture/referee_gpu.hpp"
#include "host_dx12/capture/referee_route_a.hpp"
#include "core/referee_belief.hpp"
#include "host_dx12/capture/screen_marker.hpp"
#include "host_dx12/ngx_observe/ngx_observe.hpp"
#include "host_dx12/upscalers/ffx_intercept.hpp"
#include "host_dx12/upscalers/xess_intercept.hpp"

#include "core/motion_arbiter_gpu.hpp"
#include "core/temporal_jitter.hpp"
#include "core/fold_shading.hpp"
#include "host_dx12/fold/fold_pass.hpp"
#include "core/projection_window.hpp"
#include "host_dx12/depth_format.hpp"
#include "host_dx12/dlss/dlss_backend.hpp"
#include "host_dx12/fsr316/projection.hpp"
#include "host_dx12/nr/native_fg.hpp"
#include "host_dx12/observe/producers.hpp"
#include "host_dx12/observe/texture_operation.hpp"
#include "host_dx12/native11/viewport_jitter.hpp"
#include "host_dx12/observe/operation_snapshot.hpp"
#include "host_dx12/settings.hpp"
#include "host_dx12/scale/auto_scene.hpp"
#include "host_dx12/overlay/presenter.hpp"
#include "host_dx12/on12/d3d11_on12.hpp"
#include "host_dx12/native11/hud_free.hpp"
#include "host_dx12/scale/settings_read_hook.hpp"
#include "providers/camera/camera_admission.hpp"
#include "providers/camera/scene_selection.hpp"
#include "providers/camera/camera_tracker.hpp"
#include "host_dx12/adapters/wwii/scene_camera.hpp"
#include "host_dx12/overlay/screen_notice.hpp"
#include "host_dx12/native_present/small_window.hpp"

#include <windows.h>
#include <wrl/client.h>
#include <d3dcompiler.h>
#include "core/shader_cache.hpp"
#include "core/temporal_aa.hpp"
#include "core/temporal_aa_blocks.hpp"
#include "core/temporal_aa_pictures.hpp"
#include "core/temporal_aa_referee.hpp"

#include <algorithm>
#include <cstdarg>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <atomic>
#include <set>
#include <cstdio>
#include <cstring>
#include <map>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>
#include <string>
#include <thread>

using Microsoft::WRL::ComPtr;

namespace na::j2 {
// A camera whose inverse the game never uploads: the tracker derives it. Stored in
// g.camera_inv_delta so every "inverse at its learned position" read is out of bounds and
// the derived path is taken; check_learned accepts the ViewProjection alone in that state.
constexpr int64_t kDerivedInverse = INT64_MIN;
namespace {

constexpr uint32_t kRing = 6;            // frames in flight before a slot is reused (never waited on)
// The team audit item 3: the game's original depth (SE5: format 19 read through view 21) and
// its R32_FLOAT snapshot are the same single-sample 32-bit plane-0 representation after the
// existing conversion. Switching between them must not rebuild the temporal working textures
// (and reset history); only genuinely different depth formats key the working set.
inline DXGI_FORMAT depth_working_key(DXGI_FORMAT f, uint32_t samples) {
    if (na::depth::IsDepth24(f)) return DXGI_FORMAT_R24G8_TYPELESS;
    return samples == 1 && na::depth::PlaneZeroCopiesToR32F(f) ? DXGI_FORMAT_R32_FLOAT : f;
}
// Quality stability gate: consecutive deliverable frames required before DLSS is written.
// 0: DLSS is written whenever the route can; the gate then
// only counts misses (gate{drops}) so a drop-out is visible in the log.
uint32_t g_quality_warmup = 0;
constexpr uint32_t kBlockBytes = 512;    // root CBVs have no size: read this much (the producer's own bound)
constexpr size_t kMaxBlocks = 256;       // unique constant blocks examined per frame (until the camera slot is learned)
constexpr uint32_t kMaxBlockRead = 1024; // bytes read from one constant buffer
constexpr uint64_t kViewId = 0x4A32;     // DLSS view for this source ("J2")

LateInputCopy g_late_input_copy;

struct Slot {
    LateInputCopy::Buffer late_input_buffer;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    UINT64 fence_value = 0;
    na::nr::native::RecordingLease native_scale_use;
    std::array<ComPtr<ID3D12Resource>, 4> native_scale_resources;
    std::shared_ptr<const PhysicalInput> physical; // Layer2 payload used by this slot's list: kept
                                                   // until the slot is reused (its fence completed)
};

struct PendingHistory {
    bool folded = false;
    na::nr::native::RecordingLease native_source;
    uint64_t native_source_serial=0;
    bool native_delivery=false;
    na::camera::CameraTracker tracker;
    // The interloper rule after this frame's camera, committed with the tracker: an attempt that
    // never submits (failed DLSS, failed recording) must not teach it a jump or a return.
    na::j2::InterloperFilter interlopers;
    bool has_interlopers = false;
    bool cut = false;
    bool verify_camera_cut = false;
    uint32_t capture = 0; // J2 evidence capture token for this evaluation (0 = none)
    referee::StageRecovery::Scene recovery_scene{};
    uint8_t recovery_tools = 0, recovery_applied = 0;
    uint64_t referee_boundary = 0; // verified at the current recording, zero when unavailable
    bool screen_region = false; // only the proven reader may reconstruct this native scene
    na::j2::compute_flow::Ticket compute_flow;
    na::j2::compute_flow::Ticket compute_flow_prime; // a folded level's first picture, recorded beside the whole-picture pair (folded flow)
    uint32_t depth_source=0, camera_source=0;
    uint64_t camera_age=0;
    bool sets_j2_output = false, output_from_sharp = false, output_kept = true;
    bool keep_reset = false; // a repeated frame: DLSS did not run, a pending history reset still applies
    neural_alias::JitterMode jitter_history{};
    uint64_t selection_version = 0; // live scene selection this evaluation used (same epoch = same version)
    std::array<uint64_t, 4> scene_inputs{}; // color, depth and their subresources
    bool referee_handoff = false; // this recording used a validated separate-list reader
    uint64_t referee_logical_color = 0; // physical lighting input differs from the selected scene id
    std::shared_ptr<na::observe::NativeOperation> referee_lighting_reader;
    // Camera-free DLAA: this frame's motion was measured on the pictures (no camera gave it), and
    // whether the frame carried a DLSS reset (the reset a measured scene cut waits for).
    bool measured = false, reset = false;
    na::observe::ResolvedRaster resolved_raster{};
    bool no_camera = false; // the tracker was not given a camera on this frame
    float viewport_border = 0.f;
    uint64_t frame = 0;
    // Depth direction evidence this hand-over closes when it is submitted (see State::depth_batch):
    // between lists, the lists [0, depth_lists) of Execute number depth_submission come before it;
    // inline, depth_prefix is what its own recording had drawn up to it. Nothing of this counts
    // until the submission happens.
    bool depth_cut = false, depth_inline = false;
    UINT depth_lists = 0;
    uint64_t depth_submission = 0, depth_id = 0;
    na::native11::DepthEvidence depth_prefix{};
};

// CPU metadata of this frame's last submitted scene. No pooled command-list
// pointer survives Execute: games reset those lists before the consumer arrives.
struct SceneInput {
    std::shared_ptr<LateInputBinding> late_input;
    uint64_t frame = 0, color = 0, depth = 0, producer = 0;
    uint32_t color_sub = 0, depth_sub = 0;
    uint32_t color_state=0,depth_state=0;
    bool native_states=false; // exact current-frame producer end states, not historical guesses
    bool require_current_states=false;
    na::observe::SceneViewportSample native_viewport;
    ComPtr<ID3D12Resource> native_depth_snapshot;
    std::shared_ptr<uint64_t> native_depth_reader_fence;
    na::camera::Matrix vp{};
    bool reversed = false;
    na::j2::InterloperFilter interlopers; // the rule after judging vp (when judged)
    bool judged = false;
    double jitter[2] = {};
    bool injected = false; // the scene's camera block held J1's (windowed) camera
    // I1.4: the Present-time source. vp/jitter are only a camera when
    // has_camera (J1's applied sample for that frame); otherwise record() predicts one from the
    // recent reads. at_present: states are what all submitted work left on J2's queue.
    bool has_camera = true;
    bool at_present = false;
    // Native producer identity survives a preceding picture's Present and a
    // command-list Reset after submission. A discarded/unsubmitted recording
    // cannot become a usable producer. Frame remains diagnostic for this path.
    uint64_t native_serial=0,native_recording=0,native_list=0;
    na::nr::native::RecordingLease native_origin;
    // Between fallback: a not-yet-accepted entry already read this finished image in an
    // earlier submission, so a DLSS placed now lands after the picture moved on.
    bool read_before = false;
};

struct DeferredNativeScale {
    SceneInput source;
    ComPtr<ID3D12Resource> input, depth, output;
    uint64_t list = 0, recording = 0, frame = 0;
    uint64_t input_id = 0, output_id = 0, pso = 0;
    // Late-bound step: the dispatch's table snapshot, resolved at submission (the game
    // writes those descriptors after recording). input/output are filled then.
    std::shared_ptr<na::observe::NativeOperation> op;
    bool late = false;
    bool aux_counted = false; // the auxiliary input was already counted at record time
};

struct State {
    std::mutex m;
    referee::StageRecovery recovery{true};
    referee::PlacementTrial placement_trial;
    uint64_t placement_submitted = 0;
    uint64_t placement_unproved = 0;
    uint64_t placement_lighting = 0; // shader of the proved rotating reader, zero for a separate-list handoff
    const void* recovery_swapchain = nullptr;
    std::atomic<bool> enabled{false};
    std::atomic<bool> configured{false};
    std::atomic<bool> paused{false}; // the user's on/off switch in the overlay
    bool resume_reset = false;       // history is stale after a pause
    uint32_t since_restart = 0;      // frames since DLSS's history last restarted (jitter/ramp-after-restart)
    neural_alias::JitterMode jitter_history{}, small_jitter_history{};
    bool inl_redirected = false;     // the pending inline DLSS also rebound the game's pass (counted when submitted)
    bool latched = false;            // stopped for this session after a failure (reason kept)
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    UINT64 fence_next = 1;
    Slot slots[kRing];
    uint32_t slot = 0;
    // Our textures (render size == output size: DLAA).
    ComPtr<ID3D12Resource> depth32, motion, provenance, output;
    ComPtr<ID3D12Resource> color_in; // plain copy of the scene colour's first slice / mip (DLSS input)
    ComPtr<ID3D12Resource> sharp;    // NeuralAlias Sharpening output (when sharpening is on)
    bool output_from_sharp = false; // texture last committed as the final J2 picture
    bool output_kept = true;        // false: that picture is not kept past its frame (nothing to repeat)
    ComPtr<ID3D12Resource> jshift;   // jitter-shifted colour for DLAA (UNORDERED_ACCESS between uses)
    MsaaResolve msaa;
    UINT samples = 1, depth_samples = 1, sample_quality = 0, depth_quality = 0;
    DXGI_FORMAT depth_format = DXGI_FORMAT_UNKNOWN;
    uint32_t w = 0, h = 0;          // scene colour/depth allocation (J2's input copies)
    uint32_t rw = 0, rh = 0;        // P4-4: active render extent (camera, jitter, motion); == w,h for DLAA
    uint32_t ow = 0, oh = 0;        // P4-4: output size (output/sharp textures); == w,h for DLAA
    DXGI_FORMAT color_format = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT out_format = DXGI_FORMAT_UNKNOWN; // DLSS's picture: the scene's format, or the one the game's temporal pass writes
    na::motion::gpu::Arbiter arbiter;
    bool arbiter_ok = false;
    // The game's own motion texture, when one is proven against the picture (game_motion_decide.hpp).
    na::j2::game_motion::Feed game_motion;
    bool game_motion_ok = false;
    na::j2::replay_motion::Pass replay;
    bool replay_ok = false;
    bool passes_made = false; // the three above were made (or refused) for this device: see dlss_on
    uint64_t replay_fed_frame = 0;
    bool game_motion_logged = false;
    int game_motion_used = -2;
    na::camera::CameraTracker tracker;
    // A second camera that flips into the main camera's slot for 1-3 frames (SE5 menu, p25748).
    na::j2::InterloperFilter interlopers;
    // SE5 flashing: ~10 % of frames had no readable camera, so they kept
    // the game's raw (aliased, mip-biased, unsharpened) colour between DLAA'd neighbours:
    // a flash on detailed texture. The last two unjittered cameras let such a frame run
    // DLAA on a predicted camera instead (see record(): 4 frames moving, 120 still).
    na::camera::Matrix cam_u0{}, cam_u1{}; // unjittered VPs of the last two read frames (u1 newest)
    uint64_t cam_f0 = 0, cam_f1 = 0;       // their frames (0 = none)
    bool cam_rev = false;
    std::atomic<bool> wwii_scene_camera{false};
    na::wwii::SceneCameraReceipt wwii_submitted_camera;
    uint64_t frame = 1;             // game Present interval, not Execute attempt
    uint64_t submitted_frame = 0;   // last interval that actually submitted DLAA
    // Camera-free DLAA (VARIANTS camera/optional, motion/measured-total, depth/direction-from-depth-writes).
    bool no_camera_last = false;    // the last delivered frame had no camera: the tracker is a frame or more behind
    bool measured_refused = false;  // the camera came back and that frame could not be measured: it starts with a reset instead
    uint64_t last_reset_frame = 0;  // newest delivered frame that carried a DLSS reset
    bool depth_evidence = false;    // observe is counting how the game writes the scene depth
    uint32_t camera_streak = 0;     // frames in a row with a camera while that counting is on
    // The rule the DX11 provider uses. What it is fed here is only what the queue was really given
    // (the R5, 2026-11-16): every recording keeps its own depth facts (observe), Execute reads
    // them for the lists it is about to forward, and they are added in submission order up to the
    // hand-over of the scene. A list recorded ahead, discarded or Reset adds nothing until, and
    // unless, it is submitted. The rule itself is advanced once a frame, at Present; record()
    // only asks what it would say (depth_weigh_locked) and changes nothing.
    na::native11::DepthDirection depth_dir;
    struct DepthBatch {
        ID3D12CommandList* const* lists = nullptr;     // the Execute batch being submitted (identity only)
        uint64_t submission = 0;                       // its number (stats.submissions)
        std::vector<na::native11::DepthEvidence> sums; // per list, in submission order
        UINT fed = 0;                                  // lists [0, fed) are already in depth_dir
    } depth_batch;
    uint64_t depth_fed_id = 0;      // the depth the facts gathered this frame are about
    bool depth_post_scene = false;  // this frame's scene was handed over and submitted: later lists are not evidence for it
    uint64_t eval_selection_version = 0; // live selection version of the last committed evaluation
    std::array<uint64_t, 4> last_scene_inputs{};
    // Games may draw the scene across several submissions per frame (Sniper Elite
    // Resistance). DLAA belongs after the LAST of them, before post-processing
    // reads the colour. Counted per frame; the previous frame's count is the target.
    // The target is the most common count over the last 16 frames (ties: the
    // smaller), so one odd frame cannot make DLAA alternate early/late/missing.
    // Mid-frame readers of the colour (refraction, reflections) do not end the
    // scene: Sniper Elite Resistance samples it between its scene submissions.
    uint32_t scene_batches_cur = 0, scene_batches_target = 0;
    uint8_t batch_hist[16] = {};
    uint32_t batch_hist_n = 0;
    // Inline insertion (games that record the end of the scene AND their
    // post-processing in one command list, Sniper Elite Resistance): DLAA is
    // recorded INTO the game's list at the moment it binds the scene colour for
    // reading, then the game's state is restored. Explicitly enabled in settings.
    bool inline_mode = false; // mirrors the route selector's Inline decision
    // Automatic route selection: the selector decides
    // between-list / inline / none per view from per-frame structure; Execute and
    // the inline trigger only carry out its decision.
    na::j2::RouteSelector router;
    na::j2::FrameAggregator frame_agg;
    uint64_t route_prev_late = 0, route_prev_post_scene = 0, route_prev_no_camera = 0, route_prev_no_state = 0;
    uint32_t route_gen_applied = 0;
    bool dlss_ready = false;
    // Placement profile: role classes of the scene
    // colour's consumers, learned from SUBMITTED frames; the inline trigger fires at an
    // accepted class, else the boundary matcher decides as before.
    na::j2::ConsumerProfile profile;
    na::j2::PostEntryProfile entries;
    na::j2::InsertionEvent capture_entry;
    SceneInput waiting_scene;
    SceneInput native_scene;
    DeferredNativeScale native_deferred;
    // The team audit: the recent scene
    // producers, retained until consumed or retired, so a consumer picks the compatible one by
    // actual GPU order instead of the single newest Close (SE5 closes three scene lists per
    // frame; a later unrelated Close must not discard the right producer). Bounded.
    std::deque<SceneInput> native_producers;
    // Quality stability gate (the tester, p34296: deliveries on alternating frames flicker worse than
    // none). A frame where the learned step was seen counts as an attempt; a frame where the
    // route passed every check before recording counts as ok. DLSS is written only once ok
    // frames have run g_quality_warmup in a row; a miss while engaged drops the run (one switch
    // back to the game's picture, then steady) and is counted.
    std::atomic<uint64_t> q_attempt_frame{0}, q_ok_frame{0};
    uint64_t q_run = 0;
    std::atomic<bool> q_dry_hit{false};
    uint64_t next_native_source=0,consumed_native_order=0;
    uint64_t consumed_foreign_native_source=0;
    JitterWrites jitter_writes;
    std::vector<na::j2::ColorEvent> frame_seq; // this frame's writes/consumers of the colour, submission order
    bool frame_seq_complete = true;
    uint64_t scene_color_id = 0;
    bool scene_single_subresource = false;
    uint32_t scene_w = 0, scene_h = 0;         // selected colour, mip 0 (class size reference)
    bool class_fired = false;                   // this frame's DLAA was triggered by a class
    na::j2::ClassKey fired_class;
    uint64_t fired_producer = 0;
    uint64_t fired_context = 0;
    uint32_t fired_mode = 0;                    // 1 class, 2 pair, 3 barrier, 4 boundary matcher, 5 between-list reader, 6 between-list entry, 7 after the known last scene list
    bool fired_barrier_event = false;           // the placement was judged at a barrier event
    // First scene write after this frame's DLAA (the late writer): pipeline, depth bound, where
    // (1 same list after our insertion, 2 a later list of the same batch, 3 a later batch).
    uint64_t late_frame = 0, late_pso = 0;
    uint32_t late_where = 0, late_writes = 0;
    bool late_depth = false;
    uint64_t route_prev_late_class = 0;
    uint64_t route_prev_external = 0; // the game's own upscaler evaluations so far (NGX + FSR + XeSS)
    uint32_t frame_rejects = 0;       // inline trigger rejections in the current frame
    char frame_reject_text[320] = {}; // the frame's first rejection, with both boundaries
    // What the separate-list hand-off (record_between_consumer) saw this frame. Diagnostic only:
    // a missed frame used to name an unrelated mid-scene entry instead of the step that declined.
    uint32_t frame_handoff = 0;       // HandoffBit flags of the current frame
    uint32_t frame_owned_entries = 0; // entry reads that arrived after this frame's DLSS was already submitted
    uint32_t prev_owned_entries = 0;  // the same count for the frame before
    char handoff_reader[320] = {};    // the frame's first entry that read the finished scene without being accepted
    // Readers the inline route turned away at RECORDING time because the frame number then open
    // already had its DLSS. If such a recording is submitted under a later frame number, the game
    // recorded it before the previous Present: that frame gets no inline DLSS (diagnostic only).
    struct RefusedReader { const void* list = nullptr; uint64_t rec = 0, frame = 0; bool by_submitted = false; };
    RefusedReader refused_readers[4];
    // The frame's placement story in submission/recording order (diagnostic only, see ft()).
    char frame_trace[1200] = {};
    uint32_t frame_trace_used = 0;
    uint32_t refused_next = 0;
    uint64_t dlss_tried_frame = ~0ull; // one early start attempt per frame
    bool inline_sample_locked = false; // NGX recorded: no new raster sample may start this frame
    bool inline_camera_submitted = false; // an earlier depth/camera batch may already be executing
    using LearnedInsertion = na::j2::LearnedInsertion;
    LearnedInsertion insertion_frame, insertion_learned, submitted_boundary;
    bool learned_delivered = false; // insertion_learned comes from a frame that got DLSS
    // Scene-end shapes of recent frames that DID get DLAA (SE5 p31032, 2026-11-06: the game
    // alternates between two frame shapes; with only the previous frame's shape learned,
    // every shape change missed, so DLSS flipped on/off frame by frame). Most recent first.
    static constexpr int kShapes = 8;
    LearnedInsertion delivered_shapes[kShapes];
    int delivered_shape_count = 0;
    char insertion_trace[2048] = {};
    size_t insertion_trace_used = 0;
    uint64_t inl_frame = 0; // last frame an inline DLAA was recorded
    // Render passes that held the scene's first reader (that reader's hand-over was refused inside the pass): their
    // first colour attachment, for the scene colour/depth they were learned with. DLAA is handed the scene right before
    // such a pass begins (handover_before_pass).
    struct PassReaders { uint64_t color = 0, depth = 0; uint64_t rt[4]{}; uint32_t n = 0; } pass_readers;
    struct InlinePending {
        const void* list = nullptr;
        uint64_t rec = 0, frame = 0;
        uint32_t slot = 0;
        uint32_t writes = 0;
        uint64_t color = 0;
        PendingHistory history;
        LearnedInsertion boundary; // actual insertion prefix, retained through submission
        bool valid = false;
        // Separate-list producer of a native delivery (the team bafa40a): recorded before
        // the producer was submitted; its order is confirmed when the game submits.
        uint64_t producer_list = 0; // observer id of the producer list
        uint64_t producer_rec = 0;
        na::nr::native::RecordingLease producer;
        uint64_t dest = 0; uint32_t dest_writes = 0; // the delivery target and its writes at delivery
    } inl;
    int64_t camera_offset = -1; // learned offset of the ViewProjection inside its block
    int64_t camera_param = -1;  // learned root parameter that binds the camera block
    int64_t camera_inv_delta = 64; // learned byte distance from the ViewProjection to its inverse
    int64_t camera_proj_delta = INT64_MIN; // learned distance to the camera's own projection matrix (none = INT64_MIN)
    bool camera_table = false;  // ... through a descriptor table
    // J1: this frame's injected camera jitter (see jitter_batch).
    struct Jitter {
        bool valid = false;
        bool applied = false;
        uint64_t res = 0, off = 0;           // the camera block it was found in
        double px[2] = {0, 0};               // sample, render pixels (DLSS: colour sampled at centre - jitter)
        uint8_t vp[2][64], inv[2][64];       // original matrices as stored (row / column layout)
        uint8_t jvp[2][64], jinv[2][64];     // jittered replacements
        bool has_proj = false;               // this camera's separate projection, including separate blocks
        uint8_t proj[2][64], jproj[2][64];   // original / jittered, row and column layouts
        uint32_t phase = 0;
        int layout = 0;                      // 0 row-major, 1 column-major (as the game stores it)
        // Projection window: the extent the sample was taken at (window or render size),
        // and the windowed replacements actually written when `windowed`.
        bool windowed = false;
        uint32_t ew = 0, eh = 0;
        uint8_t wvp[2][64], winv[2][64], wproj[2][64];
        // The previous frame's camera as the game stored it, and its windowed copy.
        bool has_prev = false;
        uint64_t frame = 0;                  // frame this sample was started in
        uint8_t prev[64], wprev[64];
    } jit;
    // Projection window engagement (see SetProjectionWindow).
    struct Window {
        bool engaged = false;
        uint64_t engage_frame = 0, last_frame = 0, hold_until = 0;
        uint32_t w = 0, h = 0, ew = 0, eh = 0;
        uint64_t drain_until = 0, scissor_from = UINT64_MAX;
        int mode = 0;
        uint32_t streak = 0;                 // consecutive presents with DLAA
        uint32_t recent_frames = 0, recent_missed = 0, recent_repeated = 0, breaker_stops = 0;
        uint64_t last_eval = 0;              // last frame DLSS evaluated a windowed corner (g.output holds it)
    } win;
    bool jitter_on = true; // DLAA needs jitter (with the texture mip bias set at start-up)
    // Viewport jitter: the sample set for each recent frame (index frame % 8).
    struct VpjEntry { uint64_t frame = 0; float x = 0.f, y = 0.f; uint8_t amount = 0; };
    VpjEntry vpj[8];
    uint32_t vpj_phase = 0;
    uint64_t vpj_submitted_frame=0,vpj_submitted_depth=0;
    na::viewport::SceneVotes<true> vpj_submitted;
    float delivered_border = 0.f;
    // Render-small jitter witness: the picture DLSS gets did not show J1's sample shifts (still
    // detailed pixels matched unshifted, not at the declared jitter difference). No jitter is then
    // applied or declared until the next re-test (frame), so DLSS is never told about a shift that
    // never reached the image (the team 4cbbf44: 96.9% of a still patch identical while jitter changed).
    bool jitter_unseen = false;
    uint64_t jitter_retest = 0;
    // Render-small: this frame's DLSS inputs other than colour, kept for PresentUpscale. depth32
    // and motion hold them (motion back in UAV at rest); the game queue orders them before Present.
    struct Deferred {
        bool valid = false;
        uint64_t frame = 0;          // J2 frame the inputs belong to (Present runs after OnPresent: frame + 1)
        float jx = 0.f, jy = 0.f;    // this frame's jitter, render pixels
        bool reset = false, reversed = false;
        uint32_t w = 0, h = 0;       // depth / motion size (the scene's)
        // Evidence capture (2026-11-04): the camera actually passed to the motion shader.
        na::camera::Matrix vp_cur{}, vp_prev{}, inv_cur{};
        bool camera_valid = false; // false: this frame's motion was measured with no camera, the matrices are empty
        std::array<double, 3> eye{}, forward{};
        uint32_t camera_source = 0, cut_reason = 0;
        uint64_t camera_age = 0, selection_version = 0;
        bool tracker_restart = false, flow_ran = false;
        na::diag::MotionOrigin motion_origin{};
        compute_flow::CutShow cut; // a measured scene cut DLSS has not been reset for yet: the frame shows its own picture
        ID3D12Resource* scene_color = nullptr; // exact pre-flow/pre-post copy of this deferred input
        float flow_jitter_x=0,flow_jitter_y=0;uint32_t flow_jitter_convention=0;uint64_t flow_jitter_epoch=0;
        ID3D12Resource *flow_residual = nullptr, *flow_valid = nullptr, *flow_mask = nullptr; // this frame's tier 3 (NPSR)
    } def;
    std::array<double, 3> def_prev_forward{}; bool def_prev_forward_ok = false; // fast-turn capture trigger
    // I1.4: J1's applied camera of the frame that just closed (OnPresent resets g.jit), for the
    // Present-time source; and the selected depth's clears seen while that frame was recorded.
    struct PresentCamera { bool valid = false; uint64_t frame = 0; na::camera::Matrix vp{}; double px[2] = {0, 0}; } pcam;
    uint32_t depth_clears_closed = 0;
    uint32_t small_csub = 0, small_dsub = 0; uint64_t small_color = 0, small_depth = 0; // last in-frame deferred record's views
    uint64_t small_last = 0;         // J2 frame PresentUpscale's DLSS last evaluated (history continues only from frame - 1)
    uint32_t small_ow = 0, small_oh = 0, small_rw = 0, small_rh = 0; // its last sizes
    Stats stats;
};
// Never destroyed: at process exit the observation hooks' own state may already
// be gone, and releasing D3D12 objects then would call into them.
State& g = *new State;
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
// Projection window, read by the scissor hook on game recording threads (no g.m there).
std::atomic<bool> g_window_enabled{false};
std::atomic<bool> g_render_small{false};
// I1.4: clears of the selected scene depth recorded since the last present (record time, any thread).
std::atomic<uint64_t> g_clear_watch{0};
std::atomic<uint32_t> g_depth_clears{0};
void on_depth_clear(ID3D12GraphicsCommandList*, uint64_t target)
{
    if (target && target == g_clear_watch.load(std::memory_order_relaxed)) g_depth_clears.fetch_add(1, std::memory_order_relaxed);
}
// Render-small: presents in a row shown stretched (no DLSS). A stretched frame shows the
// jittered picture as it is, so jitter stops after a few of them and resumes with DLSS.
std::atomic<uint32_t> g_small_stretch_streak{0};
std::atomic<ExecuteFn> g_forward{nullptr}; // the host's original ExecuteCommandLists (for PresentUpscale)
constexpr uint64_t kSmallViewId = kViewId + 1; // render-small: DLSS on the finished picture, its own history
std::atomic<bool> g_window_scissor{false};
std::atomic<bool> g_window_scissor_wanted{true}; // [j2] window_scissor (default on)
std::atomic<uint64_t> g_window_depth{0};
std::atomic<uint32_t> g_window_ew{0}, g_window_eh{0};
// P4-4 upscale target: set by Stage P / tests from any thread, read at recording.
std::mutex g_up_m;
UpscaleTarget g_up;
std::atomic<bool> g_native_bridge{false},g_native_reduced{false},g_native_discovery{false};
std::atomic<bool> g_screen_discovery_installed{false};
// A capture's frame record in a route without screen discovery (the inline route, a folded level):
// while set, the operation hook records the armed frame's ops and nothing else changes.
std::atomic<bool> g_capture_frame_record{false};
// DLAA working with a game's own TAA (taa12_*, below), decided at each present for the next frame, for the threads that
// record the game's lists and for our own sample.
std::atomic<uint8_t> g_taa12_way{0};        // na::taa::Way
std::atomic<uint64_t> g_taa12_pass{0};      // the temporal pass's pipeline while there is something to do at it (0: nothing)
std::atomic<bool> g_taa12_compute{false};   // it is a dispatch
std::atomic<uint32_t> g_taa12_vertices{0};  // of each of its draws (0: any number), told before any look-up at a draw
std::atomic<bool> g_taa12_early{false};     // DLAA may be asked for in a list recorded after the scene's: the scene's own recording is kept at its close
std::atomic<uint32_t> g_taa12_share{0};     // what taa12_share answers from: the way | the game's shift is known << 8 | its cycle << 16
std::atomic<bool> g_taa12_quiet{false};     // our own sample stays out of this frame: the game's is being measured
std::atomic<uint64_t> g_taa12_frame{0};     // g.frame, for the recording threads
std::atomic<uint64_t> g_taa12_replaced_frame{0}, g_taa12_covered_frame{0}; // the last frame whose pass was left out, or covered, for DLAA's picture
std::atomic<uint64_t> g_taa12_hook_refused{0};
std::atomic<const char*> g_taa12_hook_why{""};
// How much of our own sample the coming frame's picture gets (core OurShare), `block`: the shading block's width.
double taa12_share(double block)
{
    if (g_taa12_quiet.load(std::memory_order_relaxed)) return 0.0; // the game's own shift is being measured without ours
    const uint32_t v = g_taa12_share.load(std::memory_order_relaxed);
    return na::taa::OurShare(na::taa::Way(v & 0xff), (v >> 8 & 1) != 0, v >> 16, block);
}
uint32_t g_record_stage=0;bool g_record_done=false,g_record_owns_hooks=false; // the presenting thread's only
// The game's HUD sheet (learned from the traced frame: the output-size target whose run of blended
// draws ends right before the one write to the shown buffer), copied once a frame at its first
// draw while a capture runs. The copy is the sheet BEFORE any HUD draw of that frame; the capture
// saves it with the next evaluation as "hud_sheet_before_prev". Diagnostic only.
struct HudSheetGrab {
    std::mutex m;
    ComPtr<ID3D12Resource> copy; // COPY_DEST at rest; created once, never replaced
    bool has=false,refused=false;
    uint64_t grabs=0;
    uint64_t list_id=0,recording=0; // the recording that holds the latest copy (the sheet was its bound render target there)
    std::vector<std::pair<ComPtr<ID3D12Resource>,uint64_t>> retired; // a replaced copy lives on until this present count
    const char* last_refusal="the HUD sheet was not copied before its first HUD draw"; // why the last copy did not happen (static text)
    // Where the interface run starts, followed draw by
    // draw in one recording at a time (core/live_frame_gen.hpp RunEdge). The copy is taken again at every start.
    na::fglive::RunEdge edge;
    uint64_t edge_list=0,edge_recording=0;
    uint32_t edge_copies=0; // copies in that recording
    na::fglive::StreakCopy streak; // the copy is taken `g_hud_sheet_skip` draws into the run (found on the picture)
} g_hud_sheet;
std::atomic<uint32_t> g_hud_sheet_skip{0};
std::atomic<uint64_t> g_hud_sheet_id{0};
std::atomic<bool> g_hud_sheet_taken{false};
std::atomic<bool> g_hud_sheet_search{false}; // a live sheet needs a qualified copy point
void hud_sheet_grab(ID3D12GraphicsCommandList* l,uint64_t sheet) noexcept
{
    try{
        std::lock_guard<std::mutex> lock(g_hud_sheet.m);
        const uint64_t list_id=uint64_t(na::observe::IdOf(l)),recording=na::observe::ListRecording(l);
        if(g_hud_sheet.refused)return;
        if(g_hud_sheet_search.load(std::memory_order_relaxed)){
            if(list_id!=g_hud_sheet.edge_list||recording!=g_hud_sheet.edge_recording){
                g_hud_sheet.edge.Reset();g_hud_sheet.edge_list=list_id;g_hud_sheet.edge_recording=recording;g_hud_sheet.edge_copies=0;
            }
            // Interface-like exactly as the traced frame was read (trace_op): blended, no depth test.
            na::observe::DrawInfo di{};
            const bool known=na::observe::ListDrawState(l,di);
            const bool interface_like=known&&di.blend_mask!=0&&di.blend_mask!=NA_UNKNOWN_U32&&di.depth_enable!=1;
            if(g_hud_sheet.edge.Draw(interface_like)){ // a new run: an older copy of this recording is not this run's
                g_hud_sheet.streak.Begin();
                if(g_hud_sheet.list_id==list_id&&g_hud_sheet.recording==recording){
                    g_hud_sheet.list_id=g_hud_sheet.recording=0;
                    g_hud_sheet.last_refusal="the interface run was shorter than its learned copy point this frame";
                }
            }
            if(!interface_like||!g_hud_sheet.streak.Draw(g_hud_sheet_skip.load(std::memory_order_relaxed)))return;
            if(g_hud_sheet.edge_copies>=na::fglive::kMaxRunCopies){ // not an interface layout: this recording gives no picture
                if(g_hud_sheet.list_id==list_id&&g_hud_sheet.recording==recording)g_hud_sheet.list_id=g_hud_sheet.recording=0;
                g_hud_sheet.last_refusal="the picture switches between scene and interface draws too often in one command list to copy it each time";
                return;
            }
            ++g_hud_sheet.edge_copies;
        }else if(list_id&&list_id==g_hud_sheet.list_id&&recording==g_hud_sheet.recording)return; // once per recording
        if(na::observe::ListInRenderPass(l)){g_hud_sheet.last_refusal="the HUD is drawn inside a render pass, where no copy may be recorded";return;}
        ComPtr<ID3D12Resource> r;r.Attach(na::observe::AcquireResource(static_cast<na_object_id>(sheet)));
        if(!r)return;
        const auto d=r->GetDesc();
        if(d.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D||d.SampleDesc.Count!=1||d.DepthOrArraySize!=1){g_hud_sheet.refused=true;return;}
        if(!g_hud_sheet.copy){
            ComPtr<ID3D12Device> dev;if(FAILED(l->GetDevice(IID_PPV_ARGS(&dev))))return;
            D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC cd=d;cd.Flags=D3D12_RESOURCE_FLAG_NONE;cd.MipLevels=1;cd.Alignment=0;
            if(FAILED(dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&cd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&g_hud_sheet.copy)))){g_hud_sheet.refused=true;return;}
        }else{
            const auto c=g_hud_sheet.copy->GetDesc();
            if(c.Width!=d.Width||c.Height!=d.Height||c.Format!=d.Format){g_hud_sheet.refused=true;return;} // a changed sheet ends the grab; the copy is never replaced under a recorded list
        }
        // The sheet is the bound render target of the draw about to be recorded.
        na::gputime::Begin(l,1); // live Frame Generation: part of the HUD work's cost
        D3D12_RESOURCE_BARRIER b{};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;b.Transition.pResource=r.Get();b.Transition.Subresource=0;
        b.Transition.StateBefore=D3D12_RESOURCE_STATE_RENDER_TARGET;b.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_SOURCE;
        l->ResourceBarrier(1,&b);
        D3D12_TEXTURE_COPY_LOCATION dst{},src{};dst.pResource=g_hud_sheet.copy.Get();dst.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource=r.Get();src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        l->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
        std::swap(b.Transition.StateBefore,b.Transition.StateAfter);
        l->ResourceBarrier(1,&b);
        na::gputime::End(l,1);
        g_hud_sheet.has=true;++g_hud_sheet.grabs;g_hud_sheet.list_id=list_id;g_hud_sheet.recording=recording;
        g_hud_sheet_taken.store(true,std::memory_order_release);
    }catch(...){}
}
// ---- Route B live Frame Generation: the HUD-free picture (see live_dlaa.hpp) ----------------
std::atomic<bool> g_live_fg{false};
// The HUD-free picture is wanted: by Frame Generation (its back buffer) or by Neural Rendering (it works on the
// picture without the interface, which is then put back exactly).
bool live_fg_on()
{
    const auto& st = na::settings::Get();
    return g_live_fg.load(std::memory_order_relaxed) &&
           (st.fg_enabled.load(std::memory_order_relaxed) != 0 || st.nr_enabled.load(std::memory_order_relaxed) != 0 ||
            na::present::FrameGenLooking()); // failed for want of this picture: the menu unlocks once it is made
}
struct LiveHud {
    std::mutex m;
    ComPtr<ID3D12Resource> save;   // the sheet as the game's HUD left it (COPY_DEST at rest)
    ComPtr<ID3D12Resource> target; // the HUD-free picture (RENDER_TARGET at rest)
    ComPtr<ID3D12DescriptorHeap> rtv;
    DXGI_FORMAT rtv_format = DXGI_FORMAT_UNKNOWN;
    std::vector<std::pair<ComPtr<ID3D12Resource>, uint64_t>> retired; // replaced textures live until this present count
    bool refused = false;          // a resource could not be made: no more attempts until relearned
    bool restore_failed = false;   // the game's render target could not be put back once: off for this session
    // The recording whose re-run succeeded, and whether the presenter may use the picture: it may
    // only once that recording has been SUBMITTED (lists can be recorded ahead of the Present
    // that belongs to the previous frame).
    uint64_t done_list = 0, done_recording = 0;   // recorded, not yet submitted
    uint64_t tried_list = 0, tried_recording = 0; // one attempt per recording, whatever the outcome
    bool fresh = false;            // submitted since the presenter last asked
    uint64_t fresh_present = 0;    // the present count when it was submitted: valid only for the very next Present
    uint64_t shown[3]{};           // the pictures the game presented lately (the presenter's proxies)
    uint64_t learn_attempts = 0, redraws = 0, submitted = 0, skipped = 0, blended = 0, relearns = 0;
    na::fglive::HudTraceRetry retry;
    na::fglive::PresentPause learn_after; // a failed learning is tried again after this
    uint64_t presents = 0, attempts_at_present = 0, copies_at_present = 0;
    uint32_t frames_without_final = 0, frames_without_copy = 0; // consecutive presents without the learned route
    uint32_t learned = 0, run = 0;
    uint64_t sheet = 0;
    bool barrier_logged = false, first_ok_logged = false, first_submit_logged = false;
    struct Why { char text[112]; uint64_t n; };
    Why whys[10]{};                // skips counted by reason (RESULTS)
    char verdict[320] = "The HUD sheet has not been looked for yet (it is learned when Frame Generation or Neural Rendering is first on).";
    char why[112] = "The HUD-free picture is not ready yet.";
    char method[128] = "none yet";
    // hudfree/snapshot-before-interface (interface drawn on the shown picture): the copy point and per-recording draw counts.
    uint32_t variant = 0;          // na::fglive::HudVariant
    uint64_t snapshots = 0;        // copies taken (the "sheet copies" of this variant)
    struct Count { uint64_t list = 0, recording = 0; uint32_t draws = 0; };
    Count counts[16]{};
    // The judgement on a sheet (LiveHudJudgeCover), and until when that variant stays dropped.
    na::fglive::CoverJudge cover;
    na::fglive::CoverJudge watch;    // observation only for a direct backbuffer snapshot
    na::fglive::PresentPause cover_barred_until;
    bool cover_drop = false;         // the judgement dropped the variant: the next present forgets the sheet
    na::fglive::SplitSearch split;   // where inside the interface run the copy belongs (found on the picture)
    uint32_t known_skip = 0, known_run = 0, researches = 0;
} g_live_hud;
// hudfree/snapshot-before-interface active: the k-th draw into the shown picture in a recording is the first interface draw (-1 = off).
std::atomic<int64_t> g_live_snapshot_k{-1};
bool live_variant_active();
void live_hud_skip(const char* why) // caller holds g_live_hud.m
{
    ++g_live_hud.skipped;
    for (auto& w : g_live_hud.whys) {
        if (!w.n) { strncpy_s(w.text, why, _TRUNCATE); w.n = 1; break; }
        if (!std::strncmp(w.text, why, sizeof w.text - 1)) { ++w.n; break; }
    }
    if (std::strcmp(g_live_hud.why, why)) {
        strncpy_s(g_live_hud.why, why, _TRUNCATE);
        na::eventlog::Emit("fg_hud", "HUD-free picture skipped: %s (skips so far %llu)", why, static_cast<unsigned long long>(g_live_hud.skipped));
    }
}
bool live_hud_is_shown(uint64_t id)
{
    for (const uint64_t s : g_live_hud.shown) if (s && s == id) return true;
    return false;
}
D3D12_RESOURCE_BARRIER live_barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b, UINT sub = 0)
{
    D3D12_RESOURCE_BARRIER t{};
    t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    t.Transition = {r, sub, a, b};
    return t;
}
void live_copy0(ID3D12GraphicsCommandList* l, ID3D12Resource* dst, ID3D12Resource* src)
{
    D3D12_TEXTURE_COPY_LOCATION d{}, s{};
    d.pResource = dst; d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    s.pResource = src; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    l->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
}
const char* lookup_name(na::fglive::Lookup l) { return l == na::fglive::Lookup::Known ? "known" : l == na::fglive::Lookup::Absent ? "none" : "unavailable"; }
// The sheet's state at the final draw, from the records of THIS recording only (core/live_frame_gen.hpp
// ResolveSheetState has the proof). `diag` gets every lookup's answer for the log.
na::fglive::SheetState live_sheet_state(ID3D12GraphicsCommandList* l, uint64_t sheet_id, ID3D12Resource* sheet, bool same_recording, char* diag, size_t n)
{
    using na::fglive::Lookup;
    na::fglive::SheetStateInputs in;
    in.same_recording_as_copy = same_recording;
    uint32_t st = 0;
    in.whole.lookup = na::observe::ListLastState(l, static_cast<na_object_id>(sheet_id), &st) ? Lookup::Known : Lookup::Unavailable;
    in.whole.state = st;
    st = 0;
    switch (na::observe::ListStateSub(l, static_cast<na_object_id>(sheet_id), 0, &st)) {
    case na::observe::StateLookup::Known: in.sub0 = {Lookup::Known, st}; break;
    case na::observe::StateLookup::Absent: in.sub0 = {Lookup::Absent, 0}; break;
    default: in.sub0 = {Lookup::Unavailable, 0}; break;
    }
    if (in.whole.lookup != Lookup::Known && in.sub0.lookup == Lookup::Absent) in.whole.lookup = Lookup::Absent; // nothing named it at all
    D3D12_RESOURCE_STATES ts{};
    const auto ev = na::nr::states::Inspect(l, sheet, ts);
    if (ev == na::nr::states::Evidence::Known) in.tracker = {Lookup::Known, static_cast<uint32_t>(ts)};
    else if (ev == na::nr::states::Evidence::NoTransition) in.tracker = {Lookup::Absent, 0};
    else in.tracker = {Lookup::Unavailable, 0};
    bool observed = false, coverage = false, evidence = false;
    const bool flags = na::observe::ListStateFlags(l, &observed, &coverage, &evidence);
    snprintf(diag, n, "whole=%s(0x%X) sub0=%s(0x%X) tracker=%s(0x%X,%s) list{known=%d observed=%d coverage=%d evidence=%d} same_recording=%d",
             lookup_name(in.whole.lookup), in.whole.state, lookup_name(in.sub0.lookup), in.sub0.state, lookup_name(in.tracker.lookup),
             in.tracker.state, na::nr::states::Name(ev), flags ? 1 : 0, observed ? 1 : 0, coverage ? 1 : 0, evidence ? 1 : 0, same_recording ? 1 : 0);
    return na::fglive::ResolveSheetState(in);
}
// At the game's final draw into the shown picture (called before it is recorded): run it once
// more into our own target with the sheet's contents swapped for this recording's pre-HUD copy,
// then put the sheet back. Every refusal happens before anything is recorded, so the game's draw
// always sees its own sheet. The hook runs in HostWorkScope (our commands are host work).
void live_hud_redraw(ID3D12GraphicsCommandList* l, const na::observe::ShaderCall& call, uint64_t sheet_id, uint64_t shown_id) noexcept
{
    try {
        std::lock_guard<std::mutex> lock(g_live_hud.m);
        const uint64_t list_id = uint64_t(na::observe::IdOf(l)), recording = na::observe::ListRecording(l);
        if (list_id && list_id == g_live_hud.tried_list && recording == g_live_hud.tried_recording) return; // one attempt per recording
        g_live_hud.tried_list = list_id;
        g_live_hud.tried_recording = recording;
        ++g_live_hud.attempts_at_present;
        if (g_live_hud.restore_failed) { live_hud_skip("the game's render target could not be put back once; the HUD-free picture is off for this session"); return; }
        if (g_live_hud.refused) { live_hud_skip("the HUD-free picture's textures could not be made on the graphics card"); return; }
        if (call.indirect) { live_hud_skip("the game's final draw takes its arguments from the graphics card (indirect), so it cannot be run again"); return; }
        na::observe::DrawInfo di{};
        if (!na::observe::ListDrawState(l, di)) { live_hud_skip("the final draw's state is not known"); return; }
        if (!di.restorable) { live_hud_skip("the game's render target could not be restored after a second draw (not tracked)"); return; }
        if (di.rt_count != 1 || di.pso_rt_count > 1) { live_hud_skip("the final draw writes more than one picture"); return; }
        if (di.ds || (di.dsv_format && di.depth_enable != 0)) { live_hud_skip("the final draw uses a depth buffer"); return; }
        std::lock_guard<std::mutex> sheet_lock(g_hud_sheet.m);
        const bool same_recording = g_hud_sheet.copy && list_id && g_hud_sheet.list_id == list_id && g_hud_sheet.recording == recording;
        if (!g_hud_sheet.copy || (!same_recording && g_hud_sheet.list_id == 0)) { live_hud_skip(g_hud_sheet.last_refusal); return; }
        ComPtr<ID3D12Resource> sheet, shown;
        sheet.Attach(na::observe::AcquireResource(static_cast<na_object_id>(sheet_id)));
        shown.Attach(na::observe::AcquireResource(static_cast<na_object_id>(shown_id)));
        if (!sheet || !shown) { live_hud_skip("the HUD sheet or the shown picture has gone"); return; }
        char diag[256];
        const auto resolved = live_sheet_state(l, sheet_id, sheet.Get(), same_recording, diag, sizeof diag);
        if (!g_live_hud.barrier_logged) { // once: what the records say about the sheet at the first final draw
            g_live_hud.barrier_logged = true;
            na::eventlog::Emit("fg_hud", "sheet #%llu at the first final draw: %s -> %s%s", static_cast<unsigned long long>(sheet_id), diag,
                               resolved.known ? "state 0x" : "refused: ", resolved.known ? "" : resolved.why);
            if (resolved.known) na::eventlog::Emit("fg_hud", "sheet state 0x%X from the %s", resolved.state, resolved.source);
        }
        if (!resolved.known) {
            char why[112];
            snprintf(why, sizeof why, "HUD sheet state not proven: %.90s", resolved.why);
            live_hud_skip(why);
            static uint64_t logged_at = 0; // the full record now and then (the reason line above appears once per change)
            if (g_live_hud.skipped - logged_at >= 600 || !logged_at) { logged_at = g_live_hud.skipped; na::eventlog::Emit("fg_hud", "state lookups: %s", diag); }
            return;
        }
        const uint32_t shown_state = D3D12_RESOURCE_STATE_RENDER_TARGET; // it is the bound render target of this draw
        const auto sd = sheet->GetDesc(), bd = shown->GetDesc();
        ComPtr<ID3D12Device> dev;
        if (FAILED(l->GetDevice(IID_PPV_ARGS(&dev)))) { live_hud_skip("no device"); return; }
        const DXGI_FORMAT view = di.rtv_format ? static_cast<DXGI_FORMAT>(di.rtv_format) : bd.Format;
        const auto pd = g_hud_sheet.copy->GetDesc();
        if (pd.Width != sd.Width || pd.Height != sd.Height || pd.Format != sd.Format) { live_hud_skip("the HUD sheet changed size or format since it was learned"); return; }
        // A size or format change (resize, mode switch) replaces our textures; the old ones may still
        // be read by lists in flight, so they live on for a while.
        if (g_live_hud.save) {
            const auto c = g_live_hud.save->GetDesc();
            if (c.Width != sd.Width || c.Height != sd.Height || c.Format != sd.Format) { g_live_hud.retired.push_back({g_live_hud.save, g_live_hud.presents + 16}); g_live_hud.save.Reset(); }
        }
        if (g_live_hud.target) {
            const auto c = g_live_hud.target->GetDesc();
            if (c.Width != bd.Width || c.Height != bd.Height || c.Format != bd.Format) {
                g_live_hud.retired.push_back({g_live_hud.target, g_live_hud.presents + 16}); g_live_hud.target.Reset();
                g_live_hud.rtv_format = DXGI_FORMAT_UNKNOWN;
            }
        }
        if (!g_live_hud.save || !g_live_hud.target || !g_live_hud.rtv || g_live_hud.rtv_format != view) {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            if (!g_live_hud.save) {
                D3D12_RESOURCE_DESC cd = sd; cd.Flags = D3D12_RESOURCE_FLAG_NONE; cd.MipLevels = 1; cd.Alignment = 0;
                if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &cd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_live_hud.save)))) {
                    g_live_hud.refused = true; live_hud_skip("the HUD sheet's spare copy could not be made"); return;
                }
            }
            if (!g_live_hud.target) {
                D3D12_RESOURCE_DESC td = bd; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET; td.MipLevels = 1; td.Alignment = 0;
                if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&g_live_hud.target)))) {
                    g_live_hud.refused = true; live_hud_skip("the HUD-free picture could not be made"); return;
                }
                g_live_hud.target->SetName(L"NeuralAlias HUD-free picture");
            }
            if (!g_live_hud.rtv) {
                D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
                if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_live_hud.rtv)))) { g_live_hud.refused = true; live_hud_skip("no render-target view"); return; }
            }
            D3D12_RENDER_TARGET_VIEW_DESC rv{};
            rv.Format = view;
            rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            dev->CreateRenderTargetView(g_live_hud.target.Get(), &rv, g_live_hud.rtv->GetCPUDescriptorHandleForHeapStart());
            g_live_hud.rtv_format = view;
        }
        const auto S = static_cast<D3D12_RESOURCE_STATES>(resolved.state);
        constexpr auto CS = D3D12_RESOURCE_STATE_COPY_SOURCE, CD = D3D12_RESOURCE_STATE_COPY_DEST, RT = D3D12_RESOURCE_STATE_RENDER_TARGET;
        ID3D12Resource* pre = g_hud_sheet.copy.Get();
        ID3D12Resource* save = g_live_hud.save.Get();
        ID3D12Resource* target = g_live_hud.target.Get();
        na::gputime::Begin(l, 2);
        // 1. keep the sheet as the HUD left it; 2. put the pre-HUD copy in its place.
        { D3D12_RESOURCE_BARRIER b = live_barrier(sheet.Get(), S, CS); if (S != CS) l->ResourceBarrier(1, &b); }
        live_copy0(l, save, sheet.Get());
        { D3D12_RESOURCE_BARRIER b[2] = {live_barrier(sheet.Get(), CS, CD), live_barrier(pre, CD, CS)}; l->ResourceBarrier(2, b); }
        live_copy0(l, sheet.Get(), pre);
        { D3D12_RESOURCE_BARRIER b[2] = {live_barrier(sheet.Get(), CD, S), live_barrier(pre, CS, CD)}; l->ResourceBarrier(S != CD ? 2 : 1, S != CD ? b : b + 1); }
        // 3. a draw that blends onto the shown picture needs the same background under it.
        const bool blended = di.blend_class != 1;
        if (blended) {
            ++g_live_hud.blended;
            D3D12_RESOURCE_BARRIER b[2] = {live_barrier(shown.Get(), static_cast<D3D12_RESOURCE_STATES>(shown_state), CS), live_barrier(target, RT, CD)};
            l->ResourceBarrier(2, b);
            live_copy0(l, target, shown.Get());
            D3D12_RESOURCE_BARRIER a[2] = {live_barrier(shown.Get(), CS, static_cast<D3D12_RESOURCE_STATES>(shown_state)), live_barrier(target, CD, RT)};
            l->ResourceBarrier(2, a);
        }
        // 4. the same draw into our picture, then the game's own target back.
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = g_live_hud.rtv->GetCPUDescriptorHandleForHeapStart();
        l->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        if (call.kind == na::observe::ShaderKind::DrawIndexed)
            l->DrawIndexedInstanced(UINT(call.args[0]), UINT(call.args[1]), UINT(call.args[2]), INT(call.args[3]), UINT(call.args[4]));
        else
            l->DrawInstanced(UINT(call.args[0]), UINT(call.args[1]), UINT(call.args[2]), UINT(call.args[3]));
        const bool restored = na::observe::RestoreBindingState(l, false, false, 0, true, false, false);
        // 5. the sheet as the HUD left it, before the game's own draw reads it.
        { D3D12_RESOURCE_BARRIER b[2] = {live_barrier(sheet.Get(), S, CD), live_barrier(save, CD, CS)}; l->ResourceBarrier(S != CD ? 2 : 1, S != CD ? b : b + 1); }
        live_copy0(l, sheet.Get(), save);
        { D3D12_RESOURCE_BARRIER b[2] = {live_barrier(sheet.Get(), CD, S), live_barrier(save, CS, CD)}; l->ResourceBarrier(S != CD ? 2 : 1, S != CD ? b : b + 1); }
        na::gputime::End(l, 2);
        if (!restored) {
            // The game's draw would land in our picture: never again this session (and say so).
            g_live_hud.restore_failed = true;
            live_hud_skip("the game's render target could not be put back after the second draw; the HUD-free picture is switched off");
            na::eventlog::Emit("fg_hud", "FIRST FAILURE render target restore after the HUD-free draw (frame's final draw may be lost once)");
            return;
        }
        ++g_live_hud.redraws;
        g_live_hud.done_list = list_id;
        g_live_hud.done_recording = recording;
        if (!g_live_hud.first_ok_logged) {
            g_live_hud.first_ok_logged = true;
            na::eventlog::Emit("fg_hud", "FIRST SUCCESS HUD-free draw recorded (sheet state 0x%X from the %s; %s background; render target restored)",
                               resolved.state, resolved.source, blended ? "copied" : "no");
        }
        if (g_live_hud.variant == static_cast<uint32_t>(na::fglive::HudVariant::SheetAfterScene))
            snprintf(g_live_hud.method, sizeof g_live_hud.method, "%s", na::fglive::HudVariantName(na::fglive::HudVariant::SheetAfterScene));
        else
            snprintf(g_live_hud.method, sizeof g_live_hud.method, "hudfree/sheet-redraw: the HUD-free picture by running the game's final draw again%s",
                     blended ? " (over its background)" : "");
    } catch (...) {}
}
// hudfree/snapshot-before-interface: just before the first interface draw on the shown picture (its bound render target, so in
// RENDER_TARGET state there), copy it into our HUD-free picture. Everything happens in the game's own
// recording, in order; the game's render target binding is not touched.
void live_hud_snapshot(ID3D12GraphicsCommandList* l, uint64_t shown_id) noexcept // caller holds g_live_hud.m
{
    try {
        const uint64_t list_id = uint64_t(na::observe::IdOf(l)), recording = na::observe::ListRecording(l);
        if (list_id && list_id == g_live_hud.tried_list && recording == g_live_hud.tried_recording) return; // one attempt per recording
        g_live_hud.tried_list = list_id;
        g_live_hud.tried_recording = recording;
        ++g_live_hud.attempts_at_present;
        if (g_live_hud.refused) { live_hud_skip("the HUD-free picture's textures could not be made on the graphics card"); return; }
        ComPtr<ID3D12Resource> shown;
        shown.Attach(na::observe::AcquireResource(static_cast<na_object_id>(shown_id)));
        if (!shown) { live_hud_skip("the shown picture has gone"); return; }
        const auto bd = shown->GetDesc();
        if (bd.SampleDesc.Count != 1) { live_hud_skip("the shown picture is multisampled"); return; }
        ComPtr<ID3D12Device> dev;
        if (FAILED(l->GetDevice(IID_PPV_ARGS(&dev)))) { live_hud_skip("no device"); return; }
        if (g_live_hud.target) {
            const auto c = g_live_hud.target->GetDesc();
            if (c.Width != bd.Width || c.Height != bd.Height || c.Format != bd.Format) {
                g_live_hud.retired.push_back({g_live_hud.target, g_live_hud.presents + 16}); g_live_hud.target.Reset();
                g_live_hud.rtv_format = DXGI_FORMAT_UNKNOWN;
            }
        }
        if (!g_live_hud.target) {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC td = bd; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET; td.MipLevels = 1; td.Alignment = 0;
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&g_live_hud.target)))) {
                g_live_hud.refused = true; live_hud_skip("the HUD-free picture could not be made"); return;
            }
            g_live_hud.target->SetName(L"NeuralAlias HUD-free picture");
        }
        constexpr auto RT = D3D12_RESOURCE_STATE_RENDER_TARGET, CS = D3D12_RESOURCE_STATE_COPY_SOURCE, CD = D3D12_RESOURCE_STATE_COPY_DEST;
        ID3D12Resource* target = g_live_hud.target.Get();
        na::gputime::Begin(l, 2);
        D3D12_RESOURCE_BARRIER b[2] = {live_barrier(shown.Get(), RT, CS, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES), live_barrier(target, RT, CD)};
        l->ResourceBarrier(2, b);
        live_copy0(l, target, shown.Get());
        D3D12_RESOURCE_BARRIER a[2] = {live_barrier(shown.Get(), CS, RT, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES), live_barrier(target, CD, RT)};
        l->ResourceBarrier(2, a);
        na::gputime::End(l, 2);
        ++g_live_hud.redraws;
        ++g_live_hud.snapshots;
        g_live_hud.done_list = list_id;
        g_live_hud.done_recording = recording;
        if (!g_live_hud.first_ok_logged) {
            g_live_hud.first_ok_logged = true;
            na::eventlog::Emit("fg_hud", "FIRST SUCCESS HUD-free picture copied just before the first interface draw (hudfree/snapshot-before-interface)");
        }
    } catch (...) {}
}
// The k-th draw into a shown picture in this recording (counted per list and recording).
void live_hud_count_draw(ID3D12GraphicsCommandList* l, uint64_t rt, int64_t k) noexcept
{
    try {
        std::lock_guard<std::mutex> lock(g_live_hud.m);
        if (!g_live_hud.learned || !live_hud_is_shown(rt)) return;
        const uint64_t list_id = uint64_t(na::observe::IdOf(l)), recording = na::observe::ListRecording(l);
        LiveHud::Count* c = nullptr;
        for (auto& e : g_live_hud.counts) if (e.list == list_id) { c = &e; break; }
        if (!c) { c = &g_live_hud.counts[list_id % 16]; *c = {list_id, recording, 0}; }
        if (c->recording != recording) { c->recording = recording; c->draws = 0; }
        if (c->draws == uint32_t(k)) live_hud_snapshot(l, rt);
        ++c->draws;
    } catch (...) {}
}
bool live_variant_active() { return g_hud_sheet_id.load(std::memory_order_acquire) != 0 || g_live_snapshot_k.load(std::memory_order_acquire) >= 0; }
// From J2's ExecuteCommandLists: the HUD-free picture becomes usable once the recording that drew
// it is submitted (queue order is certain there).
void live_hud_submitted(UINT count, ID3D12CommandList* const* lists)
{
    if (!g_live_fg.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(g_live_hud.m);
    if (!g_live_hud.done_list) return;
    for (UINT i = 0; i < count; ++i) {
        if (!lists[i] || uint64_t(na::observe::IdOf(lists[i])) != g_live_hud.done_list) continue;
        if (na::observe::ListRecording(lists[i]) != g_live_hud.done_recording) continue;
        g_live_hud.fresh = true;
        g_live_hud.fresh_present = g_live_hud.presents;
        ++g_live_hud.submitted;
        g_live_hud.done_list = g_live_hud.done_recording = 0;
        if (!g_live_hud.first_submit_logged) { g_live_hud.first_submit_logged = true; na::eventlog::Emit("fg_hud", "FIRST SUCCESS HUD-free picture submitted"); }
        return;
    }
}
// Present-time bookkeeping while the sheet is in use: the pictures the game presents, frames with
// no final draw or no sheet copy (menus, loading, cutscenes, a changed frame shape), relearning.
// Returns true when the learned shape no longer matches and must be learned again.
bool live_hud_present(uint64_t shown, uint64_t sheet_copies)
{
    std::lock_guard<std::mutex> lock(g_live_hud.m);
    ++g_live_hud.presents;
    for (size_t i = 0; i < g_live_hud.retired.size();)
        if (g_live_hud.retired[i].second <= g_live_hud.presents) g_live_hud.retired.erase(g_live_hud.retired.begin() + static_cast<std::ptrdiff_t>(i)); else ++i;
    if (shown && !live_hud_is_shown(shown)) { g_live_hud.shown[2] = g_live_hud.shown[1]; g_live_hud.shown[1] = g_live_hud.shown[0]; g_live_hud.shown[0] = shown; }
    g_live_hud.retry.Observe(na::present::HudGameplayRequested(), g_live_hud.learn_after);
    if (!g_live_hud.learned) return false;
    if (g_live_hud.cover_drop) { // judged on the picture: not an interface. Real frames only; looked for again later.
        g_live_hud.cover_drop = false;
        na::present::NoteHudRelearn();
        g_live_hud.frames_without_copy = g_live_hud.frames_without_final = 0;
        g_live_hud.learned = 0;
        g_live_hud.variant = 0;
        g_live_hud.refused = false;
        g_live_hud.cover_barred_until.Set(g_live_hud.presents, 1800, GetTickCount64());
        g_live_hud.learn_after.Set(g_live_hud.presents, 600, GetTickCount64());
        snprintf(g_live_hud.verdict, sizeof g_live_hud.verdict, "No generated pictures: what was separated as interface covered most of the screen (%.0f%%), so it is not an interface; looked for again later",
                 double(g_live_hud.cover.last_share) * 100.0);
        snprintf(g_live_hud.method, sizeof g_live_hud.method, "none: HUD not separable, real frames only");
        return true;
    }
    const bool copied = sheet_copies != g_live_hud.copies_at_present;
    g_live_hud.copies_at_present = sheet_copies;
    const bool final_seen = g_live_hud.attempts_at_present != 0;
    g_live_hud.attempts_at_present = 0;
    g_live_hud.frames_without_copy = copied ? 0 : g_live_hud.frames_without_copy + 1;
    g_live_hud.frames_without_final = final_seen ? 0 : g_live_hud.frames_without_final + 1;
    if (!copied) live_hud_skip("no HUD was drawn on the learned sheet this frame (menu, loading or cutscene)");
    else if (!final_seen) live_hud_skip("the game's final draw into the shown picture was not seen this frame");
    const unsigned missing = g_live_hud.retry.playing ? 12u : 120u;
    if (g_live_hud.frames_without_copy >= missing || g_live_hud.frames_without_final >= missing) {
        const bool no_copy = g_live_hud.frames_without_copy >= missing;
        na::referee_ledger::EndHudSearch(g_live_hud.split, true);
        ++g_live_hud.relearns;
        na::present::NoteHudRelearn(); // the still-area steadying drops its frame pair
        na::eventlog::Emit("fg_hud", "relearning the HUD sheet (%llu): %s for %u frames in a row", static_cast<unsigned long long>(g_live_hud.relearns),
                           no_copy ? "nothing was drawn on the learned sheet" : "no final draw into the shown picture was seen", missing);
        g_live_hud.frames_without_copy = g_live_hud.frames_without_final = 0;
        g_live_hud.learned = 0;
        g_live_snapshot_k.store(-1, std::memory_order_release);
        g_live_hud.refused = false;
        g_live_hud.learn_after.Clear(g_live_hud.presents); // at once
        snprintf(g_live_hud.verdict, sizeof g_live_hud.verdict, "The HUD sheet is being learned again (the frame's shape changed).");
        return true;
    }
    return false;
}
bool native_discovery_enabled() {
    const auto& s = na::settings::Get();
    return na::settings::EffectsReady() && g.enabled.load(std::memory_order_relaxed) &&
        !Paused() && s.referee_enabled.load(std::memory_order_relaxed) &&
        !s.j2_scale_mode.load(std::memory_order_relaxed) && !s.j2_route.load(std::memory_order_relaxed) &&
        !s.j2_inline.load(std::memory_order_relaxed);
}
struct NativeExtent{uint32_t rw=0,rh=0,ow=0,oh=0;} g_native_extent; // under g_up_m
thread_local ID3D12GraphicsCommandList* t_native_hint=nullptr;
thread_local uint64_t t_native_color=0,t_native_depth=0;
// Audit 2026-11-06: the hint survives non-qualifying operations (bloom,
// luminance, SSR reading the same colour) for a bounded number of operations
// in the SAME recording, instead of being spent on the first draw after the
// bind. Each examined operation must itself read the scene colour.
thread_local uint64_t t_native_recording=0;thread_local uint32_t t_native_budget=0;
constexpr uint32_t kNativeHintOps=24;
// Why the bridge did or did not find the game's upscale pass (status + log).
struct NativeBridgeCounters {
    std::atomic<uint64_t> hints{0},examined{0},not_reading{0},snapshot{0},source_size{0},draw_state{0},viewport{0},
        no_destination{0},ambiguous{0},candidates{0},recorded{0},record_failed{0},after_skipped{0},redirected{0},redirect_failed{0},redirect_submitted{0},depth_state_refused{0},
        st_gated{0},st_full{0},st_examined{0},st_no_input{0},st_ambiguous{0},st_draw_state{0},st_candidates{0},st_recorded{0},st_failed{0},
        st_ungated_full{0},st_budget{0},st_aux{0},
        // Late-bound route: learned dispatches staged for resolution at submission, how many
        // had descriptors rewritten after recording (changed) or not (same), and how many
        // resolved to the learned images and went to the list-boundary DLSS.
        st_late_staged{0},st_late_changed{0},st_late_same{0},st_late_resolved{0},st_late_inline{0},
        st_late_no_producer{0},st_late_no_state{0}, // inline not taken: no established producer / input state unknown at record time
        // Depth snapshots at scene-list Close: closes seen, depth state unknown (no snapshot),
        // unsupported depth format, no free slot, taken.
        snap_closes{0},snap_depth_unknown{0},snap_format{0},snap_no_slot{0},snap_taken{0};
    std::mutex m;char reason[200]{};
    // The team bafa40a (5c/5d), under m: every refusal reason with its count, and first
    // vs sustained delivery (by submitted frame).
    struct Refusal{char why[100];uint64_t n;};Refusal refusals[24]{};uint32_t refusal_kinds=0;
    uint64_t delivered=0,first_delivery_frame=0,last_delivery_frame=0,streak=0,best_streak=0,order_refused=0,later_written=0;
    // Quality route only (the team 480af25): reconstructions entered at the learned step,
    // and DLSS recordings there that failed (NGX or J2 refusal inside record()).
    std::atomic<uint64_t> q_entered{0},q_failed{0};uint32_t src_w=0,src_h=0,src_fmt=0,seen_w=0,seen_h=0,seen_fmt=0;
    std::atomic<uint64_t> q_warmup{0},q_drops{0}; // stability gate: frames held back while warming up; runs dropped by a miss
    // Every distinct full-output writer seen while waiting (pipeline + kind), with its
    // render-size inputs: the log names the game's upscale step instead of guessing.
    struct Step{uint64_t pso=0;bool compute=false;uint32_t dw=0,dh=0,df=0,inputs=0,iw=0,ih=0,ifmt=0,scene=0;uint64_t n=0;char verdict[24]{};};
    Step steps[8];uint32_t step_count=0;
    void step(uint64_t pso,bool compute,uint32_t dw,uint32_t dh,uint32_t df,uint32_t inputs,uint32_t iw,uint32_t ih,uint32_t ifmt,bool scene,const char* verdict){
        std::lock_guard<std::mutex> lock(m);
        for(uint32_t i=0;i<step_count;++i)if(steps[i].pso==pso&&steps[i].compute==compute){++steps[i].n;std::snprintf(steps[i].verdict,sizeof steps[i].verdict,"%s",verdict);return;}
        if(step_count==8)return;
        auto& e=steps[step_count++];e={pso,compute,dw,dh,df,inputs,iw,ih,ifmt,scene?1u:0u,1,{}};std::snprintf(e.verdict,sizeof e.verdict,"%s",verdict);
    }
};
NativeBridgeCounters& g_nb=*new NativeBridgeCounters;
// Presented-frame trace (the team 697b223 (e)): while the scene is reduced, about every
// 15 s one whole submitted frame is recorded (every draw/dispatch: pipeline, viewport or
// groups, blend/depth, used inputs and outputs with sizes and view formats). At Present
// the chain is walked BACKWARD from the presented image to the first pass whose input is
// render size and whose output is full size: the real scale crossing. Diagnostic only.
struct TraceIo {
    uint64_t id = 0;
    uint32_t w = 0, h = 0, fmt = 0, vfmt = 0;
    bool whole = false;
    char binding = 0;
    uint32_t param=UINT_MAX, offset=0; // exact SRV table coordinate, resolved with the trace
};
struct NativeCrossing {
    uint64_t pso = 0, input = 0, output = 0, scene = 0;
    uint32_t rw = 0, rh = 0, ow = 0, oh = 0;
    uint32_t in_view = 0, out_view = 0, gx = 0, gy = 0, gz = 0;
    bool separate_reader = false;
    // Execution-resolved input equals the last actual draw's sole target.
    // Unlike a current binding, this survives the game's OM unbind before CS.
    bool input_is_last_draw = false;
    uint32_t input_param=UINT_MAX, input_offset=0;
    uint64_t native_depth = 0; // a native DLAA candidate must still pair with this depth
    uint64_t light_peer = 0; // independently proved peer of a rotating lighting input
    bool operator==(const NativeCrossing& b) const {
        return pso==b.pso&&input==b.input&&output==b.output&&scene==b.scene&&
            rw==b.rw&&rh==b.rh&&ow==b.ow&&oh==b.oh&&in_view==b.in_view&&out_view==b.out_view&&
            gx==b.gx&&gy==b.gy&&gz==b.gz&&separate_reader==b.separate_reader&&
            input_param==b.input_param&&input_offset==b.input_offset&&native_depth==b.native_depth&&light_peer==b.light_peer;
    }
    // The same step reading another render-size image (p27252: SE5's pso 556 alternates its
    // input between #13433 and #13435 while the output #13437 stays).
    bool same_step(const NativeCrossing& b) const {
        return pso==b.pso&&output==b.output&&scene==b.scene&&
            rw==b.rw&&rh==b.rh&&ow==b.ow&&oh==b.oh&&in_view==b.in_view&&out_view==b.out_view&&
            gx==b.gx&&gy==b.gy&&gz==b.gz&&input_param==b.input_param&&input_offset==b.input_offset;
    }
    bool screen_region() const { return native_depth && (rw != ow || rh != oh); }
    bool lighting_pair(const NativeCrossing& other) const {
        return light_peer && light_peer == other.input && other.light_peer == input &&
            native_depth == other.native_depth && same_step(other);
    }
};
struct TraceOp {
    bool compute = false, direct = false, transfer = false, preserves = false, reflected = false;
    bool blend = false, depth = false;
    bool scene = false;     // a draw that cannot be a pass over the screen (core MayBePass): the temporal-pass observer counts only what it writes
    uint64_t vertices = 0;  // times the instances, 0: not known (an indirect draw)
    // The bindings could not be snapshotted (unbounded table, missing typed view...):
    // only the bound render target and the full-size images the list samples are known.
    bool inferred = false;
    uint64_t paired_depth = 0;
    const char* why = nullptr; // inferred: the snapshot's failure (a static string)
    bool heap_indexing = false; // reads ResourceDescriptorHeap[] directly (inputs no table shows)
    uint64_t list = 0, recording = 0; // the recording this op belongs to
    uint64_t pso = 0;
    uint64_t last_draw_rt = 0;
    uint32_t vw = 0, vh = 0, gx = 0, gy = 0, gz = 0, uavs = 0, descriptor_slots = 0;
    uint32_t root_uavs = 0; // buffers written through root views, counted for the temporal-pass observer only
    ID3D12CommandQueue* queue = nullptr;
    std::vector<TraceIo> in, out;
    // Table snapshot kept until the list is submitted: the game may write the table's
    // descriptors AFTER recording the operation (SE5 p11148: pso 556's table held stale
    // ring content at record time). At submission the mirror is re-read; when it changed,
    // in/out are rebuilt from it and the record-time view is kept in in_rec/out_rec.
    std::shared_ptr<na::observe::NativeOperation> snap;
    uint32_t late = 0; // descriptors that changed between recording and submission
    std::vector<TraceIo> in_rec, out_rec;
};
struct NativeTrace{
    std::mutex m;std::atomic<bool> armed{false};
    std::atomic<bool> refresh_requested{false};
    uint64_t refresh_at=0;
    uint64_t lighting_probe_at = 0, lighting_search_at = 0;
    uint32_t frames=0,untraced=0,traced_lists=0;uint64_t ops=0,traces=0,presents=0,armed_at=0;
    bool hud_only=false; // the armed frame is read for the interface alone (the picture is already found)
    std::atomic<bool> taa_only{false}; // armed for a window of the game's-own-TAA observer (taa12_*): its frames are fed, never analysed
    std::atomic<uint64_t> taa_window{0}; // counts those windows (trace_op's run of scene draws belongs to one)
    // 83b0749 run: presented=1963 never connected, untraced=1 every trace.
    // Which list that is: id/recording, list type, queue type, position among the frame's ops.
    struct Untraced{uint64_t id=0,recording=0;int type=-1,queue_type=-1;size_t at=0;};
    std::vector<Untraced> untraced_lists;
    std::map<std::pair<uint64_t,uint64_t>,std::vector<TraceOp>> recs;std::vector<TraceOp> frame;
    // p49436: presented #1963 (FP16 swap chain) never had a traced writer, while the
    // game's upscaled image #13962 is 8-bit UNORM, so a shader pass (not a copy)
    // converts one into the other. Two ways that pass can be missing, both handled:
    // its bindings cannot be snapshotted (the op was silently dropped), or its list
    // was recorded outside the trace window (recorded once, executed every frame).
    uint64_t inferred=0,inferred_present=0;char inferred_reason[96]{};
    std::vector<uint64_t> full_ids;                  // whole output-size images written in traced ops (cap 64)
    std::atomic<uint64_t> presented_ids[3]{};        // the last distinct presented buffers
    std::deque<std::pair<std::pair<uint64_t,uint64_t>,TraceOp>> present_cache; // ops writing a presented buffer, by list recording, in order (cap 64)
    uint64_t cached_used=0,crossing_aux=0,other_queue=0,via_inferred=0,invalidated=0,variant_changes=0;
    // Late-bound tables in this trace: ops whose descriptors changed between recording and
    // submission, ops that had a table at all, and the run total of changed ops.
    uint32_t late_ops=0,late_tabled=0;std::atomic<uint64_t> late_total{0};
    // The presenting pass could not be read (p51016: SE5's final pass uses runtime-
    // indexed bindless arrays): the frame's render->full crossings are offered one at
    // a time as PROVISIONAL and learned only after the screen probe confirms them.
    NativeCrossing provisional;std::atomic<uint64_t> provisional_pso{0};
    struct RetryCrossing { NativeCrossing crossing; uint64_t after; };
    std::vector<RetryCrossing> refuted;
    bool CoolingDown(const NativeCrossing& crossing, uint64_t now) const {
        return std::any_of(refuted.begin(), refuted.end(), [&](const RetryCrossing& entry) {
            return entry.crossing == crossing && now < entry.after;
        });
    }
    uint64_t provisionals=0,verified=0,refutations=0;
    uint32_t learned_interval=900; // presents between re-verifying traces once learned (tests shorten it)
    char result[4096]{};
    NativeCrossing previous, learned;
    NativeCrossing lighting[2];
    std::atomic<uint64_t> lighting_pso{0}, active_lighting{0};
    bool find_lighting = false;
    void ClearLighting() {
        lighting[0] = lighting[1] = {};
        lighting_probe_at = 0;
        lighting_search_at = 0;
        lighting_pso.store(0, std::memory_order_release);
        active_lighting.store(0, std::memory_order_release);
        find_lighting = false;
    }
    bool ProvedLighting(const NativeCrossing& reader) const {
        return lighting[0] == reader || lighting[1] == reader;
    }
    bool native_resolution = false;
    uint64_t discovery_color = 0, discovery_depth = 0;
    ID3D12CommandQueue* discovery_queue = nullptr;
    const void* discovery_source = nullptr;
    NativeExtent discovery_extent;
    uint32_t discovery_misses = 0;
    std::vector<uint64_t> learned_inputs; // every render-size input the learned step was seen reading (cap 4)
    std::atomic<uint64_t> learned_pso{0};
    void note_input(uint64_t id){
        if(!id)return;
        const auto found=std::find(learned_inputs.begin(),learned_inputs.end(),id);
        if(found!=learned_inputs.end())learned_inputs.erase(found);
        else if(learned_inputs.size()==4)learned_inputs.erase(learned_inputs.begin());
        learned_inputs.push_back(id); // retain recent variants after level/input replacement
    }
};
NativeTrace& g_trace=*new NativeTrace;
bool verified_native_reader() {
    return g_native_discovery.load(std::memory_order_relaxed) && native_discovery_enabled() &&
           g_trace.learned_pso.load(std::memory_order_acquire);
}
constexpr uint64_t kTraceOps=60000;
TraceIo trace_view(ID3D12Resource* resource, uint64_t id, uint32_t view, bool whole, char binding=0)
{
    const auto d = resource->GetDesc();
    return {id, uint32_t(d.Width), d.Height, uint32_t(d.Format), view,
            whole && d.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
            d.DepthOrArraySize==1 && d.MipLevels==1 && d.SampleDesc.Count==1,binding};
}
// The draws recorded on this thread in a window of the game's-own-TAA observer (trace_op).
thread_local na::taa::DrawRun t_trace_run;
void trace_append(ID3D12GraphicsCommandList* l, TraceOp&& op)
{
    const auto key = std::make_pair(uint64_t(na::observe::IdOf(l)), na::observe::ListRecording(l));
    if (!key.first || !key.second) return;
    NativeExtent e;
    { std::lock_guard<std::mutex> lock(g_up_m); e=g_native_extent; }
    std::lock_guard<std::mutex> lock(g_trace.m);
    if (!g_trace.armed.load(std::memory_order_relaxed) || g_trace.ops >= kTraceOps) return;
    ++g_trace.ops;
    op.list=key.first; op.recording=key.second;
    // Whole output-size images: the candidates an inferred op can be shown to sample.
    if (!op.inferred) for (const auto& o : op.out)
        if (o.id && o.whole && o.w==e.ow && o.h==e.oh &&
            std::find(g_trace.full_ids.begin(),g_trace.full_ids.end(),o.id)==g_trace.full_ids.end()) {
            if (g_trace.full_ids.size()>=64) g_trace.full_ids.erase(g_trace.full_ids.begin());
            g_trace.full_ids.push_back(o.id);
        }
    g_trace.recs[key].push_back(std::move(op));
}
bool trace_is_presented(uint64_t id)
{
    if (!id) return false;
    for (const auto& p : g_trace.presented_ids) if (p.load(std::memory_order_relaxed)==id) return true;
    return false;
}
// An op whose bindings cannot be snapshotted even with the reflected registers
// (a runtime-indexed unbounded array, a missing typed view ...). Only a draw on a
// direct list is described: its bound render target, and as LEADS (binding 'l')
// the whole output-size images already seen written that this recording sampled
// somewhere. A lead is not proof the draw read it (6a48746): trace_analyze
// stops at such a writer and names it instead of walking through it.
bool trace_inferred(ID3D12GraphicsCommandList* l, TraceOp& t)
{
    if (l->GetType()!=D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
    na_object_id rt=0, ds=0;
    if (!na::observe::ListCurrentTargets(l,&rt,&ds) || !rt) return false;
    ComPtr<ID3D12Resource> target;
    target.Attach(na::observe::AcquireResource(rt));
    if (!target) return false;
    t.inferred=true; t.direct=true; t.pso=na::observe::ListPipelineId(l);
    na::observe::DrawInfo d;
    if (na::observe::ListDrawState(l,d)) { t.blend=d.blend_mask!=0&&d.blend_mask!=NA_UNKNOWN_U32; t.depth=d.depth_enable==1; }
    t.preserves=t.blend||t.depth;
    t.out.push_back(trace_view(target.Get(),rt,uint32_t(target->GetDesc().Format),true,'r'));
    std::vector<uint64_t> ids;
    { std::lock_guard<std::mutex> lock(g_trace.m); ids=g_trace.full_ids; }
    for (const auto id : ids) {
        if (id==rt || !na::observe::ListSamplesTexture(l,id)) continue;
        ComPtr<ID3D12Resource> r;
        r.Attach(na::observe::AcquireResource(id));
        if (r) t.in.push_back(trace_view(r.Get(),id,uint32_t(r->GetDesc().Format),true,'l'));
    }
    return true;
}
void trace_note_inferred(const char* why, bool present)
{
    std::lock_guard<std::mutex> lock(g_trace.m);
    ++g_trace.inferred; if (present) ++g_trace.inferred_present;
    std::snprintf(g_trace.inferred_reason,sizeof g_trace.inferred_reason,"%s",why?why:"unknown");
}
void trace_texture(ID3D12GraphicsCommandList* l, const na::observe::TextureCall& call) noexcept
{
    if (!g_trace.armed.load(std::memory_order_relaxed)) return;
    t_trace_run.End();
    try {
        using na::observe::TextureKind;
        TraceOp op;
        if (call.kind == TextureKind::ClearColor) {
            na::observe::OperationDescriptor target;
            if (!na::observe::NativeDescriptor(call.target, target) || !target.resource) return;
            op.out.push_back(trace_view(target.resource.Get(), target.view.resource, uint32_t(target.view.rtv.Format),
                !target.view.explicit_view || (target.view.rtv.ViewDimension==D3D12_RTV_DIMENSION_TEXTURE2D && target.view.rtv.Texture2D.MipSlice==0),'r'));
            op.preserves = call.rect_count != 0;
        } else {
            if (!call.source || !call.destination) return;
            const auto source = trace_view(call.source, na::observe::IdOf(call.source), 0, true);
            const auto dest = trace_view(call.destination, na::observe::IdOf(call.destination), 0, true);
            if (!dest.id || !dest.whole) return;
            const bool whole_region = call.kind == TextureKind::CopyRegion &&
                call.source_location.Type==D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
                call.destination_location.Type==D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
                !call.source_location.SubresourceIndex && !call.destination_location.SubresourceIndex &&
                !call.x && !call.y && !call.z &&
                (!call.box || (!call.box->left && !call.box->top && !call.box->front &&
                    call.box->right==source.w && call.box->bottom==source.h && call.box->back==1));
            op.transfer = source.whole && source.id && source.w==dest.w && source.h==dest.h &&
                (call.kind==TextureKind::Copy || whole_region);
            if (op.transfer) op.in.push_back(source);
            op.out.push_back(dest);
        }
        if (op.out.size() == 1 && call.kind == TextureKind::ClearColor) {
            na_object_id color = 0, depth = 0;
            na::observe::ListCurrentTargets(l, &color, &depth);
            if (op.out[0].id == color) op.paired_depth = depth;
        }
        trace_append(l, std::move(op));
    } catch (...) {}
}
// cache=true: outside a trace window, an op that writes a presented buffer is kept
// by list recording, so a list recorded once and executed every frame is still known.
// The op's inputs/outputs from a snapshot's used table descriptors and bound render targets.
void trace_fill_io(const na::observe::NativeOperation& op, TraceOp& t){
    t.in.clear();t.out.clear();t.uavs=0;t.root_uavs=op.root_uavs;
    for (const auto& d : op.descriptors) {
        if (!d.used || !d.resource) continue;
        const auto desc = d.resource->GetDesc();
        if (d.view.kind==NA_DESC_UAV) ++t.uavs;
        if (desc.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D) continue;
        if (d.view.kind==NA_DESC_SRV) {
            const auto& srv = d.view.srv;
            const bool whole = !d.view.explicit_view || (srv.ViewDimension==D3D12_SRV_DIMENSION_TEXTURE2D &&
                !srv.Texture2D.MostDetailedMip && !srv.Texture2D.PlaneSlice);
            t.in.push_back(trace_view(d.resource.Get(), d.view.resource,
                d.view.explicit_view ? uint32_t(srv.Format) : uint32_t(desc.Format), whole,'s'));
            const auto index=static_cast<uint32_t>(&d-op.descriptors.data());
            for(const auto& table:op.tables) if(index>=table.first && index-table.first<table.count){
                t.in.back().param=table.param;t.in.back().offset=index-table.first;break;
            }
        } else if (d.view.kind==NA_DESC_UAV) {
            const auto& uav = d.view.uav;
            const bool whole = !d.view.explicit_view || (uav.ViewDimension==D3D12_UAV_DIMENSION_TEXTURE2D &&
                !uav.Texture2D.MipSlice && !uav.Texture2D.PlaneSlice);
            t.out.push_back(trace_view(d.resource.Get(), d.view.resource,
                d.view.explicit_view ? uint32_t(uav.Format) : uint32_t(desc.Format), whole,'u'));
        }
    }
    for (const auto& d : op.colors) if (d.resource) {
        const auto& rtv = d.view.rtv;
        t.out.push_back(trace_view(d.resource.Get(), d.view.resource,
            d.view.explicit_view ? uint32_t(rtv.Format) : uint32_t(d.resource->GetDesc().Format),
            !d.view.explicit_view || (rtv.ViewDimension==D3D12_RTV_DIMENSION_TEXTURE2D &&
                !rtv.Texture2D.MipSlice && !rtv.Texture2D.PlaneSlice),'r'));
    }
}
void trace_op(ID3D12GraphicsCommandList* l,const na::observe::ShaderCall& call,bool cache=false){
    const bool compute=call.kind==na::observe::ShaderKind::Dispatch;
    const uint64_t vertices=compute||call.indirect?0:uint64_t(call.args[0])*uint64_t((std::max)(call.args[1],int64_t(1)));
    bool scene=false,placed=false;
    // A window of the game's-own-TAA observer looks closely only at the draws that can be a pass over the screen, and
    // tells a run of all others by its first one (core DrawRun): most of a frame's draws cost one short look-up here.
    const bool window=!cache&&g_trace.taa_only.load(std::memory_order_relaxed);
    if(window){
        na::observe::DrawPlace d;
        if(!compute&&na::observe::ListDrawPlace(l,d)&&d.list&&d.rt){
            const auto take=t_trace_run.Draw({g_trace.taa_window.load(std::memory_order_relaxed),uint64_t(d.list),d.recording,uint64_t(d.rt),uint64_t(d.ds),d.rt_count},
                                             na::taa::MayBePass(vertices,d.depth_test&&d.ds));
            if(take==na::taa::DrawRun::Take::Skip)return;
            placed=true;
            scene=take==na::taa::DrawRun::Take::Target;
        }else t_trace_run.End();
    }
    const auto key=std::make_pair(uint64_t(na::observe::IdOf(l)),na::observe::ListRecording(l));
    const auto keep=[&](TraceOp&& t){
        t.list=key.first;t.recording=key.second;t.vertices=vertices;t.scene=scene;
        if(!cache){trace_append(l,std::move(t));return;}
        if(!key.first||!key.second)return;
        std::lock_guard<std::mutex> lock(g_trace.m);
        // Every write to a presented buffer, in recording order (a later write to
        // the same target must not be dropped: it is the one that reaches the screen).
        auto& c=g_trace.present_cache;
        if(c.size()>=64)c.pop_front();
        c.emplace_back(key,std::move(t));
    };
    na::observe::NativeOperation op;const char* why=nullptr;
    if(!na::observe::ListNativeOperation(l,compute,op,&why,true)){
        TraceOp t;t.why=why;
        if(compute){
            // Its targets are unknown (bindless): kept with no outputs, so a frame
            // whose presented image has no traced writer can name these dispatches.
            if(cache)return;
            t.compute=true;t.inferred=true;t.direct=l->GetType()==D3D12_COMMAND_LIST_TYPE_DIRECT;
            t.pso=na::observe::ListPipelineId(l);
            t.gx=uint32_t(call.args[0]);t.gy=uint32_t(call.args[1]);t.gz=uint32_t(call.args[2]);
            trace_note_inferred(why,false);
            keep(std::move(t));
            return;
        }
        if(!trace_inferred(l,t))return;
        const bool present=trace_is_presented(t.out[0].id);
        if(cache&&!present)return;
        trace_note_inferred(why,present);
        keep(std::move(t));
        return;
    }
    TraceOp t;t.compute=compute;t.pso=op.pipeline_id;t.reflected=op.reflection_complete;t.heap_indexing=op.heap_indexing;
    if(compute)t.last_draw_rt=na::observe::ListLastDrawTarget(l);
    t.direct=l->GetType()==D3D12_COMMAND_LIST_TYPE_DIRECT;
    t.descriptor_slots=static_cast<uint32_t>(op.descriptors.size());
    if(compute){t.gx=uint32_t(call.args[0]);t.gy=uint32_t(call.args[1]);t.gz=uint32_t(call.args[2]);}
    else{
        if(!op.viewports.empty()){t.vw=uint32_t(op.viewports[0].Width);t.vh=uint32_t(op.viewports[0].Height);}
        na::observe::DrawInfo d;if(na::observe::ListDrawState(l,d)){t.blend=d.blend_mask!=0&&d.blend_mask!=NA_UNKNOWN_U32;t.depth=d.depth_enable==1;}
        t.preserves=t.blend || t.depth || op.viewports.size()!=1 || op.scissors.size()!=1 ||
            op.viewports[0].TopLeftX!=0.f || op.viewports[0].TopLeftY!=0.f ||
            op.scissors[0].left!=0 || op.scissors[0].top!=0 ||
            op.scissors[0].right<LONG(t.vw) || op.scissors[0].bottom<LONG(t.vh);
    }
    trace_fill_io(op,t);
    if (t.depth) t.paired_depth = op.depth.view.resource;
    if (!compute&&!placed) scene=!na::taa::MayBePass(vertices,t.paired_depth!=0);
    // Kept only inside the trace window (released at submission): a cached presenting op
    // lives for the whole run and must not retain the game's images (swap-chain resizes).
    if(!cache&&!op.tables.empty())t.snap=std::make_shared<na::observe::NativeOperation>(std::move(op));
    if(cache&&!std::any_of(t.out.begin(),t.out.end(),[](const TraceIo& o){return trace_is_presented(o.id);}))return;
    keep(std::move(t));
}
// Submission: the table descriptors are final now (the game must have written them before
// ExecuteCommandLists). A changed slot replaces the record-time binding; the record-time
// view is kept for the frame dump.
void trace_refresh(TraceOp& t){
    if(!t.snap)return;
    ++g_trace.late_tabled;
    const uint32_t changed=na::observe::RefreshNativeOperation(*t.snap);
    if(changed){
        t.in_rec=t.in;t.out_rec=t.out;
        trace_fill_io(*t.snap,t);
        t.late=changed;++g_trace.late_ops;g_trace.late_total.fetch_add(1,std::memory_order_relaxed);
    }
    t.snap.reset();
}
// Outside a trace window: snapshot only draws whose bound target is a presented buffer.
void trace_present_writer(ID3D12GraphicsCommandList* l,const na::observe::ShaderCall& call){
    if(call.kind==na::observe::ShaderKind::Dispatch||l->GetType()!=D3D12_COMMAND_LIST_TYPE_DIRECT)return;
    if(!g_trace.presented_ids[0].load(std::memory_order_relaxed))return;
    na_object_id rt=0,ds=0;
    if(!na::observe::ListCurrentTargets(l,&rt,&ds)||!trace_is_presented(rt))return;
    trace_op(l,call,true);
}
void trace_submit(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists)
{
    if (!g_trace.armed.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(g_trace.m);
    if (!g_trace.armed.load(std::memory_order_relaxed)) return;
    for (UINT i = 0; i < count; ++i) {
        if (!lists[i]) continue;
        const auto key=std::make_pair(uint64_t(na::observe::IdOf(lists[i])), na::observe::ListRecording(lists[i]));
        const auto it=g_trace.recs.find(key);
        if (it==g_trace.recs.end()) {
            // A recording made outside this window that writes a presented buffer.
            bool cached=false;
            for (const auto& c : g_trace.present_cache) {
                if (c.first!=key || g_trace.frame.size()>=kTraceOps) continue;
                g_trace.frame.push_back(c.second);
                g_trace.frame.back().queue=queue;
                trace_refresh(g_trace.frame.back());
                cached=true;
            }
            if (cached) { ++g_trace.cached_used; ++g_trace.traced_lists; continue; }
            ++g_trace.untraced;
            if (g_trace.untraced_lists.size()<6) {
                NativeTrace::Untraced u;u.id=key.first;u.recording=key.second;u.at=g_trace.frame.size();
                u.type=int(lists[i]->GetType());
                u.queue_type=queue?int(queue->GetDesc().Type):-1;
                g_trace.untraced_lists.push_back(u);
            }
            continue;
        }
        ++g_trace.traced_lists;
        for (auto& t : it->second) {
            if (g_trace.frame.size() >= kTraceOps) return;
            trace_refresh(t); // in place: the snapshot is released here, a second submission reuses the result
            g_trace.frame.push_back(t);
            g_trace.frame.back().queue=queue;
        }
    }
}
int trace_describe(char* out,size_t n,const TraceOp& t){
    int k=t.transfer?std::snprintf(out,n,"[copy"):
        t.compute?std::snprintf(out,n,"[cs pso=%llu g=%u,%u,%u",(unsigned long long)t.pso,t.gx,t.gy,t.gz)
                   :std::snprintf(out,n,"[draw pso=%llu vp=%ux%u%s%s",(unsigned long long)t.pso,t.vw,t.vh,t.blend?" blend":"",t.depth?" depth":"");
    if(k<0 || size_t(k)>=n)return 0;size_t used=size_t(k);
    const int detail=std::snprintf(out+used,n-used," %s/%u",t.reflected?"exact":"table",t.descriptor_slots);
    if(detail>0)used=(std::min)(n-1,used+size_t(detail));
    const auto list=[&](const char* tag,const std::vector<TraceIo>& v){
        for(size_t i=0;i<v.size()&&i<4&&used+48<n;++i){
            const int m=std::snprintf(out+used,n-used," %s%c#%llu=%ux%u/%u(%u)",tag,v[i].binding?v[i].binding:'-',(unsigned long long)v[i].id,v[i].w,v[i].h,v[i].fmt,v[i].vfmt);
            if(m>0)used+=size_t(m);
        }
        if(v.size()>4&&used+12<n){const int m=std::snprintf(out+used,n-used," %s+%zu",tag,v.size()-4);if(m>0)used+=size_t(m);}
    };
    list("out",t.out);list("in",t.in);
    if(used+2<n){out[used++]=']';out[used]=0;}
    return int(used);
}
// One rule for discovery (trace_analyze) and delivery (stretch), the team 6a48746:
// the unique whole render-size colour input, bound through one view format;
// every other 2D input is auxiliary unless it has the output size (p51016: SE5's upscale
// step pso 315 also reads 2048x1024 and 256x1536 lookup textures).
struct SceneInputPick { bool ok=false, found=false; size_t at=0, aux=0; const char* why=""; };
SceneInputPick pick_scene_input(const std::vector<TraceIo>& in, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh)
{
    SceneInputPick r;
    for (size_t k=0;k<in.size();++k) {
        const auto& v=in[k];
        if (v.w==rw && v.h==rh) {
            if (!v.whole) { r.found=true; r.why="a partial render-size view"; return r; }
            if (r.found) {
                const auto& f=in[r.at];
                if (f.id!=v.id) { r.why="two render-size inputs"; return r; }
                if (f.vfmt!=v.vfmt) { r.why="one render-size input through two view formats"; return r; }
                continue;
            }
            r.found=true; r.at=k;
        } else if (v.w==ow && v.h==oh) { r.why="an output-size input (a second picture)"; return r; }
        else ++r.aux;
    }
    if (!r.found) { r.why="no render-size input"; return r; }
    r.ok=true; r.why="";
    return r;
}
bool trace_same_color(uint32_t input, uint32_t output)
{
    return (output==DXGI_FORMAT_R8G8B8A8_UNORM &&
        (input==DXGI_FORMAT_R8G8B8A8_UNORM || input==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)) ||
        (input==DXGI_FORMAT_R16G16B16A16_FLOAT && output==input);
}

// One complete traced frame, written once when the scene is first reduced and again
// whenever the J2 capture is armed (F8): every op in submission order with its list,
// recording, queue, type, pipeline, viewport/groups, blend/depth/preserves, reflection
// state and every input/output (id, size, format, view, binding), plus the lists that
// had no traced op. %LOCALAPPDATA%\NeuralAlias\captures\framedump-p<pid>\frame-<n>.txt
// (copied by the package's Results action). Read-only diagnostic.
bool g_initial_frame_dump_attempted = false;
bool g_dump_armed_seen = false;
void trace_dump_frame(ID3D12CommandQueue* queue,uint64_t presented,const NativeExtent& e,uint64_t frame_no)
{
    const auto& ops = g_trace.frame;
    uint64_t budget = 16 * 1024 + 128 * g_trace.untraced_lists.size();
    for (const auto& op : ops) {
        budget += 512 + 80 * (op.in.size() + op.out.size());
        if (op.late) budget += 80 * (op.in_rec.size() + op.out_rec.size());
        if (op.why) budget += std::strlen(op.why);
    }
    wchar_t base[MAX_PATH]{};
    if(!GetEnvironmentVariableW(L"LOCALAPPDATA",base,MAX_PATH))return;
    wchar_t dir[MAX_PATH]{};
    swprintf_s(dir,L"%s\\NeuralAlias\\captures\\framedump-p%lu",base,GetCurrentProcessId());
    wchar_t mid[MAX_PATH]{};swprintf_s(mid,L"%s\\NeuralAlias",base);CreateDirectoryW(mid,nullptr);
    swprintf_s(mid,L"%s\\NeuralAlias\\captures",base);CreateDirectoryW(mid,nullptr);
    const na::capture::CaptureWriteGuard guard(dir, budget, na::capture::CaptureWriteMode::TryOnly);
    if (!guard) return;
    CreateDirectoryW(dir,nullptr);
    wchar_t path[MAX_PATH]{};swprintf_s(path,L"%s\\frame-%llu.txt",dir,(unsigned long long)frame_no);
    FILE* fp=nullptr;if(_wfopen_s(&fp,path,L"wb")||!fp)return;
    std::fprintf(fp,"frame=%llu presented=#%llu queue=%p scene=%ux%u output=%ux%u ops=%zu traced_lists=%u untraced=%u late_ops=%u tabled_ops=%u\r\n",
        (unsigned long long)frame_no,(unsigned long long)presented,(void*)queue,e.rw,e.rh,e.ow,e.oh,ops.size(),g_trace.traced_lists,g_trace.untraced,
        g_trace.late_ops,g_trace.late_tabled);
    for(const auto& u:g_trace.untraced_lists)
        std::fprintf(fp,"untraced_list list=%llu rec=%llu type=%d queue_type=%d at=%zu\r\n",(unsigned long long)u.id,(unsigned long long)u.recording,u.type,u.queue_type,u.at);
    const auto io=[&](const char* tag,const std::vector<TraceIo>& v){
        for(const auto& x:v)std::fprintf(fp," %s%c#%llu=%ux%u/%u(%u)%s",tag,x.binding?x.binding:'-',(unsigned long long)x.id,x.w,x.h,x.fmt,x.vfmt,x.whole?"":"[part]");
    };
    for(size_t i=0;i<ops.size();++i){
        const auto& op=ops[i];
        std::fprintf(fp,"%zu list=%llu rec=%llu q=%s %s pso=%llu",i,(unsigned long long)op.list,(unsigned long long)op.recording,op.queue==queue?"present":"other",
            op.transfer?"copy":op.compute?"cs":op.pso?"draw":"clear",(unsigned long long)op.pso);
        if(op.compute)std::fprintf(fp," g=%u,%u,%u",op.gx,op.gy,op.gz);else if(op.pso)std::fprintf(fp," vp=%ux%u",op.vw,op.vh);
        std::fprintf(fp,"%s%s%s%s%s%s",op.blend?" blend":"",op.depth?" depth":"",op.preserves?" preserves":"",op.reflected?" reflected":" table",
            op.inferred?" inferred":"",op.heap_indexing?" heap_indexing":"");
        if(op.why)std::fprintf(fp," why=\"%s\"",op.why);
        io("out",op.out);io("in",op.in);
        std::fprintf(fp,"%s",op.out.end()!=std::find_if(op.out.begin(),op.out.end(),[&](const TraceIo& x){return x.id==presented;})?" <PRESENTED>":"");
        // Descriptors written by the game after this op was recorded: what the record-time
        // snapshot showed (the bindings above are the submission-time ones).
        if(op.late){std::fprintf(fp," late=%u record_time:[",op.late);io("out",op.out_rec);io("in",op.in_rec);std::fprintf(fp," ]");}
        std::fprintf(fp,"\r\n");
    }
    std::fclose(fp);
    na::eventlog::Emit("native_trace","frame dump written: frame=%llu ops=%zu (captures\\framedump-p%lu\\frame-%llu.txt)",
        (unsigned long long)frame_no,ops.size(),GetCurrentProcessId(),(unsigned long long)frame_no);
}
void trace_analyze(ID3D12CommandQueue* queue, uint64_t presented, bool sdr_present)
{
    NativeExtent e;
    { std::lock_guard<std::mutex> lock(g_up_m); e=g_native_extent; }
    if (g_trace.native_resolution) e = g_trace.discovery_extent;
    {   // Frame dump: the first trace of the session, and once per armed J2 capture (F8).
        const bool armed=na::capture::j2::Armed();
        if (!g_initial_frame_dump_attempted || (armed && !g_dump_armed_seen)) {
            g_initial_frame_dump_attempted = true;
            trace_dump_frame(queue, presented, e, g_trace.presents);
        }
        g_dump_armed_seen=armed;
    }
    uint64_t depth=0, scene=0;
    if (g_trace.native_resolution) na::observe::GetScreenSelection(&depth, &scene);
    else na::observe::GetLiveSelection(&depth, &scene);
    const auto& ops=g_trace.frame;
    auto* result=g_trace.result;
    const size_t capacity=sizeof g_trace.result;
    size_t used=0;
    const auto add=[&](const char* format,auto... args) {
        if (used+1>=capacity) return;
        const int n=std::snprintf(result+used,capacity-used,format,args...);
        if (n>0) used=(std::min)(capacity-1,used+size_t(n));
    };
    add("ops=%zu lists=%u untraced=%u scene=%ux%u output=%ux%u presented=%llu late=%u/%u late_total=%llu",
        ops.size(),g_trace.traced_lists,g_trace.untraced,e.rw,e.rh,e.ow,e.oh,
        static_cast<unsigned long long>(presented),g_trace.late_ops,g_trace.late_tabled,
        static_cast<unsigned long long>(g_trace.late_total.load(std::memory_order_relaxed)));
    // type 0 direct, 2 compute, 3 copy; at = ops of the frame submitted before it.
    if (!g_trace.untraced_lists.empty()) {
        add(" untraced_lists=[");
        for (const auto& u : g_trace.untraced_lists)
            add(" list=%llu rec=%llu type=%d queue=%d at=%zu", (unsigned long long)u.id, (unsigned long long)u.recording,
                u.type, u.queue_type, u.at);
        add(" ]");
    }

    // Index writers in actual submission order. Every lookup asks for the
    // resource contents that existed immediately before the consuming op.
    std::unordered_map<uint64_t,std::vector<size_t>> writers;
    uint32_t presented_other_queue=0;
    for (size_t i=0;i<ops.size();++i) {
        if (ops[i].queue!=queue) {
            // The team: check queue identity. Ordering against another queue is not
            // known here, so such a writer is reported, never followed.
            for (const auto& out:ops[i].out) if (out.id==presented) ++presented_other_queue;
            continue;
        }
        for (const auto& out:ops[i].out)
            if (out.id && (out.binding!='u' || ops[i].reflected)) writers[out.id].push_back(i);
    }
    if (presented_other_queue) { ++g_trace.other_queue; add(" presented_writer_other_queue=%u",presented_other_queue); }
    const auto writer=[&](uint64_t id,size_t before) -> size_t {
        const auto found=writers.find(id);
        if (found==writers.end()) return ops.size();
        const auto& history=found->second;
        const auto at=std::lower_bound(history.begin(),history.end(),before);
        return at==history.begin() ? ops.size() : *std::prev(at);
    };
    if (g_trace.native_resolution) {
        // VARIANT: placement/native-screen-verified
        NativeCrossing next;
        // A full-size texture alone could be the HUD, reflection, or a spare branch.
        // Offer only actual readers of the selected, depth-paired scene after its
        // final write. Ask the existing screen probe which consumer survives.
        const auto scene_writer = writer(scene, ops.size());
        const bool screen_region = e.rw != e.ow || e.rh != e.oh;
        const bool inspect_lighting = !screen_region && g_trace.find_lighting &&
            !g_trace.lighting_pso.load(std::memory_order_relaxed);
        if (g_trace.provisional.light_peer && inspect_lighting &&
            g_trace.presents - g_trace.lighting_probe_at <= 240) return; // finish the current screen challenge first
        if (scene_writer < ops.size() && depth && ops[scene_writer].paired_depth == depth &&
            (!g_trace.learned.pso || inspect_lighting)) {
            for (size_t i = scene_writer + 1; i < ops.size(); ++i) {
                const auto& op = ops[i];
                if (op.queue != queue || !op.direct || !op.pso || !op.reflected || op.inferred ||
                    op.heap_indexing || op.late || op.depth || op.blend || op.out.size() != 1)
                    continue;
                const auto& out = op.out.front();
                const bool output_extent = (out.w == e.ow && out.h == e.oh) ||
                    (screen_region && out.w == e.rw && out.h == e.rh);
                if (!out.whole || out.id == scene || !output_extent ||
                    writer(out.id, ops.size()) != i ||
                    (op.compute ? (op.uavs != 1 || !op.gx || !op.gy || op.gz != 1) : out.binding != 'r'))
                    continue;
                const auto pick = pick_scene_input(op.in, e.rw, e.rh, e.ow, e.oh);
                if (!pick.ok) continue;
                const auto& in = op.in[pick.at];
                if (!trace_same_color(in.vfmt, out.vfmt)) continue;
                const auto has_gap = [&](size_t first, size_t last) {
                    return std::any_of(g_trace.untraced_lists.begin(), g_trace.untraced_lists.end(),
                        [&](const NativeTrace::Untraced& list) { return list.at > first && list.at <= last; });
                };
                const uint64_t peer = inspect_lighting ? na::j2::LightingPeer(ops, i, scene, depth, in, writer, has_gap) : 0;
                if (!peer && (in.id != scene || g_trace.learned.pso)) continue;
                if (peer && std::any_of(ops.begin(), ops.begin() + i, [&](const TraceOp& earlier) {
                    return earlier.pso == op.pso && earlier.queue == queue &&
                        std::any_of(earlier.out.begin(), earlier.out.end(), [&](const TraceIo& view) { return view.id == out.id; }) &&
                        std::any_of(earlier.in.begin(), earlier.in.end(), [&](const TraceIo& view) { return view.id == in.id; });
                })) continue;
                NativeCrossing c{op.pso, in.id, out.id, scene, e.rw, e.rh, e.ow, e.oh,
                                 in.vfmt, out.vfmt, op.gx, op.gy, op.gz};
                c.native_depth = depth;
                c.light_peer = peer;
                if (g_trace.CoolingDown(c, GetTickCount64()) || (peer && g_trace.ProvedLighting(c))) continue;
                if (!(g_trace.provisional == c)) ++g_trace.provisionals;
                next = c;
                add(" dlaa_screen_candidate=%llu input=%llu output=%llu",
                    (unsigned long long)c.pso, (unsigned long long)c.input, (unsigned long long)c.output);
                break;
            }
        }
        g_trace.provisional = next;
        g_trace.lighting_probe_at = next.light_peer ? g_trace.presents : 0;
        g_trace.provisional_pso.store(next.pso, std::memory_order_release);
        add(" dlaa_screen_learned=%llu refuted=%llu", (unsigned long long)g_trace.learned.pso,
            (unsigned long long)g_trace.refutations);
        add(" lighting_reader=%llu", (unsigned long long)g_trace.lighting_pso.load(std::memory_order_relaxed));
        return;
    }
    const auto traces_scene=[&](uint64_t id,size_t before) {
        std::vector<std::pair<uint64_t,size_t>> pending{{id,before}};
        std::vector<size_t> visited;
        while (!pending.empty() && visited.size()<128) {
            const auto next=pending.back();
            pending.pop_back();
            // The scene itself is the goal even when it was written outside the
            // traced ops (its producer list may precede the trace window).
            if (scene && next.first==scene) return true;
            const size_t index=writer(next.first,next.second);
            if (index==ops.size() || std::find(visited.begin(),visited.end(),index)!=visited.end()) continue;
            visited.push_back(index);
            const auto& op=ops[index];
            if (op.reflected || op.transfer) for (const auto& in:op.in)
                if (in.whole && in.w==e.rw && in.h==e.rh) pending.emplace_back(in.id,index);
            // A blending or partial draw keeps the earlier contents of its target
            // (p49436: #13960 is last written by blend pso 452): follow that version too.
            if (op.preserves && std::any_of(op.out.begin(),op.out.end(),[&](const TraceIo& o){
                    return o.id==next.first && o.binding=='r';}))
                pending.emplace_back(next.first,index);
        }
        return false;
    };

    // read_vfmt/reader: the view format and pipeline through which the nearest
    // resolved downstream shader op read this image (0 = presented itself).
    struct Edge { uint64_t id; size_t before; bool srgb; uint32_t read_vfmt=0; uint64_t reader=0; uint32_t written_vfmt=0; uint64_t reader_list=0, reader_recording=0; };
    std::vector<Edge> pending{{presented,ops.size(),false}};
    std::vector<std::pair<uint64_t,size_t>> visited;
    NativeCrossing candidate;
    bool ambiguous=false, unresolved=false;
    uint32_t partial_lookpast=0;
    uint32_t overlays=0;
    while (!pending.empty() && visited.size()<4096) {
        const Edge edge=pending.back();
        pending.pop_back();
        const size_t index=writer(edge.id,edge.before);
        const auto version=std::make_pair(edge.id,index);
        if (index>=ops.size() && edge.id==presented && edge.before==ops.size()) {
            unresolved=true;
            add(" presented_writer=none");
            continue;
        }
        if (index>=ops.size() || std::find(visited.begin(),visited.end(),version)!=visited.end()) continue;
        visited.push_back(version);
        const auto& op=ops[index];
        const auto output=std::find_if(op.out.begin(),op.out.end(),[&](const TraceIo& v){return v.id==edge.id;});
        if (output==op.out.end() || !output->whole || output->w!=e.ow || output->h!=e.oh) continue;
        if (output->binding=='r' && op.preserves) {
            ++overlays;
            pending.push_back({edge.id,index,edge.srgb,edge.read_vfmt,edge.reader,edge.written_vfmt,
                               edge.reader_list,edge.reader_recording});
            continue;
        }
        // Exactly one whole render-size input; any other input must be smaller than
        // the render size on both axes (p49436 frame 13888: pso 556 also reads
        // #13990 1146x480/10 on some frames). Its contribution is overwritten by
        // the DLSS image on those frames; counted as aux so a run can judge it.
        const auto pick=pick_scene_input(op.in,e.rw,e.rh,e.ow,e.oh);
        const size_t aux_inputs=pick.aux;
        // Render-size -> output-size step: a dispatch (one UAV), or a draw whose single
        // output is an output-size UAV, or a render target it overwrites (no blend).
        // f1d0594 run: SE5's canvas base is written by draws (pso 660/799, UAV).
        const bool crossing_shape=op.direct && op.reflected && op.out.size()==1 &&
            (op.compute ? (op.uavs==1 && op.gx && op.gy && op.gz==1) : (output->binding=='u' || (output->binding=='r' && !op.blend)));
        if (crossing_shape && !pick.ok && pick.found) add(" crossing_rejected=\"%s\"",pick.why);
        if (crossing_shape && pick.ok) {
            const auto& in=op.in[pick.at];
            {
                char detail[380]{};
                trace_describe(detail,sizeof detail,op);
                add(" crossing=%s",detail);
                if (aux_inputs) { ++g_trace.crossing_aux; add(" crossing_aux=%zu",aux_inputs); }
                // Handoff typing (the team 6a48746: equal UNORM views alone only give the
                // storage format). Accepted for an 8-bit UNORM resample only when the
                // traced shader op that consumes this output reads it as 8-bit UNORM
                // (or _SRGB) and itself writes a non-8-bit image (the conversion to
                // the FP16 swap chain): the 8-bit image is then the game's display
                // picture, decoded by that op. The transfer function is proven only
                // for an _SRGB read; otherwise it is shader-defined, logged as such,
                // and settled by the run's presented-pixel check.
                const bool unorm_handoff=in.vfmt==DXGI_FORMAT_R8G8B8A8_UNORM && output->vfmt==DXGI_FORMAT_R8G8B8A8_UNORM &&
                    edge.reader && (edge.read_vfmt==DXGI_FORMAT_R8G8B8A8_UNORM || edge.read_vfmt==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) &&
                    edge.written_vfmt && edge.written_vfmt!=DXGI_FORMAT_R8G8B8A8_UNORM && edge.written_vfmt!=DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                if (edge.reader)
                    add(" handoff=[reader=%llu read=%u writes=%u transfer=%s]",(unsigned long long)edge.reader,edge.read_vfmt,edge.written_vfmt,
                        edge.read_vfmt==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB?"srgb_view":"shader_defined");
                const bool encoded=output->vfmt==DXGI_FORMAT_R16G16B16A16_FLOAT ||
                    in.vfmt==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || edge.srgb || sdr_present || unorm_handoff;
                if (encoded && trace_same_color(in.vfmt,output->vfmt) && traces_scene(in.id,index)) {
                    NativeCrossing next{op.pso,in.id,output->id,scene,e.rw,e.rh,e.ow,e.oh,
                                              in.vfmt,output->vfmt,op.gx,op.gy,op.gz,
                                              edge.reader_list && edge.reader_recording &&
                                              (edge.reader_list!=op.list || edge.reader_recording!=op.recording),
                                              op.compute && op.last_draw_rt==in.id};
                    next.input_param=in.param;next.input_offset=in.offset;
                    add(" input_binding=%u/%u",next.input_param,next.input_offset);
                    add(" input_last_draw=%u reader_separate=%u",unsigned(next.input_is_last_draw),unsigned(next.separate_reader));
                    if (candidate.pso && !(candidate==next)) ambiguous=true;
                    else candidate=next;
                } else add(" rejected=colour_or_scene_lineage");
                continue;
            }
        }
        // A writer whose inputs could not be resolved (6a48746): never walk
        // through it, nor past it to an earlier writer (it overwrote that one).
        // Name it with its unresolved binding and its leads, and stop this branch.
        if (op.inferred) {
            ++g_trace.via_inferred;
            unresolved=true;
            add(" unresolved_writer=[list=%llu rec=%llu pso=%llu out#%llu why=\"%s\" leads=",
                (unsigned long long)op.list,(unsigned long long)op.recording,(unsigned long long)op.pso,
                (unsigned long long)edge.id,op.why?op.why:"unknown");
            for (size_t k=0;k<op.in.size()&&k<4;++k) add("%s#%llu",k?",":"",(unsigned long long)op.in[k].id);
            add("]");
            continue;
        }
        // A composite can read the scene and a separate full-size HUD. Follow
        // both branches and require one unambiguous crossing from the scene.
        // A no-blend draw onto an output-size image that reads no output-size image.
        // f1d0594/de8f0b3 runs: SE5's pso 785 draws many full-viewport, no-blend quads onto
        // the back buffer per frame (1x1, 128x128 ... inputs); only one of them reads the
        // 3440x1440 canvas. Its geometry may not cover the image, so it is looked past to
        // the earlier writer. A shader that indexes the descriptor heap directly (SM 6.6)
        // can read anything: its input is unseen and the frame is unresolved.
        if (!op.transfer && op.pso && op.reflected && !op.compute && !op.preserves && output->binding=='r' &&
            (op.heap_indexing || std::none_of(op.in.begin(),op.in.end(),[&](const TraceIo& v){return v.whole && v.w==e.ow && v.h==e.oh;}))) {
            if (op.heap_indexing) {
                unresolved=true;
                add(" presented_input_unseen=[list=%llu rec=%llu pso=%llu why=\"descriptor-heap indexing\"]",(unsigned long long)op.list,
                    (unsigned long long)op.recording,(unsigned long long)op.pso);
                continue;
            }
            ++partial_lookpast;
            pending.push_back({edge.id,index,edge.srgb,edge.read_vfmt,edge.reader,edge.written_vfmt,edge.reader_list,edge.reader_recording});
            continue;
        }
        // A full clear: a known overwrite with no inputs, so this branch ends here.
        if (!op.transfer && !op.pso && !op.compute && op.in.empty()) continue;
        if (!op.transfer && (!op.pso || !op.reflected)) {
            // Its used inputs are not known (no complete reflection): name it.
            unresolved=true;
            add(" unresolved_writer=[list=%llu rec=%llu pso=%llu out#%llu why=\"shader reflection incomplete\"]",
                (unsigned long long)op.list,(unsigned long long)op.recording,(unsigned long long)op.pso,(unsigned long long)edge.id);
            continue;
        }
        for (const auto& in:op.in)
            if (in.whole && in.w==e.ow && in.h==e.oh)
                pending.push_back({in.id,index,edge.srgb || in.vfmt==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
                                   op.transfer?edge.read_vfmt:in.vfmt,op.transfer?edge.reader:op.pso,
                                   op.transfer?edge.written_vfmt:output->vfmt,op.list,op.recording});
    }
    if (partial_lookpast) add(" partial_lookpast=%u",partial_lookpast);
    if (!candidate.pso && !ambiguous && partial_lookpast) {
        // Only quads that read no full-size picture were found on the presented image:
        // its real picture input is unseen, so the screen-marker fallback runs.
        unresolved=true;
        add(" presented_input_unseen=[why=\"the screen draws read no full-size picture\"]");
    }
    if (ambiguous || unresolved || !pending.empty()) {
        // An unresolved writer on any branch means the crossing may not reach the
        // screen: no candidate from this trace (a learned crossing is kept until
        // a complete trace contradicts it).
        if (ambiguous || !pending.empty()) g_trace.learned={};
        candidate={};
        add(" rejected=%s",ambiguous?"ambiguous":unresolved?"unresolved_writer":"incomplete");
        if (unresolved && !ambiguous && !g_trace.learned.pso) {
            // The presenting pass cannot be read. Name the unreadable dispatches,
            // then offer this frame's render->full crossings (each the last
            // version of its output) one at a time as PROVISIONAL: the screen
            // probe confirms or refutes them before any DLSS goes there.
            unsigned named=0;
            for (const auto& op:ops) if (op.inferred && op.compute && op.queue==queue && named<3) {
                ++named;
                add(" unreadable_dispatch=[list=%llu rec=%llu pso=%llu g=%u,%u,%u why=\"%s\"]",(unsigned long long)op.list,(unsigned long long)op.recording,
                    (unsigned long long)op.pso,op.gx,op.gy,op.gz,op.why?op.why:"unknown");
            }
            std::vector<NativeCrossing> cands;
            for (size_t i=0;i<ops.size();++i) {
                const auto& op=ops[i];
                if (op.queue!=queue || !op.direct || !op.reflected || op.inferred || op.out.size()!=1) continue;
                const auto& o=op.out[0];
                if (op.compute ? (op.uavs!=1 || !op.gx || !op.gy || op.gz!=1) : !(o.binding=='u' || (o.binding=='r' && !op.blend))) continue;
                if (!o.whole || o.w!=e.ow || o.h!=e.oh) continue;
                const auto pk=pick_scene_input(op.in,e.rw,e.rh,e.ow,e.oh);
                if (!pk.ok) continue;
                const auto& in=op.in[pk.at];
                if (!trace_same_color(in.vfmt,o.vfmt)) continue;
                // Last version of its output: no later full overwrite in this frame
                // (preserving draws, such as HUD blends, are looked past).
                size_t w=writer(o.id,ops.size());
                while (w<ops.size() && w!=i) {
                    const auto& wo=ops[w];
                    const bool keeps=wo.preserves && std::any_of(wo.out.begin(),wo.out.end(),[&](const TraceIo& x){return x.id==o.id && x.binding=='r';});
                    if (!keeps) break;
                    w=writer(o.id,w);
                }
                if (w!=i || !traces_scene(in.id,i)) continue;
                const NativeCrossing c{op.pso,in.id,o.id,scene,e.rw,e.rh,e.ow,e.oh,in.vfmt,o.vfmt,op.gx,op.gy,op.gz,true}; // reader unreadable: treated as a separate list (the splice checks the tail)
                if (g_trace.CoolingDown(c, GetTickCount64())) continue;
                if (std::find(cands.begin(),cands.end(),c)!=cands.end()) continue;
                cands.push_back(c);
            }
            add(" provisional_candidates=%zu refuted=%zu",cands.size(),g_trace.refuted.size());
            for (size_t k=0;k<cands.size()&&k<4;++k)
                add(" cand=[%s pso=%llu in#%llu out#%llu]",cands[k].gx?"cs":"draw",(unsigned long long)cands[k].pso,(unsigned long long)cands[k].input,(unsigned long long)cands[k].output);
            if (cands.empty()) { g_trace.provisional={}; }
            else if (std::find(cands.begin(),cands.end(),g_trace.provisional)==cands.end()) { g_trace.provisional=cands[0]; ++g_trace.provisionals; }
            if (g_trace.provisional.pso)
                add(" provisional=[pso=%llu in#%llu out#%llu views %u/%u]",(unsigned long long)g_trace.provisional.pso,(unsigned long long)g_trace.provisional.input,
                    (unsigned long long)g_trace.provisional.output,g_trace.provisional.in_view,g_trace.provisional.out_view);
            g_trace.provisional_pso.store(g_trace.provisional.pso,std::memory_order_release);
        }
    } else if (candidate.pso) {
        // The team 480af25: learning needs two successive traces with the exact same
        // crossing; report when they differ (and in what), so a route with
        // alternating variants is visible instead of silently never learned.
        if (g_trace.previous.pso && !(candidate==g_trace.previous)) {
            ++g_trace.variant_changes;
            const auto& p=g_trace.previous;
            add(" variant_change=[pso %llu->%llu in %llu->%llu out %llu->%llu groups %u,%u->%u,%u views %u/%u->%u/%u]",
                (unsigned long long)p.pso,(unsigned long long)candidate.pso,(unsigned long long)p.input,(unsigned long long)candidate.input,
                (unsigned long long)p.output,(unsigned long long)candidate.output,p.gx,p.gy,candidate.gx,candidate.gy,
                p.in_view,p.out_view,candidate.in_view,candidate.out_view);
        }
        // Learned when two successive traces show the same step; an input-only variant of
        // the learned step keeps it and is remembered as another input (p27252: dropping the
        // route on 556's alternating input left learned=0 between traces).
        if (candidate.same_step(g_trace.previous)) {
            g_trace.learned=candidate;
            g_trace.learned.input_is_last_draw=candidate.input_is_last_draw&&g_trace.previous.input_is_last_draw;
            g_trace.note_input(g_trace.previous.input);g_trace.note_input(candidate.input);
        }
        else if (!candidate.same_step(g_trace.learned)) { g_trace.learned={}; g_trace.learned_inputs.clear(); }
        else g_trace.note_input(candidate.input);
    } else if (g_trace.learned.pso && !g_trace.untraced) {
        // A complete trace (no ambiguity, no unresolved writer, every list traced)
        // with no crossing is a definitive negative for the learned route
        // (overwritten, or the picture no longer comes from it): stop delivering into it.
        ++g_trace.invalidated;
        add(" invalidated_learned=%llu",(unsigned long long)g_trace.learned.pso);
        g_trace.learned={};g_trace.learned_inputs.clear();
    }
    g_trace.previous=candidate;    g_trace.learned_pso.store(g_trace.learned.pso,std::memory_order_release);
    add(" overlays=%u learned=%llu",overlays,static_cast<unsigned long long>(g_trace.learned.pso));
    add(" inferred=%llu inferred_present=%llu cached=%llu unresolved_stops=%llu aux=%llu other_queue=%llu invalidations=%llu variant_changes=%llu provisionals=%llu verified=%llu refutations=%llu inferred_reason=\"%s\"",
        (unsigned long long)g_trace.inferred,(unsigned long long)g_trace.inferred_present,(unsigned long long)g_trace.cached_used,
        (unsigned long long)g_trace.via_inferred,(unsigned long long)g_trace.crossing_aux,(unsigned long long)g_trace.other_queue,
        (unsigned long long)g_trace.invalidated,(unsigned long long)g_trace.variant_changes,
        (unsigned long long)g_trace.provisionals,(unsigned long long)g_trace.verified,(unsigned long long)g_trace.refutations,g_trace.inferred_reason);
    if (!candidate.pso) {
        add(" waiting_for_presented_scene_chain");
        // Preserve the downstream diagnostic, with compute candidates first
        // so a long run of HUD draws cannot crowd out the relevant evidence.
        unsigned listed=0;
        for (size_t i=0;i<ops.size()&&listed<4;++i) {
            const auto& op=ops[i];
            if (!op.compute || op.queue!=queue) continue;
            const auto source=std::find_if(op.in.begin(),op.in.end(),[&](const TraceIo& v){
                return v.whole&&v.w==e.rw&&v.h==e.rh;
            });
            const auto target=std::find_if(op.out.begin(),op.out.end(),[&](const TraceIo& v){
                return v.whole&&v.w==e.ow&&v.h==e.oh;
            });
            if (source==op.in.end()||target==op.out.end()||!trace_same_color(source->vfmt,target->vfmt)) continue;
            ++listed;
            char text[380]{};
            trace_describe(text,sizeof text,op);
            add(" candidate@%zu=%s",i,text);
            const size_t upstream=writer(source->id,i);
            if (upstream<ops.size()) {
                trace_describe(text,sizeof text,ops[upstream]);
                add(" input_from=%s",text);
            }
            for (size_t j=i+1;j<ops.size();++j) {
                const auto& next=ops[j];
                if (next.queue!=queue) continue;
                const auto matches=[&](const TraceIo& v){return v.id==target->id;};
                const bool read=std::any_of(next.in.begin(),next.in.end(),matches);
                const bool write=std::any_of(next.out.begin(),next.out.end(),matches);
                if (!read&&!write) continue;
                trace_describe(text,sizeof text,next);
                add(" %s@%zu=%s",read?"read_by":"written_by",j,text);
                break;
            }
        }
    }
}
void native_refusal_locked(const char* why){
    if(!why||!*why)return;
    for(uint32_t i=0;i<g_nb.refusal_kinds;++i)if(std::strncmp(g_nb.refusals[i].why,why,sizeof g_nb.refusals[i].why-1)==0){++g_nb.refusals[i].n;return;}
    if(g_nb.refusal_kinds<24){auto& r=g_nb.refusals[g_nb.refusal_kinds++];std::snprintf(r.why,sizeof r.why,"%s",why);r.n=1;}
}
void native_reject(std::atomic<uint64_t>& counter,const char* why){
    counter.fetch_add(1,std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_nb.m);std::snprintf(g_nb.reason,sizeof g_nb.reason,"%s",why);
    native_refusal_locked(why);
}
// A native delivery reached the game's submission (the team bafa40a 5c/5d).
void native_delivery_submitted(bool producer_order,const char* refusal,uint32_t later_writes,uint64_t frame){
    std::lock_guard<std::mutex> lock(g_nb.m);
    if(!producer_order){++g_nb.order_refused;native_refusal_locked(refusal);g_nb.streak=0;return;}
    if(later_writes)++g_nb.later_written; // HUD overlays or an overwrite: the run's pixel check decides
    ++g_nb.delivered;
    if(!g_nb.first_delivery_frame)g_nb.first_delivery_frame=frame;
    g_nb.streak=g_nb.last_delivery_frame+1==frame?g_nb.streak+1:1;
    g_nb.best_streak=(std::max)(g_nb.best_streak,g_nb.streak);
    g_nb.last_delivery_frame=frame;
}

// Screen probe (the team 6a48746 item 4, abe775d point 3). Diagnostic sessions of 8
// frames: one texel at each of three points of an image in the game's own target
// alternates dark/bright per frame; at Present the same texels of the presented
// image are read back (unhooked copy, own fence) and paired by submitted frame. A
// point "follows" when the presented luma steps with the marker. Verdict from
// paired frames only: confirmed (>= 2 points follow or invert on >= 75% of steps),
// replaced (no point moves), else unresolved (HUD over the points, no pairing).
// Two uses:
//  * verify: a PROVISIONAL crossing (the presenting pass could not be read, for
//    example SE5's bindless final dispatch) is marked on the game's own image,
//    BEFORE any DLSS goes there; it is learned only when the screen follows;
//  * delivery: the first sustained delivery (30 frames) or an armed J2 capture.
struct DeliveryProbe {
    static constexpr UINT kLayouts = 4, kPoints = 3;
    static constexpr UINT64 kStride = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    std::mutex m;
    std::array<na::screen_marker::Vote, kLayouts> votes{};
    UINT proved_layout = 0;
    uint32_t remaining=0;uint64_t sessions=0;bool auto_done=false;
    bool verify=false;NativeCrossing target;uint32_t verify_attempts=0;
    uint64_t last_verify_visit=0;
    int outcome=0;NativeCrossing outcome_target; // for the trace, applied outside this lock
    uint32_t expect_w=0,expect_h=0;
    ComPtr<ID3D12DescriptorHeap> gpu,cpu,rtv;uint32_t next_desc=0;
    std::array<na::nr::native::RecordingLease, 16> descriptor_uses;
    struct Mark{uint64_t frame=0;uint32_t value=0;bool submitted=false;na::nr::native::RecordingLease lease;};
    std::deque<Mark> marks;
    struct Slot{ComPtr<ID3D12CommandAllocator> alloc;ComPtr<ID3D12GraphicsCommandList> list;ComPtr<ID3D12Resource> rb;
        uint64_t fence=0, session=0;uint32_t value=0;uint64_t frame=0;DXGI_FORMAT format=DXGI_FORMAT_UNKNOWN;bool busy=false;
        const void* await_source=nullptr;uint64_t await_ordinal=0;bool rejected=false;UINT layouts=1;};
    Slot slots[6];ComPtr<ID3D12Fence> fence;uint64_t fence_next=1;
    std::atomic<bool> pending_result{false};
    struct Sample {
        uint32_t value=0;
        float luma[kLayouts][kPoints]{};
        uint64_t frame=0;
        UINT layouts=0;
    };
    std::vector<Sample> seq;
    uint64_t marked=0,paired=0,unpaired=0,size_mismatch=0,verified=0,refuted=0;
    char verdict[48]="none";
    void start(bool verifying){
        remaining=na::screen_marker::kSession;++sessions;seq.clear();marks.clear();verify=verifying;
        votes = {};
        proved_layout = 0;
        std::snprintf(verdict,sizeof verdict,"%s","running");
    }
};
DeliveryProbe& g_probe=*new DeliveryProbe;
// Writes this frame's marker texels into `dest` (UNORDERED_ACCESS) in `l`.
// verifying: the mark pairs once its recording was submitted (lease); a delivery
// mark pairs only when J2 confirmed that delivery at submission (probe_submitted).
bool probe_write_locked(ID3D12GraphicsCommandList* l,ID3D12Resource* dest,uint32_t view_format,uint64_t frame,bool verifying=false,bool render_target=false){
    auto& p=g_probe;
    if(!p.remaining||!dest||!g.device)return false;
    if (verifying && p.target.native_depth && std::any_of(p.marks.begin(), p.marks.end(),
        [frame](const auto& mark) { return mark.frame == frame; })) return false;
    const auto desc=dest->GetDesc();
    // A render-target output (a draw writing the full-size image as RT) is marked
    // with a rect clear of an RTV while it is in RENDER_TARGET state.
    if(!view_format)return false;
    if(render_target?!(desc.Flags&D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET):!(desc.Flags&D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))return false;
    if(render_target&&!p.rtv){
        D3D12_DESCRIPTOR_HEAP_DESC hr{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,16,D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};
        if(FAILED(g.device->CreateDescriptorHeap(&hr,IID_PPV_ARGS(&p.rtv))))return false;
    }
    if(!render_target && !p.gpu){
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,16,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
        if(FAILED(g.device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&p.gpu))))return false;
        hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if(FAILED(g.device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&p.cpu)))){p.gpu.Reset();return false;}
    }
    na::nr::native::RecordingLease lease;
    if(verifying){auto owner=std::make_shared<std::vector<ComPtr<ID3D12Resource>>>();owner->push_back(dest);lease=na::nr::native::RetainRecording(l,owner);}
    // A ring of 16 descriptors: a slot is rewritten only 16 marks later.
    const UINT at = p.next_desc % 16;
    if (p.descriptor_uses[at] && !p.descriptor_uses[at].Retired()) return false;
    if (p.target.native_depth && verifying && !lease) return false;
    p.descriptor_uses[at] = lease;
    ++p.next_desc;
    const uint32_t value=na::screen_marker::kPatterns[na::screen_marker::kSession - p.remaining];
    D3D12_RECT rects[2][3]{};
    UINT counts[2]{};
    for (UINT i = 0; i < 3; ++i) {
        const UINT level = (value >> i) & 1u;
        const LONG x = LONG(na::screen_marker::kAt[i][0] * float(desc.Width));
        const LONG y = LONG(na::screen_marker::kAt[i][1] * float(desc.Height));
        rects[level][counts[level]++] = {x,y,x+1,y+1};
    }
    constexpr float low = na::screen_marker::kLow, high = na::screen_marker::kHigh;
    constexpr float colors[2][4]{{low, low, low, 1.f}, {high, high, high, 1.f}};
    const na::observe::HostWorkScope own;
    if(render_target){
        D3D12_CPU_DESCRIPTOR_HANDLE rh=p.rtv->GetCPUDescriptorHandleForHeapStart();
        rh.ptr+=SIZE_T(at)*g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        D3D12_RENDER_TARGET_VIEW_DESC rd{};rd.Format=DXGI_FORMAT(view_format);rd.ViewDimension=D3D12_RTV_DIMENSION_TEXTURE2D;
        g.device->CreateRenderTargetView(dest,&rd,rh);
        for (UINT level = 0; level < 2; ++level)
            if (counts[level]) l->ClearRenderTargetView(rh, colors[level], counts[level], rects[level]);
    }else{
        const UINT inc = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        auto gc = p.gpu->GetCPUDescriptorHandleForHeapStart(); gc.ptr += SIZE_T(at) * inc;
        auto gg = p.gpu->GetGPUDescriptorHandleForHeapStart(); gg.ptr += UINT64(at) * inc;
        auto cc = p.cpu->GetCPUDescriptorHandleForHeapStart(); cc.ptr += SIZE_T(at) * inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
        view.Format = DXGI_FORMAT(view_format);
        view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g.device->CreateUnorderedAccessView(dest, nullptr, &view, gc);
        g.device->CreateUnorderedAccessView(dest, nullptr, &view, cc);
        ID3D12DescriptorHeap* heaps[]{p.gpu.Get()};l->SetDescriptorHeaps(1,heaps);
        D3D12_RESOURCE_BARRIER uav{};uav.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;uav.UAV.pResource=dest;l->ResourceBarrier(1,&uav);
        for (UINT level = 0; level < 2; ++level)
            if (counts[level]) l->ClearUnorderedAccessViewFloat(gg, cc, dest, colors[level], counts[level], rects[level]);
        l->ResourceBarrier(1,&uav);
    }
    if(p.marks.size()>=16)p.marks.pop_front();
    p.marks.push_back({frame,value,false,lease});
    p.expect_w=uint32_t(desc.Width);p.expect_h=desc.Height;
    ++p.marked;--p.remaining;
    return true;
}
// In the delivery recording, after J2's write-back (dest in UNORDERED_ACCESS).
// Returns true when a marker was written (the caller restores the game's state).
bool probe_mark(ID3D12GraphicsCommandList* l,ID3D12Resource* dest,uint32_t view_format,uint64_t frame){
    uint64_t streak=0;{std::lock_guard<std::mutex> nb(g_nb.m);streak=g_nb.streak;} // lock order: g_nb.m before g_probe.m
    std::lock_guard<std::mutex> lock(g_probe.m);
    if(g_probe.verify&&g_probe.remaining)return false;
    if(!g_probe.remaining){
        const bool armed=na::capture::j2::Armed();
        (void)streak; // marker only as a fallback (coordinator 11:39): no automatic delivery session
        const bool start=false;
        if(start)g_probe.auto_done=true;
        if(start||armed)g_probe.start(false);
    }
    return probe_write_locked(l,dest,view_format,frame);
}
// Provisional crossing: mark the game's own image (no DLSS) right after the
// game's upscale step wrote it. Starts a verify session for `c` when none runs.
bool probe_verify_mark(ID3D12GraphicsCommandList* l,ID3D12Resource* dest,uint32_t view_format,uint64_t frame,const NativeCrossing& c,bool render_target=false){
    std::lock_guard<std::mutex> lock(g_probe.m);
    auto& p=g_probe;
    if(p.outcome)return false; // last session's result not applied yet
    if(p.verify&&p.target==c&&!p.remaining)return false; // all marks written: waiting for its readbacks and verdict
    if (!(p.target == c)) {
        // Different branches may appear on alternating frames. Let the
        // current candidate finish before lending the probe to another.
        if (p.verify && (!p.remaining || (frame >= p.last_verify_visit && frame - p.last_verify_visit < 32))) return false;
        p.verify_attempts = 0;
        p.last_verify_visit = 0;
    }
    if(!p.remaining||!p.verify||!(p.target==c)){
        if(p.remaining&&!p.verify)return false; // a delivery session is running
        p.start(true);p.target=c;
    }
    const bool marked = probe_write_locked(l,dest,view_format,frame,true,render_target);
    if (marked || p.last_verify_visit == 0) p.last_verify_visit = frame;
    return marked;
}
void probe_submitted(uint64_t frame,bool ok){
    std::lock_guard<std::mutex> lock(g_probe.m);
    for(auto& x:g_probe.marks)if(x.frame==frame){x.submitted=ok;}
}
void probe_judge_locked(){
    auto& p=g_probe;
    // Steps between consecutive paired presents: luma moves with the marker?
    for(size_t i=1;i<p.seq.size();++i){
        const auto& a=p.seq[i-1];const auto& b=p.seq[i];
        for (UINT layout = 0; layout < (std::min)(a.layouts, b.layouts); ++layout)
            p.votes[layout].Add(a.value, a.luma[layout], b.value, b.luma[layout]);
    }
    p.seq.erase(p.seq.begin(),p.seq.end()-(p.seq.empty()?0:1));
    using Result = na::screen_marker::Vote::Result;
    bool reached = false, discarded = true;
    const UINT layouts = p.seq.empty() ? 0 : p.seq.front().layouts;
    for (UINT layout = 0; layout < layouts; ++layout) {
        const auto result = p.votes[layout].ResultOf();
        if (result == Result::Reached && !reached) {
            p.proved_layout = layout;
            reached = true;
        }
        discarded &= result == Result::Discarded;
    }
    std::snprintf(p.verdict, sizeof p.verdict, "%s", reached ? "confirmed_in_presented" :
                  (layouts && discarded) ? "replaced_before_present" : "unresolved_mixed");
}
// Collect finished readbacks (never waits on the GPU).
void probe_collect_locked(){
    auto& p=g_probe;
    if(!p.fence)return;
    const uint64_t done=p.fence->GetCompletedValue();
    if (done == UINT64_MAX) return;
    for(auto& s:p.slots){
        if(!s.busy||s.fence>done||s.await_source)continue;
        s.busy=false;
        if (s.session != p.sessions || s.rejected) continue;
        uint8_t* data=nullptr;
        D3D12_RANGE r{0, SIZE_T(s.layouts * DeliveryProbe::kPoints * DeliveryProbe::kStride)};
        if(FAILED(s.rb->Map(0,&r,reinterpret_cast<void**>(&data)))||!data)continue;
        DeliveryProbe::Sample x;
        x.value=s.value;x.frame=s.frame;x.layouts=s.layouts;
        bool ok=true;
        for (UINT layout = 0; layout < s.layouts; ++layout) {
            for (UINT k = 0; k < DeliveryProbe::kPoints; ++k) {
                auto& luma = x.luma[layout][k];
                luma = na::screen_marker::Luma(data + (layout * DeliveryProbe::kPoints + k) * DeliveryProbe::kStride, s.format);
                ok &= std::isfinite(luma); // signed scRGB is valid
            }
        }
        D3D12_RANGE none{0,0};s.rb->Unmap(0,&none);
        if(ok){p.seq.push_back(x);++p.paired;}
    }
    std::sort(p.seq.begin(),p.seq.end(),[](const auto& a,const auto& b){return a.frame<b.frame;});
    if(p.seq.size()>=2)probe_judge_locked();
}
// A verify session that has written all its marks and read all its pairs ends:
// confirmed -> learn the crossing; otherwise refute it (unresolved: retried twice).
void probe_finish_verify_locked(){
    auto& p=g_probe;
    if(!p.verify||p.remaining||p.outcome)return;
    if(std::any_of(std::begin(p.slots),std::end(p.slots),[](const auto& s){return s.busy;}))return;
    if(!p.marks.empty())return;
    const bool confirmed=std::strcmp(p.verdict,"confirmed_in_presented")==0;
    const bool unresolved=std::strncmp(p.verdict,"unresolved",10)==0||std::strcmp(p.verdict,"running")==0;
    if(confirmed){p.outcome=1;++p.verified;p.verify_attempts=0;}
    else if(unresolved&&++p.verify_attempts<3){p.outcome=2;} // try the same candidate again
    else{p.outcome=unresolved?-2:-1;if(!unresolved)++p.refuted;p.verify_attempts=0;}
    p.outcome_target=p.target;p.verify=false;
}
}
void apply_probe_outcome(int outcome,const NativeCrossing& c);
void NativeProbePresent(ID3D12CommandQueue* queue, ID3D12Resource* frame, void(__stdcall* exec)(ID3D12CommandQueue*,UINT,ID3D12CommandList* const*), uint64_t ordinal, const void* source, bool await_result)
{
    int outcome=0;NativeCrossing target;
    bool native_present = false;
    if (g_native_discovery.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> trace_lock(g_trace.m);
        native_present = ordinal && source && g_trace.discovery_source == source && g_trace.discovery_queue == queue;
    }
    try{
        std::lock_guard<std::mutex> lock(g_probe.m);
        auto& p=g_probe;
        const bool native = p.target.native_depth != 0 && p.verify;
        if (native && !native_present) return;
        const auto matches = [&](const auto& mark) {
            return mark.submitted && (native ? mark.frame == ordinal : mark.frame == g.frame || mark.frame + 1 == g.frame);
        };
        probe_collect_locked();
        if(queue&&frame&&g.device&&!p.marks.empty()){
            for(auto& x:p.marks)if(!x.submitted&&x.lease&&x.lease.Ready(queue))x.submitted=true;
            // The submitted mark of this frame or the frame before it (Present ordinal vs record ordinal).
            auto mark=p.marks.rend();
            // Marks too old to pair are dropped (counted), so a session can end.
            for(auto it=p.marks.begin();it!=p.marks.end();)
                if(it->frame < (native ? ordinal : (g.frame > 2 ? g.frame-2 : 0))){++p.unpaired;it=p.marks.erase(it);}else ++it;
            mark=std::find_if(p.marks.rbegin(),p.marks.rend(),matches);
            const auto desc=frame->GetDesc();
            UINT layouts = desc.Width == p.expect_w && desc.Height == p.expect_h ? 1u : 0u;
            if (native && p.target.screen_region()) {
                if (desc.Width != p.target.ow || desc.Height != p.target.oh) layouts = 0;
                else if (!layouts) layouts = referee::PaddedLayouts(p.expect_w, p.expect_h, p.target.ow, p.target.oh);
            }
            if (mark != p.marks.rend() && !layouts) {
                ++p.size_mismatch;
                p.marks.clear();
                mark = p.marks.rend();
            }
            if(mark!=p.marks.rend()&&(p.fence||SUCCEEDED(g.device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&p.fence))))){
                auto* slot=std::find_if(std::begin(p.slots),std::end(p.slots),[](const auto& s){return !s.busy;});
                bool ready=slot!=std::end(p.slots);
                if(ready&&!slot->alloc){
                    ready=SUCCEEDED(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&slot->alloc)))&&
                          SUCCEEDED(g.device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,slot->alloc.Get(),nullptr,IID_PPV_ARGS(&slot->list)));
                    if(ready){
                        slot->list->Close();
                        D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_READBACK;
                        D3D12_RESOURCE_DESC rd{};rd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;rd.Width=DeliveryProbe::kLayouts*DeliveryProbe::kPoints*DeliveryProbe::kStride;rd.Height=1;rd.DepthOrArraySize=1;rd.MipLevels=1;rd.SampleDesc.Count=1;rd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                        ready=SUCCEEDED(g.device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&rd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&slot->rb)));
                    }
                    if(!ready){slot->alloc.Reset();slot->list.Reset();}
                }
                if(ready&&SUCCEEDED(slot->alloc->Reset())&&SUCCEEDED(slot->list->Reset(slot->alloc.Get(),nullptr))){
                    auto* l=slot->list.Get();
                    D3D12_RESOURCE_BARRIER b{};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;b.Transition.pResource=frame;b.Transition.Subresource=0;
                    b.Transition.StateBefore=D3D12_RESOURCE_STATE_PRESENT;b.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_SOURCE;l->ResourceBarrier(1,&b);
                    const UINT dx = UINT(desc.Width) - p.expect_w, dy = desc.Height - p.expect_h;
                    for (UINT layout = 0; layout < layouts; ++layout) {
                        const UINT ox = dx / 2 + layout % (1 + (dx & 1u));
                        const UINT oy = dy / 2 + layout / (1 + (dx & 1u));
                        for (UINT k = 0; k < DeliveryProbe::kPoints; ++k) {
                            D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
                            src.pResource = frame; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                            dst.pResource = slot->rb.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                            dst.PlacedFootprint.Offset = (layout * DeliveryProbe::kPoints + k) * DeliveryProbe::kStride;
                            dst.PlacedFootprint.Footprint = {desc.Format, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
                            const UINT x = ox + UINT(na::screen_marker::kAt[k][0] * float(p.expect_w));
                            const UINT y = oy + UINT(na::screen_marker::kAt[k][1] * float(p.expect_h));
                            const D3D12_BOX box{x, y, 0, x + 1, y + 1, 1};
                            l->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
                        }
                    }
                    std::swap(b.Transition.StateBefore,b.Transition.StateAfter);l->ResourceBarrier(1,&b);
                    if(SUCCEEDED(l->Close())){
                        ID3D12CommandList* one[]{l};
                        if(exec)exec(queue,1,one);else queue->ExecuteCommandLists(1,one);
                        slot->fence=p.fence_next++;queue->Signal(p.fence.Get(),slot->fence);
                        slot->busy=true;slot->session=p.sessions;slot->value=mark->value;slot->frame=mark->frame;slot->format=desc.Format;
                        slot->await_source=await_result?source:nullptr;slot->await_ordinal=ordinal;slot->rejected=false;
                        slot->layouts = layouts;
                        if (slot->await_source) p.pending_result.store(true, std::memory_order_release);
                        p.marks.erase(std::next(mark).base());
                    }
                }
            }
        }
        probe_finish_verify_locked();
        if(p.outcome){outcome=p.outcome;target=p.outcome_target;p.outcome=0;}
    }catch(...){}
    if(outcome)apply_probe_outcome(outcome,target);
}
void NativeProbeResult(const void* source, uint64_t ordinal, bool accepted)
{
    if (!source || !g_probe.pending_result.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(g_probe.m);
    for (auto& slot : g_probe.slots) {
        if (!slot.busy || slot.await_source != source || slot.await_ordinal != ordinal) continue;
        slot.await_source = nullptr;
        slot.rejected = !accepted;
        if (!accepted) ++g_probe.unpaired;
    }
    g_probe.pending_result.store(std::any_of(std::begin(g_probe.slots), std::end(g_probe.slots),
        [](const auto& slot) { return slot.await_source != nullptr; }), std::memory_order_release);
}
// The screen probe's result for a provisional crossing (called without g_probe.m).
void apply_probe_outcome(int outcome,const NativeCrossing& c)
{
    std::lock_guard<std::mutex> lock(g_trace.m);
    if(!(g_trace.provisional==c))return; // the trace moved on meanwhile
    if(outcome==1){
        if (c.screen_region() && !na::observe::SetScreenSelectionProven(c.native_depth, c.scene, true))
            return;
        if (c.light_peer) {
            if (g_trace.lighting[0].lighting_pair(c)) {
                g_trace.lighting[1] = c;
                g_trace.lighting_pso.store(c.pso, std::memory_order_release);
            } else g_trace.lighting[0] = c;
        } else {
            g_trace.learned=c;g_trace.previous=c;g_trace.note_input(c.input);
        }
        ++g_trace.verified;
        g_trace.provisional={};
        na::eventlog::Emit("native_trace","provisional crossing confirmed on screen: learned pso=%llu in#%llu out#%llu",
            (unsigned long long)c.pso,(unsigned long long)c.input,(unsigned long long)c.output);
    }else if(outcome<0){
        const auto existing = std::find_if(g_trace.refuted.begin(), g_trace.refuted.end(),
            [&](const auto& entry) { return entry.crossing == c; });
        if (existing != g_trace.refuted.end()) g_trace.refuted.erase(existing);
        if(g_trace.refuted.size()>=16)g_trace.refuted.erase(g_trace.refuted.begin());
        g_trace.refuted.push_back({c, GetTickCount64() + (outcome == -1 ? 15000 : 3000)});
        if (outcome == -1) ++g_trace.refutations;
        g_trace.provisional={};
        na::eventlog::Emit("native_trace","provisional crossing %s; cooling down: pso=%llu in#%llu out#%llu",
            outcome == -1 ? "refuted (screen did not follow marker)" : "unresolved (no repeatable screen evidence)",
            (unsigned long long)c.pso,(unsigned long long)c.input,(unsigned long long)c.output);
    }
    g_trace.provisional_pso.store(g_trace.provisional.pso,std::memory_order_release);
    g_trace.learned_pso.store(g_trace.learned.pso,std::memory_order_release);
}
void SetNativeTraceIntervalForTests(uint32_t presents, bool inspect_lighting)
{
    std::lock_guard<std::mutex> lock(g_trace.m);
    g_trace.learned_interval=presents?presents:900u;
    if (inspect_lighting && g_trace.native_resolution) {
        g_trace.find_lighting = true;
        g_trace.lighting_search_at = g_trace.presents;
        g_trace.refresh_requested.store(true, std::memory_order_relaxed);
    }
}
bool StartVerifiedLightingArmForTests()
{
    // The GPU fixture tests the placement adapter independently of the
    // decision tests. Give it an already measured baseline on its own scene.
    std::lock_guard<std::mutex> lock(g.m);
    std::lock_guard<std::mutex> trace_lock(g_trace.m);
    const auto& first = g_trace.lighting[0];
    if (!first.lighting_pair(g_trace.lighting[1]) || g.frame <= 64) return false;
    const auto now = GetTickCount64();
    const referee::PlacementTrial::Scope scope{first.scene, first.native_depth,
        g.router.Current().history_generation, na::observe::LiveSelectionVersion(), first.pso};
    referee::PlacementTrial trial;
    const uint64_t start = g.frame - 64;
    if (!trial.BeginVerified(scope, start, now)) return false;
    referee::TrialSample sample;
    sample.delivered = true;
    sample.observed_at = now;
    sample.width = first.ow;
    sample.height = first.oh;
    sample.configuration = 1;
    for (unsigned i = 0; i < referee::RouteTrial::samples; ++i) {
        sample.ordinal = start + referee::RouteTrial::warmup_frames + 2 + i;
        sample.change[13].fill(i % 2 ? -.25f : .25f);
        trial.Add(scope, trial.Ticket(sample.ordinal), sample, sample.ordinal, now);
    }
    if (!trial.UsesCandidate()) return false;
    g.placement_trial = std::move(trial);
    g.placement_lighting = first.pso;
    g_trace.active_lighting.store(first.pso, std::memory_order_release);
    g.resume_reset = true;
    return true;
}
void RequestDeliveryProbe()
{
    std::lock_guard<std::mutex> lock(g_probe.m);
    g_probe.auto_done=true; // an explicit session replaces the automatic one
    if(!g_probe.verify)g_probe.start(false);
}
namespace {
void probe_stats(char* out,size_t n){
    std::lock_guard<std::mutex> lock(g_probe.m);auto& p=g_probe;
    const auto& vote = p.votes[p.proved_layout];
    // Said explicitly when there is nothing to judge (the team 6a48746: no verdict from absence).
    if(!p.paired)std::snprintf(p.verdict,sizeof p.verdict,"%s",p.marked?"unresolved_no_paired_present":"unresolved_no_marked_delivery");
    std::snprintf(out,n,"sessions=%llu marked=%llu paired=%llu unpaired=%llu size_mismatch=%llu verified=%llu refuted=%llu steps=%u/%u/%u follow=%u/%u/%u invert=%u/%u/%u flat=%u/%u/%u verdict=%s",
        (unsigned long long)p.sessions,(unsigned long long)p.marked,(unsigned long long)p.paired,(unsigned long long)p.unpaired,(unsigned long long)p.size_mismatch,
        (unsigned long long)p.verified,(unsigned long long)p.refuted,
        vote.steps[0],vote.steps[1],vote.steps[2],vote.follow[0],vote.follow[1],vote.follow[2],
        vote.invert[0],vote.invert[1],vote.invert[2],vote.flat[0],vote.flat[1],vote.flat[2],p.verdict);
}
PhysicalInputProvider g_phys; // under g_up_m

// Exactly one outcome per Provided / Unavailable lookup, on every exit of record().
struct PhysicalReport {
    PhysicalInputProvider p;
    uint64_t generation = 0;
    bool armed = false;
    PhysicalOutcome result = PhysicalOutcome::Failed;
    char why[160] = {};
    void arm(const PhysicalInputProvider& pp, uint64_t gen) { p = pp; generation = gen; armed = true; }
    void fail(const char* w) { result = PhysicalOutcome::Failed; std::snprintf(why, sizeof why, "%s", w); }
    ~PhysicalReport();
};

void reason(const char* r)
{
    std::snprintf(g.stats.reason, sizeof(g.stats.reason), "%s", r);
    auto& rc = g.stats.reason_counts;
    for (uint32_t i = 0; i < g.stats.reason_kinds; ++i)
        if (std::strncmp(rc[i].text, r, sizeof rc[i].text - 1) == 0) { ++rc[i].n; return; }
    if (g.stats.reason_kinds < sizeof rc / sizeof rc[0]) {
        auto& n = rc[g.stats.reason_kinds++];
        std::snprintf(n.text, sizeof n.text, "%s", r);
        n.n = 1;
    }
}
uint64_t g_last_fold_frame = ~uint64_t{0};
std::atomic<uint64_t> g_folded_nvidia_pairs{0}; // level pairs measured by NVIDIA's engine on the small picture
std::atomic<uint64_t> g_fold_delivered_frames{0};
void depth_feed_locked(UINT upto); // below, with the rest of the depth direction evidence
// Our anti-aliased picture for this frame has gone to the graphics card. Every hand-over path says so here,
// so none can leave out telling the game's-own-MSAA guard (game_msaa.hpp) that a replacement arrives.
void picture_submitted(uint64_t frame)
{
    g.submitted_frame = frame;
    na::game_msaa::Delivered();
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
D3D12_RESOURCE_BARRIER uav_barrier(ID3D12Resource* r)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = r;
    return b;
}
// Appends a transition unless the states are equal.
void add(std::vector<D3D12_RESOURCE_BARRIER>& v, ID3D12Resource* r, UINT before, UINT after)
{
    if (before != after) v.push_back(transition(r, before, after));
}
// One subresource only (the scene's mip / slice; the rest of the texture is never touched).
void addsub(std::vector<D3D12_RESOURCE_BARRIER>& v, ID3D12Resource* r, UINT sub, UINT before, UINT after)
{
    if (before == after) return;
    D3D12_RESOURCE_BARRIER b = transition(r, before, after);
    b.Transition.Subresource = sub;
    v.push_back(b);
}
void flush(ID3D12GraphicsCommandList* l, std::vector<D3D12_RESOURCE_BARRIER>& v)
{
    if (!v.empty()) l->ResourceBarrier(static_cast<UINT>(v.size()), v.data());
    v.clear();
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
bool uav_store(DXGI_FORMAT fmt)
{
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{};
    fs.Format = fmt;
    return SUCCEEDED(g.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) &&
           (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;
}
bool is_float_color(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R11G11B10_FLOAT || f == DXGI_FORMAT_R32G32B32A32_FLOAT ||
           f == DXGI_FORMAT_R32G32B32_FLOAT;
}

// ---- Debug view (the motion-vector audit) ---------------------------------
// Replaces the DLAA result with a picture of what DLAA was given, so it can be
// judged in the game: 1 motion (hue = direction, brightness = speed, 4 px = full;
// black = no motion), 2 fine motion (0.2 px = full: reveals sub-pixel false
// motion on a still camera), 3 depth (banded). White = non-finite motion (no direction
// hue is ever white; magenta is the right-and-up hue, which misled the first Anno read).
std::atomic<int> g_debug_view{0};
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

// Both DX12 routes keep disjoint descriptor slots on their shared device.
sharpen::Pass g_sharpen;
bool sharpen_dispatch(ID3D12GraphicsCommandList* list, ID3D12Resource* input,
                      ID3D12Resource* output, uint32_t w, uint32_t h, uint32_t strength,
                      DXGI_FORMAT format, UINT slot, sharpen::Values values = sharpen::Values::AsStored, bool keep_alpha = false)
{
    return sharpen::Record(g.device.Get(), g_sharpen, list, input, output, w, h,
                           strength, format, slot, 2 * kRing, values, keep_alpha);
}
sharpen::Picture g_sharpen_stretched; // the finished picture of a frame DLSS did not upscale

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
    bool tried = false, ok = false;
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
    if (g_jshift.tried) return g_jshift.ok;
    g_jshift.tried = true;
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
    if (FAILED(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&tex))))
        return false;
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
// ---- See-through mask (j2/see_through.hpp; VARIANT: dlss/see-through-mask) ----------
struct SeeThroughState {
    std::shared_ptr<na::j2::see_through::Targets> targets; // read by recording threads: std::atomic_load / atomic_store
    na::j2::see_through::Pass pass;
    uint64_t last_frame = 0;       // g.frame of the last mask pass (a gap means the copy below is not this frame's)
    bool listening = false;
    std::mutex m;
    struct Reads {
        std::mutex m; // recordings of this shader share the wide-table budget
        na::j2::see_through::BoundReads all;
        na::observe::GraphicsSrvBinding layer;
        struct Wide {
            uint64_t frame = ~0ull;
            na_object_id root = 0, colour = 0;
            uint32_t width = 0, height = 0;
        } wide;
    };
    std::unordered_map<uint64_t, std::shared_ptr<Reads>> shading;
    std::atomic<uint64_t> copies{0}, shading_draws{0}, unknown_reads{0}, other_state{0}, not_kept{0}, masks{0}, not_used{0};
    // The targets each evaluation slot's recorded mask pass reads and writes. A slot is reused only after its
    // frame has left the graphics card (kRing), so targets dropped from `targets` (switched off, resized, memory
    // short) are freed once no recorded pass can still use them.
    std::shared_ptr<na::j2::see_through::Targets> held[2 * kRing];
};
SeeThroughState& g_see = *new SeeThroughState; // recordings may still call in during process teardown
// The listener (observe::SetSeeThroughListener): right before a draw that blends over the scene colour.
bool see_through_draw(ID3D12GraphicsCommandList* list, uint64_t shader)
{
    namespace st = na::j2::see_through;
    if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return true;
    const auto t = std::atomic_load(&g_see.targets);
    if (!t || !t->below) return true;
    uint64_t see_depth = 0, see_color = 0;
    bool see_region = false;
    na::observe::GetLiveSelection(&see_depth, &see_color, &see_region);
    if (!see_color || see_region) return true;
    std::shared_ptr<SeeThroughState::Reads> known;
    bool first = false;
    {
        std::lock_guard<std::mutex> see_lock(g_see.m);
        auto it = g_see.shading.find(shader);
        if (it == g_see.shading.end()) {
            // Keep accepting new shaders after the cap. In-flight recordings
            // keep their entry alive without holding the map lock.
            if (g_see.shading.size() >= 4096) g_see.shading.erase(g_see.shading.begin());
            it = g_see.shading.emplace(shader, std::make_shared<SeeThroughState::Reads>()).first;
            first = g_see.shading.size() <= 48;
        }
        known = it->second;
    }
    // Re-read one descriptor on the current list. A positive proof survives changes
    // to other textures. A negative still requires a complete matching set.
    std::unique_lock<std::mutex> lock(known->m);
    if (known->layer.resource && known->all.SameScene(see_color, t->width, t->height)) {
        const auto layer = known->layer;
        lock.unlock(); // other lists using this shader can check their own bindings in parallel
        if (na::observe::CurrentGraphicsSrvMatches(list, layer)) {
            g_see.shading_draws.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        lock.lock();
    }
    // Throttle an incomplete walk independently of any proven answer. A narrow
    // root layout using the same shader can still be checked during this frame.
    const uint64_t frame = na::eventlog::Frame();
    auto& wide = known->wide;
    na::observe::GraphicsSrvBudget budget;
    if (wide.frame == frame && wide.colour == see_color && wide.width == t->width && wide.height == t->height)
        budget.skip_root = wide.root;
    na_object_id see_ids[64];
    na::observe::GraphicsSrvBinding bindings[64];
    bool see_incomplete = false;
    const uint32_t n = na::observe::ListCurrentGraphicsSrvs(list, see_ids, 64, &see_incomplete, bindings, &budget);
    if (budget.wide_root) {
        wide = {frame, budget.wide_root, see_color, t->width, t->height};
        known->all.scene = 0;
        known->layer = {};
    }
    if (see_incomplete || known->layer.resource || !known->all.Matches(see_color, t->width, t->height, see_ids, n)) {
        bool see_reads_scene_layer = false;
        na::observe::GraphicsSrvBinding layer;
        for (uint32_t i = 0; i < n && i < 64 && !see_reads_scene_layer; ++i) {
            if (!see_ids[i]) continue;
            ComPtr<ID3D12Resource> r;
            r.Attach(na::observe::AcquireResource(see_ids[i]));
            if (!r) { see_incomplete = true; continue; }
            const auto d = r->GetDesc();
            st::ReadPicture p;
            p.drawable = (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
            p.scene_size = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width == t->width && d.Height == t->height;
            p.is_scene_colour = see_ids[i] == see_color;
            see_reads_scene_layer = st::IsSceneShading(p);
            if (see_reads_scene_layer) layer = bindings[i];
        }
        if (!see_reads_scene_layer && see_incomplete) {
            g_see.unknown_reads.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (!see_incomplete) {
            known->layer = layer;
            known->all.Remember(see_color, t->width, t->height, see_ids, n, see_reads_scene_layer);
        }
        if (first && !see_incomplete)
            na::eventlog::Emit("see_through", "api=dx12 shader=%016llx class=%s why=\"%s\" pictures_read=%u", static_cast<unsigned long long>(shader),
                               see_reads_scene_layer ? "scene-shading" : "see-through",
                               see_reads_scene_layer ? "reads a scene-size picture the game draws into, so it is lighting or an effect laid over the solid scene"
                                                 : "blends over the scene, tests depth without writing it, reads no scene-size layer", n);
        if (see_reads_scene_layer) { g_see.shading_draws.fetch_add(1, std::memory_order_relaxed); return false; }
    }
    lock.unlock();
    ComPtr<ID3D12Resource> see_scene;
    see_scene.Attach(na::observe::AcquireResource(see_color));
    if (see_scene.Get() != t->scene.Get()) return true; // the targets follow at the next DLAA frame
    uint32_t see_state = 0;
    if (na::observe::ListStateSub(list, see_color, 0, &see_state) != na::observe::StateLookup::Known || see_state != D3D12_RESOURCE_STATE_RENDER_TARGET) {
        g_see.other_state.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (!na::nr::native::RetainRecording(list, t)) { g_see.not_kept.fetch_add(1, std::memory_order_relaxed); return true; }
    st::Snapshot(list, *t);
    g_see.copies.fetch_add(1, std::memory_order_relaxed);
    return true;
}
void see_through_listen(bool on)
{
    if (g_see.listening == on) return;
    g_see.listening = on;
    na::observe::SetSeeThroughListener(on ? &see_through_draw : nullptr);
    if (!on) {
        if (std::atomic_load(&g_see.targets)) na::vram::Set("see_through_dx12", 0, "the see-through mask is not used: its copy of the scene and its mask are released");
        std::atomic_store(&g_see.targets, std::shared_ptr<na::j2::see_through::Targets>());
        g_see.last_frame = 0;
    }
    na::eventlog::Emit("see_through", "api=dx12 %s", on ? "on: the scene is copied before its first see-through draw and DLSS is told where it changed" : "off");
}
// ---- Fold the shading ---------------------
// The game draws at full size with its scene shaded once per block (coarse shading, set on the
// scene's draws by na::observe::SetSceneCoarseShading). Here one pixel of every block is kept from
// colour, depth and motion, DLSS gets that smaller picture and writes the full-size one into the
// same output DLAA uses, so everything after DLSS is unchanged. Each folded mode has its own DLSS
// view (history); DLAA's view is never released by a mode change.
constexpr uint64_t kFoldViewId = kViewId + 0x10; // + mode
struct FoldPass {
    na::fold::Pass pass; // the fold's D3D12 work, shared with the native DX11 route (fold/fold_pass.hpp)
    bool vrs_checked = false, vrs_ok = false;
    // Frame start (fold_advance): what this frame's scene draws were asked to be.
    na::fold::Mode frame_mode = na::fold::Mode::Off;
    na::fold::Spacing spacing = na::fold::JitterSpacing(na::fold::Mode::Off, na::fold::Mode::Off); // this frame's sample spacing
    uint32_t rate_set = 0;
    uint64_t rate_frame = 0;
    int mip_extra = 0;
    // Counters and the plain-word state for the menu and the log.
    uint64_t shown_frames[na::fold::kModes]{}, warm_frames = 0, warm_failed = 0, coarse_frames = 0, fine_frames = 0, unable_frames = 0;
    // One DLSS feature at a time (fold block): the feature the mode being prepared needs is started right
    // after this frame's Evaluate; the frame that shows a new mode releases the view the old one used.
    bool prepare_after = false;
    na::dlss::EvalDesc prepare_desc{};
    uint64_t release_view_after = 0;
    double prepare_wait_ms = 0, prepare_wait_longest_ms = 0; // how long a switch frame waited for NVIDIA
    na::fold::Status st;
} g_fold;
bool fold_init() { const bool ok = g_fold.pass.Init(g.device.Get(), kRing); g_fold.pass.Tag("dx12"); return ok; }
// The folded planes of one mode and the unseen output (fold/fold_pass.hpp).
bool fold_targets(na::fold::Mode m, uint32_t w, uint32_t h, DXGI_FORMAT color_format, uint32_t ow, uint32_t oh, DXGI_FORMAT out_format)
{
    return g_fold.pass.Targets(m, w, h, color_format, ow, oh, out_format);
}
void fold_done(ID3D12GraphicsCommandList* l, na::fold::Mode m) { g_fold.pass.Done(l, m); }
na::fold::Mode fold_frame_mode() { return g_fold.frame_mode; }
void fold_why(const char* text) { g_fold.st.Why("fold", text); }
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
    const na::fold::Mode m = running && !Paused() && !back_to_dlaa && !na::scale::AutomaticWorldOwnsNextFrame() ? g_fold.pass.hand.shown : na::fold::Mode::Off;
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
    const auto world_level = na::scale::AutomaticWorldLevelShown();
    const uint32_t small_level = SmallWindowLevel(); // DLSS runs at Present there: `running` says nothing about it
    const int extra = small_level ? int(small_level) : running && !back_to_dlaa && world_level ? int(world_level)
        : m == na::fold::Mode::Quality ? 1 : m == na::fold::Mode::Performance ? 2 : 0; // the level's number
    if (extra != g_fold.mip_extra) {
        g_fold.mip_extra = extra;
        na::settings::Get().j2_level_shown.store(static_cast<uint32_t>(extra), std::memory_order_relaxed);
        if (!Paused() && na::observe::GetMipLiveStats().enabled)
            na::observe::SetSamplerMipBiasLive(na::settings::LodBias(na::settings::Get()));
    }
}
// Retained for the standalone NIS test helper; the live slider uses NeuralAlias Sharpening only.
bool sharpen_record(ID3D12GraphicsCommandList* l, uint32_t percent, DXGI_FORMAT fmt, ID3D12Resource* target, bool keep_alpha)
{
    return target && sharpen_dispatch(l, g.output.Get(), target, g.ow, g.oh, percent, fmt, g.slot, sharpen::Values::AsStored, keep_alpha);
}

bool ensure_device(ID3D12CommandQueue* q)
{
    if (g.device && g.queue.Get() == q) return true;
    if (g.device) { reason("Live DLAA follows one queue; another queue submitted the scene."); return false; }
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
    // The same rule as on DX11 (core/retry_ladder.hpp): a start that failed is made again after 5, 15 and
    // 60 seconds, then it stays off. Before this the device was remembered as failed and never tried again.
    static na::retry::Ladder start_retry; // every caller holds g.m
    if (start.state.load(std::memory_order_acquire) == DlssStart::Finished && start.device != g.device.Get()) {
        start.passes.reset();
        start.state.store(DlssStart::Idle, std::memory_order_release); // it was for a device the game no longer uses
    }
    const uint64_t now_ms = GetTickCount64();
    bool retried = start.retried;
    if (start_retry.down && start.state.load(std::memory_order_acquire) == DlssStart::Idle) {
        auto retry = start_retry;
        if (!retry.MayRun(now_ms, &retried) ||
            !na::referee_ledger::BeginChange(na::referee::Control::StartRetry, 1, 1,
                "the failed start finished its wait and can be tried again")) return false;
        start_retry = retry;
        na::dlss::ForgetFailedStart();
        na::eventlog::Emit("first_setup", "api=dx12 DLSS did not start earlier; the start is made again (try %u)", start_retry.retries);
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
    if (on) start_retry.Reset();
    else if (!start_retry.down) start_retry.Fail(now_ms);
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

// The resource state at the end of the scene list: its last whole-resource
// transition there, else in an earlier list of the same batch.
// State of subresource `sub` after lists[0..last]. Barriers may name that
// subresource alone (depth vs stencil plane, one mip or slice) or all of them.
bool state_after(ID3D12CommandList* const* lists, UINT last, na_object_id id, uint32_t sub, uint32_t* st)
{
    for (int i = static_cast<int>(last); i >= 0; --i) {
        const auto evidence = na::observe::ListStateSub(lists[i], id, sub, st);
        if (evidence == na::observe::StateLookup::Known) return true;
        if (evidence == na::observe::StateLookup::Unavailable) return false;
    }
    // Not transitioned in this batch up to the scene: the state it carried in.
    return na::observe::KnownSubStateInCurrentSubmission(id, sub, st);
}

// ---- J1: camera jitter ---------------------------------------------------
// DLAA needs a different sub-pixel sample every frame. Anno (like most games
// without temporal AA) renders with a fixed camera, so J1 shifts it: before a
// batch is forwarded, the camera ViewProjection and its inverse in the bound
// constant buffers are replaced by jittered copies (core/temporal_jitter.hpp,
// Halton 2,3 over 8 phases, DLSS's recommendation for DLAA). The same
// replacement goes into every bound block that holds an identical copy, so a
// depth pre-pass in an earlier batch and the scene agree. J2 then reports the
// known sample to the camera tracker (which removes it exactly) and to DLSS.
// Runs only while DLAA is producing frames, so the shake is never left
// unresolved on screen.
constexpr uint32_t kDlaaJitterPhases = na::fold::kCycleDlaa; // DLAA 16; the levels: core/fold_shading.hpp JitterCycle
// R2 (default) or Halton 2,3. Projection, viewport and DLSS use the same sample as DX11.
neural_alias::JitterSample jitter_sample(uint32_t phase, uint32_t period)
{
    return neural_alias::scene_jitter(phase, period,
        na::settings::Get().j2_jitter_r2.load(std::memory_order_relaxed) != 0, na::dlss::UsingFsr316(),
        na::settings::Get().j2_preset.load(std::memory_order_relaxed));
}
uint32_t jitter_phases()
{
    if (const auto level = na::scale::AutomaticWorldLevelNextFrame()) return na::fold::JitterCycle(level);
    // A previous Present's output width survives a switch back to Fold. Only
    // the active presenter can own this cycle, including the first scaled frame.
    if (const auto level = SmallWindowLevel()) return na::fold::JitterCycle(level);
    const uint32_t phases = g.ow && g.rw ? JitterPhasesFor(g.rw, g.ow) : kDlaaJitterPhases;
    return na::fold::JitterPhases(g_fold.spacing, phases);
}
// VARIANT: camera/optional
// [j2] camera: 1 = a found scene camera is used and a frame without one is no longer left alone,
// 0 = never look for one, 2 = a camera is required (the behaviour before 2026-11-16).
int camera_setting() { return na::settings::Get().j2_camera.load(std::memory_order_relaxed); }
// Viewport jitter ([j2] viewport_jitter): real samples through the game's own viewports. Without a
// camera there is no matrix to carry a sample, so the viewports carry it: always with the camera
// never looked for, and otherwise from the frame after one delivered with no camera until the
// frame a camera is delivered with again (DLAA without a sample is hardly DLAA).
bool vpj_mode()
{
    return na::settings::Get().j2_viewport_jitter.load(std::memory_order_relaxed) != 0 || camera_setting() == 0 || g.no_camera_last;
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
na::native11::DepthEvidence depth_facts(const na::observe::DepthWriteEvidence& seen)
{
    na::native11::DepthEvidence de{};
    de.less = seen.less; de.greater = seen.greater; de.equal = seen.equal; de.other = seen.other;
    de.clears = seen.clears; de.clear = seen.clear; de.clear_mixed = seen.clear_mixed;
    return de;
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
// What the rule would say for a hand-over of `depth_id` placed after lists [0, upto) of the batch
// being submitted, plus `extra` (an inline recording's own facts so far). Changes nothing: the rule
// advances at Present, on what was submitted. g.m held.
na::native11::DepthCompare depth_weigh_locked(uint64_t depth_id, UINT upto, const na::native11::DepthEvidence* extra,
                                              na::native11::DepthVerdict* verdict, na::native11::DepthEvidence* seen)
{
    na::native11::DepthDirection weigh;
    if (g.depth_fed_id == depth_id) {
        weigh = g.depth_dir;
        const auto& b = g.depth_batch;
        if (upto > b.sums.size()) upto = static_cast<UINT>(b.sums.size());
        if (!g.depth_post_scene) for (UINT i = b.fed; i < upto; ++i) weigh.NoteSummed(b.sums[i]);
    }
    if (extra) weigh.NoteSummed(*extra);
    const na::native11::DepthCompare near_end = weigh.Decide(depth_id, verdict);
    if (seen) *seen = weigh.Last();
    return near_end;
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
    na::nr::native::RecordingLease lease;
    bool Ready(ID3D12CommandQueue* queue) const override { return lease.Ready(queue); }
    bool Retired() const override { return lease.Retired(); }
    bool Completed() const override { return lease.Completed(); }
};
std::shared_ptr<na::observe::ReplayUse> retain_replay(ID3D12GraphicsCommandList* list)
{
    static const auto marker = std::make_shared<int>();
    auto lease = na::nr::native::RetainRecording(list, marker);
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
    const bool want = running && vpj_mode() && g.jitter_on && taa12_share((std::max)(g_fold.spacing.block.x, g_fold.spacing.block.y)) > 0;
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
void update_draw_replay()
{
    const bool running = g.submitted_frame && g.frame <= g.submitted_frame + 2;
    // Replay decides for itself whether it runs (flow enough, nothing moving, frame rate at the floor).
    na::replay_auto::Frame(false, [] {
        na::observe::DrawReplayStats d{};
        na::observe::GetDrawReplayStats(&d);
        return d.movers_on ? int64_t(d.movers) : int64_t(-1);
    });

    // Replay is optional and only uses the scene command list used by inline DLAA.
    // Matrix-jittered clip positions are outside this pass's viewport-jitter contract.
    const bool replay = running && g.inline_mode && g.replay_ok && na::settings::Get().j2_draw_replay.load(std::memory_order_relaxed) != 0 && vpj_mode(); // matrix jitter would sit inside the clip positions (not removed yet)
    static bool replay_on = false;
    if (replay_on != replay) {
        replay_on = replay;
        if (replay) na::observe::SetRasterStateTracking(true);
    }
    na::observe::SetDrawReplayBudget(na::settings::Get().j2_replay_budget.load(std::memory_order_relaxed));
    na::observe::SetDrawReplayMovers(na::settings::Get().j2_replay_movers.load(std::memory_order_relaxed) != 0);
    na::observe::SetDrawReplay(replay ? g.frame : 0, retain_replay);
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
            na::eventlog::Emit("draw_replay", "noted=%llu built=%llu build_failed=%llu replayed=%llu verts=%llu not_ready=%llu twin_queued=%llu building=%llu twin_failed=%llu no_recipe=%llu hash_mismatch=%llu untwinned=%llu topology=%llu stages=%llu overflow=%llu other_list=%llu taken=%llu take_unclaimed=%llu take_other_list=%llu take_sealed=%llu segments=%llu pending_segments=%llu pending_stamped=%llu stamps=%llu reuse_unretired=%llu slots=%llu gates{%s} | frames=%llu fed=%llu draws=%llu prev_draws=%llu exact=%llu loose=%llu unmatched=%llu raster_verts=%llu checked=%llu gpu_read=%llu gpu_nonzero=%llu gpu_samples=%llu gpu_last=%u last_draws=%u last_pairs=%u fed_now=%d",
                (unsigned long long)d.noted, (unsigned long long)d.built, (unsigned long long)d.build_failed, (unsigned long long)d.replayed,
                (unsigned long long)d.vertices, (unsigned long long)d.not_ready, (unsigned long long)d.twin_queued, (unsigned long long)d.twin_building,
                (unsigned long long)d.twin_failed, (unsigned long long)d.no_recipe, (unsigned long long)d.hash_mismatch, (unsigned long long)d.untwinned,
                (unsigned long long)d.topology, (unsigned long long)d.stages, (unsigned long long)d.overflow,
                (unsigned long long)d.other_list, (unsigned long long)d.taken, (unsigned long long)d.take_unclaimed,
                (unsigned long long)d.take_other_list, (unsigned long long)d.take_sealed,
                (unsigned long long)d.segments, (unsigned long long)d.pending_segments,
                (unsigned long long)d.pending_stamped, (unsigned long long)d.stamps, (unsigned long long)d.reuse_unretired, (unsigned long long)d.slots, d.gates,
                (unsigned long long)p.frames, (unsigned long long)p.fed, (unsigned long long)p.draws, (unsigned long long)p.prev_draws,
                (unsigned long long)p.matched_exact, (unsigned long long)p.matched_loose, (unsigned long long)p.unmatched, (unsigned long long)p.verts, (unsigned long long)p.checked,
                (unsigned long long)p.gpu_read, (unsigned long long)p.gpu_nonzero, (unsigned long long)p.gpu_samples, p.gpu_last,
                p.last_draws, p.last_pairs, g.replay_fed_frame && g.replay_fed_frame + 2 >= g.frame ? 1 : 0);
            // The vertex budget: how many draws the sample left out, and why the rest were not replayed.
            na::eventlog::Emit("draw_replay_budget", "budget=%llu threshold=%u of 65536 not_sampled=%llu draw_too_large=%llu frame_full=%llu replayed=%llu verts=%llu",
                (unsigned long long)d.budget, d.budget_threshold, (unsigned long long)d.not_sampled, (unsigned long long)d.draw_too_large,
                (unsigned long long)d.frame_full, (unsigned long long)d.replayed, (unsigned long long)d.vertices);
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
        taa12_share((std::max)(g_fold.spacing.block.x, g_fold.spacing.block.y)) > 0) { // no sample of ours: no amount of it to try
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
        referee::gpu::NoteSceneMeshes(referee::shadow::Path::Inline, vps.overlay_moved - moved_before, left - left_before);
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
                                 decision.cls, decision.kept);
    }
    auto& e = g.vpj[g.frame % 8];
    // A folded scene's sample covers a whole block, not one pixel (core/fold_shading.hpp).
    const auto fold_block = g_fold.spacing.block;
    const auto fold_pick = g_fold.spacing.pick;
    // VARIANT: jitter/ramp-after-restart: no offset on the first frame after a history restart, then back in steps.
    const float ramp = neural_alias::RestartJitterScale(g.since_restart + 1, settings::Get().j2_restart_ramp.load(std::memory_order_relaxed));
    if (ramp < 1.f) ++g.stats.restart_ramped;
    const float share_x = static_cast<float>(taa12_share(fold_block.x)), share_y = static_cast<float>(taa12_share(fold_block.y)); // beside the game's own
    e = {g.frame, static_cast<float>(js.x_pixels) * (amount * .01f) * ramp * share_x * static_cast<float>(fold_block.x) + na::fold::KeptPixelCentring(fold_block.x, fold_pick.x),
                  static_cast<float>(js.y_pixels) * (amount * .01f) * ramp * share_y * static_cast<float>(fold_block.y) + na::fold::KeptPixelCentring(fold_block.y, fold_pick.y), amount};
    // Exactly what the draws will carry, so the request and the drawn sample compare equal.
    e.x = std::round(e.x * na::observe::kSceneViewportJitterUnits) / na::observe::kSceneViewportJitterUnits;
    e.y = std::round(e.y * na::observe::kSceneViewportJitterUnits) / na::observe::kSceneViewportJitterUnits;
    // The viewport is widened by the largest offset this spacing can give (the first column and row stay drawn).
    na::observe::SetSceneViewportJitter(g.frame, e.x, e.y, na::fold::RasterBorder(g_fold.spacing));
    ++g.stats.vpj_frames;
}
// Only the scene recording's actual draw sample may be declared. A frame-table
// entry is a request, not evidence that any draw used it.
na::observe::SceneViewportSample vpj_declared(ID3D12CommandList* const* lists, UINT scene, uint64_t depth,
                                             const SceneInput* saved, bool inline_recording, float* x, float* y)
{
    na::observe::SceneViewportSample sample;
    if (saved) sample = saved->native_viewport;
    if (lists) for (UINT i = scene + 1; i-- > 0 && !sample.packed;)
        if (lists[i]) sample = na::observe::ListSceneViewportJitter(lists[i], depth);
    // Execute already counted the whole batch. Only a list still being
    // recorded inline adds new draws to this frame's earlier submissions.
    const bool submitted = !sample.packed;
    if (g.vpj_submitted_frame == g.frame && g.vpj_submitted_depth == depth &&
        (!saved || saved->frame == g.frame)) {
        if (inline_recording && sample.packed) {
            auto combined = g.vpj_submitted;
            combined.Include(sample);
            sample = combined.Result();
        } else sample = g.vpj_submitted.Result();
    }
    uint32_t f = 0;
    if (!na::observe::DecodeSceneViewportJitter(sample.packed, &f, x, y)) {
        ++g.stats.vpj_none;
        *x = *y = 0.f;
        return {};
    }
    if (submitted) ++g.stats.vpj_from_submitted; else ++g.stats.vpj_from_list;
    if (f != static_cast<uint32_t>(g.frame)) ++g.stats.vpj_other_frame;
    if (na::settings::Get().j2_viewport_jitter.load(std::memory_order_relaxed) < 0) { *x = -*x; *y = -*y; }
    return sample;
}

void store_matrix(const na::camera::Matrix& m, na::camera::Layout layout, uint8_t out[64])
{
    for (size_t r = 0; r < 4; ++r)
        for (size_t c = 0; c < 4; ++c) {
            const float v = static_cast<float>(m[r * 4 + c]);
            std::memcpy(out + (layout == na::camera::Layout::RowMajor ? r * 4 + c : c * 4 + r) * 4, &v, 4);
        }
}

// Projection window: clip' = W * clip, W mapping NDC x [-1,1] -> [-1, 2sx-1] and
// y [-1,1] -> [1-2sy, 1] (the top-left sx*w x sy*h pixels, D3D viewport, y up).
// Same convention as jitter_projection (row-major storage, column vectors, row 3 = w).
na::camera::Matrix window_of(const na::camera::Matrix& m, double sx, double sy)
{
    return neural_alias::window_projection(m, sx, sy);
}
bool window_now()
{
    return g.win.engaged && g.frame >= g.win.engage_frame && g.win.ew && g.win.eh;
}
// This frame's scene was drawn into the corner (J1 wrote the windowed camera this frame).
bool window_frame_now()
{
    return g.jit.windowed && g.jit.frame == g.frame && g.win.last_frame == g.frame && g.jit.ew && g.jit.eh;
}
// Extra windowed copies of the main camera written this frame (window_extra_camera): their
// windowed bytes -> jittered (unwindowed) bytes, for J2's own reads, VP and inverse.
struct WindowExtra { uint8_t written[64], jittered[64]; bool vp; };
std::set<uint64_t> g_camera_resources; // buffers that have carried the camera (priority when scanning)
// Record-time copy for the native HUD's draw hook (never under g.m there): the camera-carrying
// buffers and the camera's root slot.
std::mutex g_cam_pub_m;
uint64_t g_cam_pub[64]; size_t g_cam_pub_n = 0; int64_t g_cam_pub_param = -1; bool g_cam_pub_table = false;
int64_t g_cam_pub_offset = -1; bool g_cam_pub_geo_valid = false; na::camera::VpGeometry g_cam_pub_geo{};
void publish_camera_resources_locked()
{
    std::lock_guard<std::mutex> lock(g_cam_pub_m);
    g_cam_pub_n = 0;
    for (uint64_t r : g_camera_resources) if (g_cam_pub_n < 64) g_cam_pub[g_cam_pub_n++] = r;
    g_cam_pub_param = g.camera_param; g_cam_pub_table = g.camera_table; g_cam_pub_offset = g.camera_offset;
}
std::vector<WindowExtra> g_window_extras;
uint64_t g_window_extras_frame = UINT64_MAX;
// J2's own reads see the jittered (unwindowed) camera: windowed bytes the game's blocks
// now hold are mapped back, so camera search, continuity and tracking are unchanged.
void unwindow(uint8_t* bytes, size_t n)
{
    if (!g.jit.windowed) return;
    for (size_t o = 0; o + 64 <= n; o += 16)
        for (int l = 0; l < 2; ++l) {
            if (!std::memcmp(bytes + o, g.jit.wvp[l], 64)) { std::memcpy(bytes + o, g.jit.jvp[l], 64); break; }
            if (!std::memcmp(bytes + o, g.jit.winv[l], 64)) { std::memcpy(bytes + o, g.jit.jinv[l], 64); break; }
            if (g.jit.has_proj && !std::memcmp(bytes + o, g.jit.wproj[l], 64)) { std::memcpy(bytes + o, g.jit.jproj[l], 64); break; }
            if (l == 0 && g.jit.has_prev && !std::memcmp(bytes + o, g.jit.wprev, 64)) { std::memcpy(bytes + o, g.jit.prev, 64); break; }
            if (l == 0 && g_window_extras_frame == g.frame)
                for (const auto& x : g_window_extras)
                    if (!std::memcmp(bytes + o, x.written, 64)) { std::memcpy(bytes + o, x.jittered, 64); break; }
        }
}

// P is this camera's projection when P^-1 * VP is a rigid view (VP = P * V).
bool is_projection_of(const na::camera::Matrix& p, const na::camera::Matrix& vp)
{
    na::camera::Matrix pinv{}, v{};
    if (!na::camera::Invert(p, pinv)) return false;
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            double a = 0;
            for (int k = 0; k < 4; ++k) a += pinv[r * 4 + k] * vp[k * 4 + c];
            v[r * 4 + c] = a;
        }
    na::camera::Candidate cand{};
    return na::camera::RigidView(v, cand);
}

void remember_projection(const na::camera::Matrix& p, const uint8_t* exact, na::camera::Layout layout)
{
    auto& j = g.jit;
    const auto jp = neural_alias::jitter_projection(p, neural_alias::JitterSample{j.px[0], j.px[1]}, j.ew, j.eh);
    for (int l = 0; l < 2; ++l) {
        const auto L = l ? na::camera::Layout::ColumnMajor : na::camera::Layout::RowMajor;
        store_matrix(p, L, j.proj[l]);
        store_matrix(jp, L, j.jproj[l]);
        if (j.windowed) store_matrix(window_of(jp, double(j.ew) / g.win.w, double(j.eh) / g.win.h), L, j.wproj[l]);
    }
    std::memcpy(j.proj[layout == na::camera::Layout::RowMajor ? 0 : 1], exact, 64);
    j.has_proj = true;
}

// A camera block's bytes hold a VP + inverse at the learned offset: start this frame's jitter.
// Last main camera the jitter started from (a block outside the learned camera
// slot may start a frame only if it shows that same camera, not a light's).
struct { bool valid = false; na::camera::VpGeometry geo{}; int hand = 0; } g_jit_cam;

// Winding of a ViewProjection: the sign of the determinant of its x, y and w rows (3x3 part).
// A mirrored camera (a planar water / mirror reflection) has the opposite winding of the main
// camera in every engine, whatever its own convention (left- or right-handed): a universal
// tell, used once the main camera is known.
int handedness(const na::camera::Matrix& m)
{
    const double a = m[0], b = m[1], c = m[2], d = m[4], e = m[5], f = m[6], g3 = m[12], h = m[13], i = m[14];
    const double det = a * (e * i - f * h) - b * (d * i - f * g3) + c * (d * h - e * g3);
    return det > 0 ? 1 : det < 0 ? -1 : 0;
}
void remember_main_camera(const na::camera::Matrix& m)
{
    g_jit_cam.valid = na::camera::DecomposeViewProjection(m, g_jit_cam.geo);
    g_jit_cam.hand = handedness(m);
    std::lock_guard<std::mutex> lock(g_cam_pub_m);
    g_cam_pub_geo_valid = g_jit_cam.valid;
    g_cam_pub_geo = g_jit_cam.geo;
}

bool same_camera(const na::camera::Matrix& m)
{
    return g_jit_cam.valid && na::camera::ContinuesCamera(g_jit_cam.geo, m); // shared with the native DX11 provider
}

// A block from the camera slot starts this frame's jitter only if it continues the last main
// camera: a water reflection's mirrored camera (or a sky / light camera) can sit in the same slot
// and be bound earlier in the frame. Generous enough for real motion within one frame.
bool continues_main_camera(const na::camera::Matrix& m)
{
    na::camera::VpGeometry v{};
    if (!g_jit_cam.valid) return true;
    if (!na::camera::DecomposeViewProjection(m, v)) return false;
    if (g_jit_cam.hand && handedness(m) == -g_jit_cam.hand) return false; // mirrored: a reflection
    const auto& p = g_jit_cam.geo;
    double dot = 0, d2 = 0;
    for (int j = 0; j < 3; ++j) {
        dot += v.forward[j] * p.forward[j];
        d2 += (v.position[j] - p.position[j]) * (v.position[j] - p.position[j]);
    }
    return std::acos(std::clamp(dot, -1.0, 1.0)) <= 0.25 && d2 <= 25.0 * 25.0 && std::abs(v.sy - p.sy) <= 0.05 * std::abs(p.sy);
}

bool begin_jitter(uint64_t res, uint64_t off, const std::vector<uint8_t>& in_bytes, bool slot)
{
    const size_t n = in_bytes.size();
    const bool windowed = window_now();
    const uint32_t jw = windowed ? g.win.ew : g.rw, jh = windowed ? g.win.eh : g.rh; // extent the sample is taken at
    if (g.camera_offset < 0 || static_cast<uint64_t>(g.camera_offset) + 64 > n || !jw || !jh) return false;
    // jitter_batch has normalized this exact buffer range using the write ledger.
    const auto& bytes = in_bytes;
    for (auto layout : {na::camera::Layout::RowMajor, na::camera::Layout::ColumnMajor}) {
        const auto m = na::camera::LoadMatrix(bytes, static_cast<size_t>(g.camera_offset), layout);
        na::camera::Candidate c{};
        if (!na::camera::ViewProjection(m, c)) continue;
        if (!slot && !same_camera(m)) continue;
        if (slot && !continues_main_camera(m)) { ++g.stats.jitter_slot_other_camera; continue; }
        // The inverse at its learned position. A block from the camera slot must
        // carry it; another block (an earlier pass with a smaller constant buffer)
        // may start the frame from the ViewProjection alone, the inverse being
        // computed; the game's own inverse copy is adopted when the slot block shows it.
        const int64_t io = g.camera_offset + g.camera_inv_delta;
        const bool inv_here = io >= 0 && static_cast<uint64_t>(io) + 64 <= n;
        na::camera::Matrix inv{};
        if (inv_here) {
            inv = na::camera::LoadMatrix(bytes, static_cast<size_t>(io), layout);
            if (!na::camera::IsInversePair(m, inv)) {
                if (slot) continue;
                if (!na::camera::Invert(m, inv)) continue;
            }
        } else {
            if ((slot && g.camera_inv_delta != kDerivedInverse) || !na::camera::Invert(m, inv)) continue;
        }
        remember_main_camera(m);
        const uint32_t phases = windowed ? JitterPhasesFor(jw, g.win.w) : jitter_phases();
        neural_alias::JitterSample js = jitter_sample(++g.jit.phase, phases);
        if (!windowed) { // a folded scene's sample covers a whole block (core/fold_shading.hpp)
            const auto fold_block = g_fold.spacing.block;
            const auto fold_pick = g_fold.spacing.pick;
            js.x_pixels = js.x_pixels * fold_block.x * taa12_share(fold_block.x) + na::fold::KeptPixelCentring(fold_block.x, fold_pick.x);
            js.y_pixels = js.y_pixels * fold_block.y * taa12_share(fold_block.y) + na::fold::KeptPixelCentring(fold_block.y, fold_pick.y);
        }
        std::array<double, 16> src{};
        for (int i = 0; i < 16; ++i) src[i] = m[i];
        const auto jm = neural_alias::jitter_projection(src, js, jw, jh);
        na::camera::Matrix jvp{}, jinv{};
        for (int i = 0; i < 16; ++i) jvp[i] = jm[i];
        if (!na::camera::Invert(jvp, jinv)) return false;
        const double sx = windowed ? double(jw) / double(g.win.w) : 1.0, sy = windowed ? double(jh) / double(g.win.h) : 1.0;
        na::camera::Matrix wvp{}, winv{};
        if (windowed) {
            wvp = window_of(jvp, sx, sy);
            if (!na::camera::Invert(wvp, winv)) return false;
        }
        auto& j = g.jit;
        // The previous frame's camera bytes (games keep it for their own reprojection):
        // its windowed copy keeps those passes consistent with this frame's corner.
        const bool prev_ok = j.frame && j.frame + 1 == g.frame && j.layout == (layout == na::camera::Layout::RowMajor ? 0 : 1);
        if (prev_ok) std::memcpy(j.prev, j.vp[j.layout], 64);
        j.has_prev = prev_ok && windowed;
        if (j.has_prev) {
            const std::vector<uint8_t> pb(j.prev, j.prev + 64);
            store_matrix(window_of(na::camera::LoadMatrix(pb, 0, layout), sx, sy), layout, j.wprev);
            if (!std::memcmp(j.prev, bytes.data() + g.camera_offset, 64)) j.has_prev = false; // a still camera: the current VP
        }
        j.frame = g.frame;
        j.windowed = windowed;
        j.ew = jw;
        j.eh = jh;
        j.applied = false;
        j.res = res;
        j.off = off;
        j.px[0] = js.x_pixels;
        j.px[1] = js.y_pixels;
        j.layout = layout == na::camera::Layout::RowMajor ? 0 : 1;
        for (int l = 0; l < 2; ++l) {
            const auto L = l ? na::camera::Layout::ColumnMajor : na::camera::Layout::RowMajor;
            store_matrix(m, L, j.vp[l]);
            store_matrix(inv, L, j.inv[l]);
            store_matrix(jvp, L, j.jvp[l]);
            store_matrix(jinv, L, j.jinv[l]);
            if (windowed) {
                store_matrix(wvp, L, j.wvp[l]);
                store_matrix(winv, L, j.winv[l]);
            }
        }
        // Keep the bytes exactly as the game stored them for matching (float round trip).
        std::memcpy(j.vp[j.layout], bytes.data() + g.camera_offset, 64);
        if (inv_here && na::camera::IsInversePair(m, na::camera::LoadMatrix(bytes, static_cast<size_t>(io), layout)))
            std::memcpy(j.inv[j.layout], bytes.data() + io, 64);
        // The camera's separate projection (passes that multiply by P themselves): T * P.
        j.has_proj = false;
        const int64_t po = g.camera_proj_delta == INT64_MIN ? -1 : g.camera_offset + g.camera_proj_delta;
        if (po >= 0 && static_cast<uint64_t>(po) + 64 <= n) {
            const auto pm = na::camera::LoadMatrix(bytes, static_cast<size_t>(po), layout);
            if (is_projection_of(pm, m)) {
                remember_projection(pm, bytes.data() + po, layout);
            }
        }
        j.valid = true;
        return true;
    }
    return false;
}

// Projection window: matrices the game DERIVED from its camera (inverse projection,
// clip->UV / pixel transforms of VP or P, the inverse VP times a UV->clip transform, and
// the same of the previous VP) are rebased onto the windowed camera, in any bound block.
// Generic: core/projection_window.hpp derive_rebase recognises only screen-like transforms
// of THIS frame's camera (canonical values, rebuilt to float precision), so another
// camera, a camera pan or arbitrary data is never touched.
// Blocks already scanned for a separate projection without finding one: content hash per block.
std::map<std::pair<uint64_t, uint64_t>, uint64_t> g_p_scan_negative;
struct DerivedBase { na::camera::Matrix b{}, binv{}, bnew{}, bnewinv{}; const char* name = ""; };
struct DerivedBases { uint64_t frame = UINT64_MAX; uint32_t phase = 0; bool projection = false; int count = 0; DerivedBase base[3]; } g_derived;
void build_derived_bases()
{
    auto& d = g_derived;
    if (d.frame == g.frame && d.phase == g.jit.phase && d.projection == g.jit.has_proj) return;
    d.frame = g.frame;
    d.phase = g.jit.phase;
    d.projection = g.jit.has_proj;
    d.count = 0;
    const auto L = g.jit.layout ? na::camera::Layout::ColumnMajor : na::camera::Layout::RowMajor;
    auto add = [&](const uint8_t* orig, const uint8_t* rep, const char* name) {
        const std::vector<uint8_t> ob(orig, orig + 64), rb(rep, rep + 64);
        DerivedBase& x = d.base[d.count];
        x.b = na::camera::LoadMatrix(ob, 0, L);
        x.bnew = na::camera::LoadMatrix(rb, 0, L);
        x.name = name;
        if (na::camera::Invert(x.b, x.binv) && na::camera::Invert(x.bnew, x.bnewinv)) ++d.count;
    };
    add(g.jit.vp[g.jit.layout], g.jit.wvp[g.jit.layout], "VP");
    if (g.jit.has_proj) add(g.jit.proj[g.jit.layout], g.jit.wproj[g.jit.layout], "P");
    if (g.jit.has_prev) add(g.jit.prev, g.jit.wprev, "prevVP");
}
template <class JB>
void window_derived(const JB& k, std::vector<uint8_t>& view, std::vector<bool>& touched)
{
    build_derived_bases();
    const auto& d = g_derived;
    if (!d.count) return;
    const neural_alias::DerivedSpace space{double(g.win.w), double(g.win.h)};
    const size_t n = view.size();
    for (size_t o = 0; o + 64 <= n; o += 16) {
        if (touched[o / 16]) continue;
        // Cheap reject: a camera-derived matrix is never mostly zero or non-finite.
        const float* f = reinterpret_cast<const float*>(view.data() + o);
        int nz = 0;
        bool finite = true;
        for (int i = 0; i < 16; ++i) { if (!std::isfinite(f[i])) { finite = false; break; } if (f[i] != 0) ++nz; }
        if (!finite || nz < 4) continue;
        for (int l = 0; l < 2; ++l) {
            const auto L = l ? na::camera::Layout::ColumnMajor : na::camera::Layout::RowMajor;
            const auto m = na::camera::LoadMatrix(view, o, L);
            int form = 0, bi = 0;
            std::array<double, 16> out{};
            for (; bi < d.count && !form; ++bi) {
                const DerivedBase& x = d.base[bi];
                form = neural_alias::derive_rebase(m, x.b, x.binv, x.bnew, x.bnewinv, space, out);
            }
            if (!form) continue;
            --bi;
            uint8_t rep[64];
            na::camera::Matrix om{};
            for (int i = 0; i < 16; ++i) om[i] = out[i];
            store_matrix(om, L, rep);
            if (std::memcmp(rep, view.data() + o, 64) &&
                g.jitter_writes.Apply(k.res, k.off + o, view.data() + o, rep, [&] {
                    return na::observe::WriteBuffer(k.res, k.off + o, rep, 64) == 64;
                })) {
                ++g.stats.jitter_writes;
                if (form == 1) ++g.stats.window_derived_forward; else ++g.stats.window_derived_inverse;
                // First kinds seen, for the log: e.g. "inv(P)+272c".
                char tag[40];
                std::snprintf(tag, sizeof tag, "%s(%s)+%u%s ", form == 1 ? "scr" : "inv", d.base[bi].name,
                              static_cast<unsigned>(o), l ? "c" : "r");
                auto& note = g.stats.window_derived_note;
                const size_t used = std::strlen(note), add = std::strlen(tag);
                if (!std::strstr(note, tag) && used + add < sizeof note) std::memcpy(note + used, tag, add + 1);
            }
            touched[o / 16] = true;
            break;
        }
    }
}

// Projection window: a block holding ANOTHER copy of the main camera (same camera within
// same_camera's bounds, e.g. last frame's copy still bound, or the camera updated between passes
// while panning) gets the same jitter and window at its learned offsets, with its inverse and
// projection. Left full size, its draws land unpacked.
bool window_extra_camera(uint64_t res, uint64_t off, std::vector<uint8_t>& view)
{
    const size_t n = view.size();
    const int64_t vo = g.camera_offset;
    if (vo < 0 || static_cast<uint64_t>(vo) + 64 > n || !g.jit.ew || !g.jit.eh || !g.win.w || !g.win.h) return false;
    const auto L = g.jit.layout ? na::camera::Layout::ColumnMajor : na::camera::Layout::RowMajor;
    const auto m = na::camera::LoadMatrix(view, static_cast<size_t>(vo), L);
    na::camera::Candidate c{};
    if (!na::camera::ViewProjection(m, c) || !same_camera(m)) return false;
    const double sx = double(g.jit.ew) / g.win.w, sy = double(g.jit.eh) / g.win.h;
    const neural_alias::JitterSample js{g.jit.px[0], g.jit.px[1]};
    auto jittered = [&](const na::camera::Matrix& src) {
        std::array<double, 16> a{};
        for (int i = 0; i < 16; ++i) a[i] = src[i];
        const auto j = neural_alias::jitter_projection(a, js, g.jit.ew, g.jit.eh);
        na::camera::Matrix jm{};
        for (int i = 0; i < 16; ++i) jm[i] = j[i];
        return jm;
    };
    auto windowed = [&](const na::camera::Matrix& src) { return window_of(jittered(src), sx, sy); };
    if (g_window_extras_frame != g.frame) { g_window_extras.clear(); g_window_extras_frame = g.frame; }
    auto remember = [&](const na::camera::Matrix& w, const na::camera::Matrix& j, bool is_vp) {
        if (g_window_extras.size() >= 32) return;
        WindowExtra x{};
        store_matrix(w, L, x.written);
        store_matrix(j, L, x.jittered);
        x.vp = is_vp;
        g_window_extras.push_back(x);
    };
    auto put = [&](int64_t o, const na::camera::Matrix& mat) {
        uint8_t rep[64];
        store_matrix(mat, L, rep);
        if (g.jitter_writes.Apply(res, off + static_cast<uint64_t>(o), view.data() + o, rep, [&] {
                return na::observe::WriteBuffer(res, off + static_cast<uint64_t>(o), rep, 64) == 64;
            })) ++g.stats.jitter_writes;
    };
    const auto wm = windowed(m);
    na::camera::Matrix wminv{};
    if (!na::camera::Invert(wm, wminv)) return false;
    const auto jm = jittered(m);
    na::camera::Matrix jminv{};
    if (!na::camera::Invert(jm, jminv)) return false;
    put(vo, wm);
    remember(wm, jm, true);
    const int64_t io = vo + g.camera_inv_delta;
    if (io >= 0 && static_cast<uint64_t>(io) + 64 <= n &&
        na::camera::IsInversePair(m, na::camera::LoadMatrix(view, static_cast<size_t>(io), L))) { put(io, wminv); remember(wminv, jminv, false); }
    const int64_t po = g.camera_proj_delta == INT64_MIN ? -1 : vo + g.camera_proj_delta;
    if (po >= 0 && static_cast<uint64_t>(po) + 64 <= n) {
        const auto pm = na::camera::LoadMatrix(view, static_cast<size_t>(po), L);
        if (is_projection_of(pm, m)) put(po, windowed(pm));
    }
    ++g.stats.window_extra_cameras;
    if (g_camera_resources.size() < 64) { g_camera_resources.insert(res); publish_camera_resources_locked(); }
    return true;
}

// Replaces this frame's VP / inverse in the bound constant buffers of this batch.
// The frame's sample starts at the first block holding a VP + inverse at the
// learned offset (blocks of the learned camera slot are tried first); then every
// exact copy of that VP / inverse in ANY bound block of the batch is replaced,
// because an earlier pass (a depth pre-pass, often with its own root signature)
// must see the same jittered camera as the scene, or depth tests disagree.
void jitter_batch_impl(ID3D12CommandList* const* lists, UINT count);
// CPU cost of J1/window camera work on the game's submit thread.
void jitter_batch(ID3D12CommandList* const* lists, UINT count)
{
    LARGE_INTEGER a, b, f;
    QueryPerformanceCounter(&a);
    jitter_batch_impl(lists, count);
    QueryPerformanceCounter(&b);
    QueryPerformanceFrequency(&f);
    const uint64_t us = static_cast<uint64_t>((b.QuadPart - a.QuadPart) * 1000000 / f.QuadPart);
    g.stats.jitter_cpu_us += us;
    if (us > g.stats.jitter_cpu_max_us) g.stats.jitter_cpu_max_us = us;
}
void jitter_batch_impl(ID3D12CommandList* const* lists, UINT count)
{
    // Only while DLAA is producing frames: the previous game frame submitted one
    // (a batch without the scene must not count as "not running").
    const bool running = g.submitted_frame && g.frame == g.submitted_frame + 1;
    // Inline NGX parameters are fixed at recording. An earlier submitted camera
    // batch may start the sample; recording then freezes that choice. Never start
    // a new sample at submission after NGX already recorded zero jitter.
    // An engaged projection window draws every frame into the corner: it keeps jittering
    // (and windowing) through a frame without DLAA rather than show a full-size frame
    // on the windowed recordings' clipped targets.
    if (settings::ComparisonBaseline() || vpj_mode() || !g.jitter_on || !(taa12_share((std::max)(g_fold.spacing.block.x, g_fold.spacing.block.y)) > 0) || g.jitter_unseen || (g.inline_mode && g.inline_sample_locked && !g.jit.valid) ||
        g.camera_param < 0 || g.camera_offset < 0 || (!running && !window_now()) || !g.w ||
        (g_render_small.load(std::memory_order_relaxed) && g_small_stretch_streak.load(std::memory_order_relaxed) >= 3)) return;
    struct JB { uint64_t res, off; uint32_t size; bool slot, known; };
    // Every list of the batch is listed (cf65722: listing stopped at 256 blocks, so under
    // zooming later lists, camera copies included, were never seen: 31035 capped batches).
    // Blocks bound at the camera's own slot are all taken (bounded); the rest, which only
    // matter for exact copies in other root signatures, within a budget, resources that
    // carried the camera before first.
    std::map<std::pair<uint64_t, uint64_t>, JB> blocks;
    // fab5928 dropped 1500 blocks a frame to a budget and still missed 15 % of frames while
    // zooming. Read bounded observed ranges; one negative offset cannot exclude a component.
    constexpr size_t kSlotBlocks = 1024, kOtherBlocks = 4096;
    size_t slot_blocks = 0, other_blocks = 0, dropped = 0;
    for (UINT i = 0; i < count; ++i) {
        if (!lists[i]) continue;
        for (const auto& b : na::observe::ListRootConstantBuffers(lists[i])) {
            const bool slot = b.param == static_cast<uint32_t>(g.camera_param) && b.table == g.camera_table;
            const bool known = g_camera_resources.count(b.resource) != 0;
            const uint32_t sz = b.table && b.size ? b.size : kBlockBytes;
            const uint32_t bounded_size=(std::min)(sz,kMaxBlockRead);
            auto it = blocks.find({b.resource, b.offset});
            if (it != blocks.end()) {
                // One upload address can be bound through several CBV ranges.
                // A short first view must not hide a later camera/inverse.
                it->second.size=(std::max)(it->second.size,bounded_size);
                if (slot && !it->second.slot) { it->second.slot = true; ++slot_blocks; --other_blocks; }
                continue;
            }
            if (slot ? slot_blocks >= kSlotBlocks : other_blocks >= kOtherBlocks) { ++dropped; continue; }
            JB& k = blocks[{b.resource, b.offset}];
            k.res = b.resource;
            k.off = b.offset;
            k.size = bounded_size;
            k.slot = slot;
            k.known = known;
            if (slot) ++slot_blocks; else ++other_blocks;
        }
    }
    std::vector<const JB*> order;
    for (const auto& kv : blocks) order.push_back(&kv.second);
    std::stable_sort(order.begin(), order.end(), [](const JB* a, const JB* b) {
        return (a->slot ? 2 : a->known ? 1 : 0) > (b->slot ? 2 : b->known ? 1 : 0); });
    std::vector<uint8_t> bytes(kMaxBlockRead);
    // A windowed sample never carries over a Present: the next frame's camera starts its own.
    if (g.jit.valid && g.jit.windowed && g.jit.frame != g.frame && !g.inline_mode) { g.jit.valid = false; ++g.stats.window_stale_samples; }
    if (dropped) ++g.stats.jitter_blocks_capped;
    g.stats.jitter_blocks_dropped += dropped;
    g.stats.jitter_blocks_scanned += order.size();
    g.stats.jitter_slot_blocks += slot_blocks;
    // Read each bounded range once. A single-offset probe cannot exclude camera
    // copies elsewhere, nor standalone P/inverse/previous matrices. The cheap
    // byte comparisons below cover the whole range without a general solver.
    for (const JB* k : order) {
        const auto policy = k->known ? na::observe::BufferMapPolicy::Recover : na::observe::BufferMapPolicy::Observed;
        const uint32_t n = na::observe::ReadBuffer(k->res, k->off, bytes.data(), k->size, policy);
        if (n < 64) continue;
        std::vector<uint8_t> view(bytes.begin(), bytes.begin() + n);
        g.stats.jitter_rebased += g.jitter_writes.Normalize(k->res, k->off, view.data(), view.size());
        const auto holds = [&](const uint8_t (&m)[2][64]) {
            for (size_t o = 0; o + 64 <= n; o += 16)
                if (!std::memcmp(view.data() + o, m[0], 64) || !std::memcmp(view.data() + o, m[1], 64)) return true;
            return false;
        };
        if (g.jit.valid && !g.jit.has_proj) {
            // A depth/VP-only submission can start the sample before a separately
            // uploaded P is consumed. Reuse the existing projection/rigid-view
            // predicates to establish P for this exact camera, not a guessed offset.
            // Cost (the team 20cddb8 point 4): only 64-byte windows with the shape of a perspective
            // matrix (w row/column = 0,0,+-1,0 in either layout) reach the solver, and a block
            // whose exact bytes held no such window is not scanned again (any new upload changes
            // the bytes, so it is always scanned; a block holding a perspective-shaped window
            // is never cached, because a different camera sample could match it).
            uint64_t content = 1469598103934665603ull;
            for (uint32_t i = 0; i < n; ++i) { content ^= view[i]; content *= 1099511628211ull; }
            auto& seen = g_p_scan_negative[{k->res, k->off}];
            const bool skip = seen == content;
            if (skip) ++g.stats.jitter_p_scan_cached;
            const auto L = g.jit.layout ? na::camera::Layout::ColumnMajor : na::camera::Layout::RowMajor;
            const std::vector<uint8_t> vb(g.jit.vp[g.jit.layout], g.jit.vp[g.jit.layout] + 64);
            const auto vp = na::camera::LoadMatrix(vb, 0, L);
            const auto perspective_shape = [&](size_t o) {
                float f[16];
                std::memcpy(f, view.data() + o, 64);
                const auto one = [](float x) { return x == 1.0f || x == -1.0f; };
                return f[15] == 0.0f && ((one(f[11]) && f[3] == 0.0f && f[7] == 0.0f) || (one(f[14]) && f[12] == 0.0f && f[13] == 0.0f));
            };
            bool shaped = false;
            for (size_t o = 0; !skip && o + 64 <= n && !g.jit.has_proj; o += 16) {
                if (!perspective_shape(o)) continue;
                shaped = true;
                ++g.stats.jitter_p_scan_solved;
                for (auto PLayout : {na::camera::Layout::RowMajor, na::camera::Layout::ColumnMajor}) {
                    const auto p = na::camera::LoadMatrix(view, o, PLayout);
                    na::camera::Candidate candidate{};
                    if (na::camera::Projection(p, candidate) && is_projection_of(p, vp)) {
                        remember_projection(p, view.data() + o, PLayout);
                        break;
                    }
                }
            }
            if (!skip && !shaped) seen = content;
            if (g_p_scan_negative.size() > 16384) g_p_scan_negative.clear();
        }
        if (!g.jit.valid || !holds(g.jit.vp)) {
            // Projection window: EVERY copy of the main camera must be windowed, or the draws using it
            // land full size (a frame-old copy, or a camera updated between passes while panning).
            if (g.jit.valid && g.jit.windowed && window_extra_camera(k->res, k->off, view)) continue;
            const auto holds_one=[&](const uint8_t* m) {
                for(size_t o=0;o+64<=n;o+=16) if(!std::memcmp(view.data()+o,m,64)) return true;
                return false;
            };
            // Camera components can be uploaded separately. Finding the exact
            // known component is sufficient to patch it; requiring a VP beside
            // it silently skipped projection-only/inverse-only consumers.
            const bool component=g.jit.valid && (holds(g.jit.inv) ||
                (g.jit.has_proj && holds(g.jit.proj)) ||
                (g.jit.windowed && g.jit.has_prev && holds_one(g.jit.prev)));
            if (g.jit.valid && !component) { ++g.stats.other_camera_blocks; ++g.stats.jitter_blocks_probed_out; continue; }
            if (!g.jit.valid && !begin_jitter(k->res, k->off, view, k->slot)) continue;
        }
        if (k->slot) { // adopt the game's exact inverse bytes (they may differ from a computed inverse)
            const int64_t vo = g.camera_offset, io = vo + g.camera_inv_delta;
            if (io >= 0 && static_cast<uint64_t>(io) + 64 <= n && static_cast<uint64_t>(vo) + 64 <= n &&
                !std::memcmp(view.data() + vo, g.jit.vp[g.jit.layout], 64) && std::memcmp(view.data() + io, g.jit.inv[g.jit.layout], 64)) {
                const auto L = g.jit.layout ? na::camera::Layout::ColumnMajor : na::camera::Layout::RowMajor;
                if (na::camera::IsInversePair(na::camera::LoadMatrix(view, static_cast<size_t>(vo), L), na::camera::LoadMatrix(view, static_cast<size_t>(io), L)))
                    std::memcpy(g.jit.inv[g.jit.layout], view.data() + io, 64);
            }
            // ...and the camera's projection, if the frame started in a block without it.
            const int64_t po = g.camera_proj_delta == INT64_MIN ? -1 : vo + g.camera_proj_delta;
            if (!g.jit.has_proj && po >= 0 && static_cast<uint64_t>(po) + 64 <= n && static_cast<uint64_t>(vo) + 64 <= n &&
                !std::memcmp(view.data() + vo, g.jit.vp[g.jit.layout], 64)) {
                const auto L = g.jit.layout ? na::camera::Layout::ColumnMajor : na::camera::Layout::RowMajor;
                const auto vm = na::camera::LoadMatrix(view, static_cast<size_t>(vo), L);
                const auto pm = na::camera::LoadMatrix(view, static_cast<size_t>(po), L);
                if (is_projection_of(pm, vm)) {
                    remember_projection(pm, view.data() + po, L);
                }
            }
        }
        const bool w = g.jit.windowed;
        bool matched = false;
        std::vector<bool> touched(n / 16 + 1, false);
        for (size_t o = 0; o + 64 <= n; o += 16)
            for (int l = 0; l < 2; ++l) {
                const uint8_t* rep = nullptr;
                int kind = 0; // 1 vp, 2 inverse, 3 projection, 4 previous vp
                if (!std::memcmp(view.data() + o, g.jit.vp[l], 64)) { rep = w ? g.jit.wvp[l] : g.jit.jvp[l]; kind = 1; }
                else if (!std::memcmp(view.data() + o, g.jit.inv[l], 64)) { rep = w ? g.jit.winv[l] : g.jit.jinv[l]; kind = 2; }
                else if (g.jit.has_proj && !std::memcmp(view.data() + o, g.jit.proj[l], 64)) { rep = w ? g.jit.wproj[l] : g.jit.jproj[l]; kind = 3; ++g.stats.jitter_proj_writes; }
                else if (l == 0 && w && g.jit.has_prev && !std::memcmp(view.data() + o, g.jit.prev, 64)) { rep = g.jit.wprev; kind = 4; }
                if (rep && g.jitter_writes.Apply(k->res, k->off + o, view.data() + o, rep, [&] {
                    return na::observe::WriteBuffer(k->res, k->off + o, rep, 64, policy) == 64;
                })) {
                    ++g.stats.jitter_writes;
                    if (kind == 1) g.jit.applied = true;
                    if (w) {
                        if (kind == 1) { ++g.stats.window_vp_writes; g.win.last_frame = g.frame; }
                        else if (kind == 2) ++g.stats.window_inv_writes;
                        else if (kind == 3) ++g.stats.window_proj_writes;
                        else ++g.stats.window_prev_writes;
                    }
                }
                if (rep) { touched[o / 16] = true; matched = true; break; }
            }
        if (matched && g_camera_resources.size() < 64 && !g_camera_resources.count(k->res)) { g_camera_resources.insert(k->res); publish_camera_resources_locked(); }
        // Derived matrices live beside the camera (the blocks that hold it); scanning every
        // other block for them is what cost 1.2 ms a frame.
        if (w && (k->slot || matched)) window_derived(*k, view, touched);
        else if (w) ++g.stats.window_derived_skipped;
    }
    g.stats.jitter_patches = g.jitter_writes.Size();
    g.stats.jitter_patches_refused = g.jitter_writes.Refused();
}

// J1 coverage diagnostics: work drawn AFTER this frame's DLAA that still uses the
// jittered camera or the (jittered) scene depth gets the shake without DLAA
// resolving it (shimmer). Counted per list.
void count_post_dlaa(ID3D12CommandList* const* lists, UINT first, UINT count, na_object_id depth_id)
{
    const size_t lo = g.camera_offset >= 0 ? static_cast<size_t>(g.camera_offset) : 0;
    std::vector<uint8_t> bytes(64);
    for (UINT i = first; i < count; ++i) {
        if (!lists[i]) continue;
        if (depth_id && na::observe::ListReferences(lists[i], depth_id)) ++g.stats.post_depth_lists;
        if (g.camera_offset < 0) continue;
        for (const auto& b : na::observe::ListRootConstantBuffers(lists[i])) {
            const auto policy = g_camera_resources.count(b.resource) ? na::observe::BufferMapPolicy::Recover : na::observe::BufferMapPolicy::Observed;
            if (na::observe::ReadBuffer(b.resource, b.offset + lo, bytes.data(), 64, policy) != 64) continue;
            if (!std::memcmp(bytes.data(), g.jit.jvp[0], 64) || !std::memcmp(bytes.data(), g.jit.jvp[1], 64)) { ++g.stats.post_camera_lists; break; }
            if (g.jit.windowed && (!std::memcmp(bytes.data(), g.jit.wvp[0], 64) || !std::memcmp(bytes.data(), g.jit.wvp[1], 64))) {
                ++g.stats.post_camera_lists; ++g.stats.window_post_lists; break; // drawn on the full-size output with the corner camera
            }
        }
    }
}

// This frame's camera: a constant buffer holding a perspective ViewProjection
// together with its inverse, bound in this batch up to the scene list. Root CBVs
// and CBVs reached through descriptor tables both count (Anno binds its camera
// through a table). Lists that use the scene depth are searched first, then the
// rest; within that, the binding slot that held the camera last time leads.
struct CamDiag {
    size_t lists=0,binds=0,blocks=0,read=0,vp=0,cands=0;
    size_t learned_seen=0,learned_bounds=0,learned_shape=0,learned_inverse=0;
} g_cd;

struct Block {
    uint64_t resource = 0, offset = 0;
    uint32_t size = 0, param = 0, uses = 0, list_rank = 0;
    bool table = false;
};

std::atomic<bool> g_camera_input_diagnostic{false};
bool g_camera_input_dumped = false; // find_camera_scan holds g.m
void dump_camera_inputs(const std::vector<const Block*>& order, na_object_id depth)
{
    if (!g_camera_input_diagnostic.load(std::memory_order_relaxed) || g_camera_input_dumped || !na::capture::j2::Armed()) return;
    g_camera_input_dumped = true;
    constexpr size_t kMaxReadBytes = 16u * 1024u * 1024u;
    const uint64_t count = (std::min)(order.size(), size_t(1024));
    const uint64_t budget = kMaxReadBytes + (5 + 9 * count) * sizeof(uint64_t) + 4096;
    wchar_t dir[MAX_PATH]{}, path[MAX_PATH]{};
    if (!na::capture::MakeDir(L"camera-inputs", dir, MAX_PATH, true, budget)) return;
    const na::capture::CaptureWriteGuard guard(dir, budget, na::capture::CaptureWriteMode::TryOnly);
    if (!guard) return;
    swprintf_s(path, L"%s\\blocks.bin", dir);
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, path, L"wb") || !fp) return;
    // uint64 header: magic, version, frame, depth, count. Each block has nine
    // uint64 fields then its readable bytes: id, offset, declared size, parameter,
    // table, uses, list rank, bytes read, ordinal in the normal ranked search.
    // Capture beyond the normal search's 256 blocks/1KB to distinguish a missing
    // inverse from one outside the search budget. Still bounded to 16MB, no wait.
    const uint64_t header[]{0x314243414e, 1, g.frame, depth, count};
    std::fwrite(header, sizeof(header), 1, fp);
    std::vector<uint8_t> bytes(65536);
    size_t total = 0;
    for (size_t i = 0; i < count; ++i) {
        const auto& b = *order[i];
        const auto room = static_cast<uint32_t>((std::min)(bytes.size(), kMaxReadBytes - total));
        const uint32_t want = (std::min)(b.size, room);
        const uint32_t got = na::observe::ReadBuffer(b.resource, b.offset, bytes.data(), want);
        const uint64_t fields[]{b.resource, b.offset, b.size, b.param, b.table ? 1ull : 0ull, b.uses, b.list_rank, got, i};
        std::fwrite(fields, sizeof(fields), 1, fp);
        if (got) std::fwrite(bytes.data(), got, 1, fp);
        total += got;
    }
    std::fclose(fp);
    na::eventlog::Emit("camera_inputs", "frame=%llu blocks=%llu bytes=%zu path=%ls", (unsigned long long)g.frame,
                       (unsigned long long)count, total, path);
}

// Considered on every translated DX11 game; a block qualifies by content only
// (no game or executable name). The pixel
// constants of the scene-producing list carry the current world pose; the
// VP-only slot on the list reading the scene can lag that pose by a frame.
na::wwii::SceneCameraReceipt wwii_scene_camera(ID3D12CommandList* list, uint64_t color,
                                              uint64_t depth, uint32_t writes)
{
    if (!writes || !na::observe::ListRendersTo(list, color, depth)) return {};
    if (na::settings::Get().j2_camera.load(std::memory_order_relaxed) == 0) return {}; // never look for one
    const auto binds = na::observe::ListRootConstantBuffers(list);
    std::map<std::pair<uint64_t, uint64_t>, Block> candidates;
    for (const auto& b : binds) {
        if (!b.table || b.param != 0 || (b.size != 1280 && b.size != 1536)) continue;
        auto& block = candidates[{b.resource, b.offset}];
        block.resource = b.resource; block.offset = b.offset; block.size = b.size;
        ++block.uses;
    }
    if (candidates.empty()) return {};
    std::vector<const Block*> order;
    order.reserve(candidates.size());
    for (const auto& candidate : candidates) order.push_back(&candidate.second);
    constexpr size_t max_reads = 16;
    const size_t reads = std::min(order.size(), max_reads);
    std::partial_sort(order.begin(), order.begin() + reads, order.end(),
        [](const Block* a, const Block* b) { return a->uses > b->uses; });
    std::vector<uint8_t> bytes(1024);
    for (size_t i = 0; i < reads; ++i) {
        const auto& block = *order[i];
        bytes.resize(1024);
        bytes.resize(na::observe::ReadBuffer(block.resource, block.offset, bytes.data(), 1024));
        na::wwii::SceneCamera camera;
        if (na::wwii::DecodeSceneCamera(bytes, block.size, g.scene_w, g.scene_h, camera))
            return {g.frame, color, depth, writes, camera};
    }
    return {};
}

bool check_learned(const std::vector<uint8_t>& bytes, na::camera::Matrix* vp, bool* reversed)
{
    const size_t n = bytes.size();
    ++g_cd.learned_seen;
    if (g.camera_offset < 0 || static_cast<uint64_t>(g.camera_offset) + 64 > n) {++g_cd.learned_bounds;return false;}
    bool have_vp=false,have_inverse_bytes=false;
    for (auto layout : {na::camera::Layout::RowMajor, na::camera::Layout::ColumnMajor}) {
        const auto m = na::camera::LoadMatrix(bytes, static_cast<size_t>(g.camera_offset), layout);
        na::camera::Candidate c{};
        if (!na::camera::ViewProjection(m, c)) continue;
        have_vp=true;
        if (g.camera_inv_delta == kDerivedInverse) { // the game uploads no inverse: the ViewProjection is the slot's proof
            *vp = m;
            *reversed = c.reversed;
            return true;
        }
        for (int64_t d : {g.camera_inv_delta}) { // the learned inverse position (Anno: not adjacent)
            const int64_t off = g.camera_offset + d;
            if (off < 0 || static_cast<uint64_t>(off) + 64 > n) continue;
            have_inverse_bytes=true;
            if (na::camera::IsInversePair(m, na::camera::LoadMatrix(bytes, static_cast<size_t>(off), layout))) {
                *vp = m;
                *reversed = c.reversed;
                return true;
            }
        }
    }
    if(!have_vp)++g_cd.learned_shape;
    else if(!have_inverse_bytes)++g_cd.learned_bounds;
    else ++g_cd.learned_inverse;
    return false;
}

bool g_injected = false; // the camera found this frame carries J1's jitter (g.jit.px)

// Several blocks can hold a valid ViewProjection + inverse in the same frame: the main camera,
// a water reflection's mirrored camera, a sky camera, a light's. Ranking blocks by how often they
// are bound picks whichever dominates the frame's draws, which changes with where the player
// looks (Sniper: looking down at water or up at the sky alternated cameras: no camera, false cuts,
// unjittered frames, flicker; the tester 2026-11-01). Among the candidates the one most continuous with the
// last main camera wins (holding the matrix J1 jittered is only a tie-break).
struct CamPick {
    na::camera::Matrix vp{};
    bool reversed = false, injected = false;
    double score = 0;
    const Block* block = nullptr;
    int64_t offset = 0, inv_delta = 0, proj_delta = INT64_MIN;
};
bool holds_jittered(const std::vector<uint8_t>& bytes, size_t off)
{
    if (!g.jit.valid || off + 64 > bytes.size()) return false;
    if (!std::memcmp(bytes.data() + off, g.jit.jvp[0], 64) || !std::memcmp(bytes.data() + off, g.jit.jvp[1], 64)) return true;
    if (g_window_extras_frame == g.frame) // an extra windowed copy of the camera (same sample), already unwindowed
        for (const auto& x : g_window_extras)
            if (x.vp && !std::memcmp(bytes.data() + off, x.jittered, 64)) return true;
    return false;
}
double continuity(const na::camera::Matrix& m, bool injected)
{
    // Holding J1's jittered matrix is only a tie-break: J1 could have started on the wrong camera.
    const double bonus = injected ? -0.05 : 0.0;
    na::camera::VpGeometry v{};
    if (!g_jit_cam.valid) return bonus;
    if (!na::camera::DecomposeViewProjection(m, v)) return 1e9;
    const double mirrored = g_jit_cam.hand && handedness(m) == -g_jit_cam.hand ? 10.0 : 0.0; // a reflection's camera
    const auto& p = g_jit_cam.geo;
    double dot = 0, d2 = 0;
    for (int j = 0; j < 3; ++j) {
        dot += v.forward[j] * p.forward[j];
        d2 += (v.position[j] - p.position[j]) * (v.position[j] - p.position[j]);
    }
    return bonus + mirrored + std::acos(std::clamp(dot, -1.0, 1.0)) + std::sqrt(d2) / 25.0 + std::abs(v.sy - p.sy);
}
// First main camera without an inverse pair (2026-11-09, Call of Duty WWII through the DX11
// bridge: the scene's view-projection is uploaded with the camera translation removed and no
// inverse anywhere in the frame's constants, so the inverse-pair proof can never start the
// camera; `loose` only continues a camera that already exists). A ViewProjection in the
// scene list's most-used constant block that keeps the same slot and moves like one camera
// over consecutive scene frames is accepted as the first main camera. Any later inverse pair
// relearns the slot as before; the interloper rule still judges the result.
// VARIANT: camera/no-inverse
// The rule itself is shared with the native DX11 provider: providers/camera/camera_admission.hpp.
// The slot is logical (root parameter, table or not, block size, byte offset inside the block),
// never the physical buffer.
na::camera::StartWithoutInverse g_boot;
// Returns true when `c` (from block `o`, this frame) completes the streak.
bool boot_camera(const Block* o, const na::camera::Candidate& c)
{
    const na::camera::StartSlot slot{uint64_t(o->param) | (o->table ? uint64_t(1) << 32 : 0), 0, o->size, c.byte_offset};
    return g_boot.Judge(slot, c.matrix, g.frame);
}
// VARIANT: camera/scene-pair-ranking
struct SceneBallot {
    na::camera::scene::Selector selector;
    uint64_t frame = 0, source = 0;
    na::camera::Matrix winner{};
    bool withhold = false, contested = false;
    std::array<na::camera::scene::Key,4> bindings{};
    unsigned count = 0;
} g_ballot;

const CamPick* best_pick(const std::vector<CamPick>& v, bool rank, uint32_t w, uint32_t h)
{
    const CamPick* best = nullptr;
    for (const auto& c : v) if (!best || c.score < best->score) best = &c;
    if (rank && best && !best->injected && best->inv_delta != kDerivedInverse) {
        std::array<na::camera::scene::Choice,4> choices{};
        std::array<const CamPick*,4> picks{};
        unsigned n = 0;
        const auto add = [&](const CamPick& c) {
            const auto& b = *c.block;
            picks[n] = &c;
            choices[n++] = {{uint64_t(b.param) | (uint64_t(b.table) << 32), 0, b.size, uint64_t(c.offset)},
                            c.vp, b.uses, &c == best};
        };
        add(*best);
        for (const auto& c : v) if (&c != best && !c.injected && n < 4) add(c);
        const auto source = na::observe::LiveSelectionVersion();
        const auto decision = g_ballot.selector.Pick(na::camera::scene::Retired(false), source, g.frame, w, h, choices.data(), n);
        best = picks[decision.index];
        if (decision.withhold != g_ballot.withhold || decision.index)
            na::eventlog::Emit("camera_scene_vote", "api=dx12 frame=%llu candidates=%u selected=%u sites=%u withheld=%d",
                               (unsigned long long)g.frame, n, decision.index, decision.sites, decision.withhold ? 1 : 0);
        g_ballot.frame = g.frame;
        g_ballot.source = source;
        g_ballot.winner = best->vp;
        g_ballot.withhold = decision.withhold;
        g_ballot.contested = n > 1;
        g_ballot.count = n;
        for (unsigned i = 0; i < n; ++i) g_ballot.bindings[i] = choices[i].key;
    }
    if (best && best != &v.front()) ++g.stats.camera_alternatives;
    if (v.size() > 1) ++g.stats.camera_contested;
    return best;
}

bool pose_of(const na::camera::Matrix& m, na::j2::CameraPose* p)
{
    na::camera::VpGeometry geo{};
    if (!na::camera::DecomposeViewProjection(m, geo) || !(geo.sy > 0)) return false;
    p->position = geo.position; p->forward = geo.forward; p->fov = 2.0 * std::atan(1.0 / geo.sy);
    return true;
}
bool is_interloper(const na::camera::Matrix& m)
{
    na::j2::CameraPose p;
    return pose_of(m, &p) && g.interlopers.IsInterloper(p);
}
bool find_camera_scan(ID3D12CommandList* const* lists, UINT scene, na_object_id depth_id, na::camera::Matrix* vp, bool* reversed);

// ---- Smear test ----
// One button press runs a fixed sequence of DLAA variants on whatever is on screen, each for
// ~2.5 s, and captures 8 consecutive frames at the end of each into its own folder:
//   0 normal, 1 no motion, 2 current frame only (DLSS told to trust this frame everywhere),
//   3 no sharpening, 4 DLSS preset L (a fresh feature; the run's preset otherwise), 5 the game's
//   motion texture forced (best encoding so far, even before it is proven), 6 normal again.
// Comparing a moving surface across them separates history blending (2 sharp, others not),
// wrong motion (1 vs 0 vs 5), the preset (4) and sharpening (3) from the input itself
// (each capture's colour plane = the game's own frame). Only the DLAA (native) path applies
// the variants; the picture visibly changes while it runs.
struct SmearTest {
    std::atomic<bool> requested{false};
    bool running = false;
    int mode = 0;
    uint64_t evals = 0;
    bool capturing = false;
    wchar_t base[MAX_PATH]{};
    char status[200]{};
    ComPtr<ID3D12Resource> ones; // R16_FLOAT rw x rh, all 1 (NPSR): bias-current-colour everywhere
    ComPtr<ID3D12DescriptorHeap> rtv;
    uint32_t ones_w = 0, ones_h = 0;
    bool ones_ready = false;
};
SmearTest g_smear;
constexpr const char* kSmearModes[] = {"0-normal", "1-no-motion", "2-current-frame-only", "3-no-sharpening",
                                       "4-preset-L", "5-game-motion-forced", "6-normal-again"};
constexpr int kSmearModeCount = 7;
constexpr uint64_t kSmearSettle = 150, kSmearBurst = 8, kSmearTimeout = 600;
int smear_mode() { return g_smear.running ? g_smear.mode : -1; }
void smear_status(const char* what)
{
    std::snprintf(g_smear.status, sizeof g_smear.status, "%s", what);
}
// Once per native DLAA evaluation, before it is recorded (g.m held).
void smear_step()
{
    if (g_smear.requested.exchange(false) && !g_smear.running) {
        const auto frames = static_cast<uint32_t>(kSmearModeCount * kSmearBurst);
        if (na::capture::MakeDir(L"smear", g_smear.base, MAX_PATH, true, na::capture::EstimateCaptureBytes(frames))) {
            g_smear.running = true; g_smear.mode = 0; g_smear.evals = 0; g_smear.capturing = false;
            na::eventlog::Emit("smear_test", "start dir=%ls", g_smear.base);
        } else smear_status("Smear test: the captures folder could not be created.");
    }
    if (!g_smear.running) return;
    ++g_smear.evals;
    char st[200];
    const auto prev = na::capture::j2::GetStats();
    const bool writer_idle = prev.written + prev.discarded + prev.errors >= prev.recorded; // the last burst is on disk: 8 free slots
    if (!g_smear.capturing && g_smear.evals >= kSmearSettle && !na::capture::j2::Armed() && (writer_idle || g_smear.evals >= kSmearSettle + kSmearTimeout)) {
        wchar_t dir[MAX_PATH];
        swprintf_s(dir, L"%s\\%hs", g_smear.base, kSmearModes[g_smear.mode]);
        CreateDirectoryW(dir, nullptr);
        na::capture::j2::Request(static_cast<uint32_t>(kSmearBurst), dir);
        g_smear.capturing = true;
    } else if (g_smear.capturing && (!na::capture::j2::Armed() || g_smear.evals >= kSmearSettle + kSmearTimeout)) {
        const auto cs = na::capture::j2::GetStats();
        na::eventlog::Emit("smear_test", "mode=%s recorded=%u written=%u dropped_busy=%u evals=%llu", kSmearModes[g_smear.mode],
                           cs.recorded, cs.written, cs.dropped_busy, static_cast<unsigned long long>(g_smear.evals));
        ++g_smear.mode; g_smear.evals = 0; g_smear.capturing = false;
        if (g_smear.mode >= kSmearModeCount) {
            g_smear.running = false;
            na::eventlog::Emit("smear_test", "done dir=%ls", g_smear.base);
            smear_status("Smear test finished. Exit the game and run Results.");
            return;
        }
    }
    std::snprintf(st, sizeof st, "Smear test running: step %d of %d (%s). Keep the view still.", g_smear.mode + 1, kSmearModeCount,
                  kSmearModes[g_smear.mode] + 2);
    smear_status(st);
}
// The all-ones bias mask, created and cleared once per size in `l`; NPSR when it returns true.
bool smear_ones(ID3D12GraphicsCommandList* l, uint32_t rw, uint32_t rh)
{
    if (g_smear.ones_ready && g_smear.ones_w == rw && g_smear.ones_h == rh) return true;
    g_smear.ones.Reset(); g_smear.ones_ready = false;
    if (!g_smear.rtv) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
        if (FAILED(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_smear.rtv)))) return false;
    }
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = rw; rd.Height = rh; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R16_FLOAT; rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (FAILED(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                 IID_PPV_ARGS(&g_smear.ones))))
        return false;
    const auto h = g_smear.rtv->GetCPUDescriptorHandleForHeapStart();
    g.device->CreateRenderTargetView(g_smear.ones.Get(), nullptr, h);
    const float one[4] = {1.f, 1.f, 1.f, 1.f};
    l->ClearRenderTargetView(h, one, 0, nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {g_smear.ones.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    l->ResourceBarrier(1, &b);
    g_smear.ones_w = rw; g_smear.ones_h = rh; g_smear.ones_ready = true;
    return true;
}
// The scan, then the interloper rule: a known second camera is never the main camera (the frame
// then keeps the last main camera, no history reset); every chosen camera updates the rule.
// `judged` receives the committed rule updated by this camera; the caller commits it only when
// the frame enters history (with the tracker), so a failed attempt teaches it nothing.
bool find_camera(ID3D12CommandList* const* lists, UINT scene, na_object_id depth_id, na::camera::Matrix* vp, bool* reversed,
                 na::j2::InterloperFilter* judged)
{
    *judged = g.interlopers;
    if (camera_setting() == 0) return false; // never look for one: no block is read
    if (!find_camera_scan(lists, scene, depth_id, vp, reversed)) return false;
    na::j2::CameraPose p;
    if (!pose_of(*vp, &p)) return true;
    const uint64_t learned_before = judged->Learned();
    const auto verdict = judged->Judge(p, g.frame);
    if (judged->Learned() != learned_before)
        na::eventlog::Emit("camera_interloper", "learned known=%u pos=%.4g,%.4g,%.4g fov=%.4g", judged->KnownCount(),
                           p.position[0], p.position[1], p.position[2], p.fov);
    if (verdict != na::j2::InterloperFilter::Verdict::Interloper) return true;
    ++g.stats.camera_interlopers;
    const uint64_t r = judged->Rejected();
    if (r == 1 || r % 256 == 0) // one line per 256: the menu flips several times a second
        na::eventlog::Emit("camera_interloper", "rejected n=%llu pos=%.4g,%.4g,%.4g fov=%.4g", static_cast<unsigned long long>(r),
                           p.position[0], p.position[1], p.position[2], p.fov);
    return false;
}
bool find_camera_scan(ID3D12CommandList* const* lists, UINT scene, na_object_id depth_id, na::camera::Matrix* vp, bool* reversed)
{
    g_cd = {};
    g_injected = false;
    // Lists to search: the scene list, then earlier lists using the depth, then the others.
    std::vector<std::pair<uint32_t, UINT>> order_lists;
    for (int i = static_cast<int>(scene); i >= 0; --i) {
        if (!lists[i]) continue;
        const uint32_t rank = static_cast<UINT>(i) == scene ? 0u : (na::observe::ListReferences(lists[i], depth_id) ? 1u : 2u);
        order_lists.push_back({rank, static_cast<UINT>(i)});
    }
    std::stable_sort(order_lists.begin(), order_lists.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::map<std::pair<uint64_t, uint64_t>, Block> blocks;
    for (const auto& ol : order_lists) {
        const auto binds = na::observe::ListRootConstantBuffers(lists[ol.second]);
        if (binds.empty()) continue;
        ++g_cd.lists;
        g_cd.binds += binds.size();
        for (const auto& b : binds) {
            Block& k = blocks[{b.resource, b.offset}];
            if (!k.uses) {
                k.resource = b.resource;
                k.offset = b.offset;
                k.size = b.table && b.size ? b.size : kBlockBytes;
                k.param = b.param;
                k.table = b.table;
                k.list_rank = ol.first;
            }
            k.size=(std::max)(k.size,b.table && b.size ? b.size : kBlockBytes);
            ++k.uses;
        }
    }
    std::vector<const Block*> order;
    order.reserve(blocks.size());
    for (const auto& kv : blocks) order.push_back(&kv.second);
    const auto learned = [](const Block* b) { return g.camera_param >= 0 && b->param == static_cast<uint32_t>(g.camera_param) && b->table == g.camera_table; };
    std::stable_sort(order.begin(), order.end(), [&](const Block* a, const Block* b) {
        if (learned(a) != learned(b)) return learned(a);
        if (a->list_rank != b->list_rank) return a->list_rank < b->list_rank;
        return a->uses > b->uses;
    });
    dump_camera_inputs(order, depth_id);
    if (order.size() > kMaxBlocks) order.resize(kMaxBlocks);
    g_cd.blocks = order.size();
    std::vector<uint8_t> bytes(kMaxBlockRead);
    const auto read_block = [&](const Block* o, na::camera::Snapshot& s, bool recovering = false) {
        const uint32_t want = o->size < kMaxBlockRead ? o->size : kMaxBlockRead;
        const auto policy = recovering || g_camera_resources.count(o->resource)
            ? na::observe::BufferMapPolicy::Recover : na::observe::BufferMapPolicy::Observed;
        const uint32_t n = na::observe::ReadBuffer(o->resource, o->offset, bytes.data(), want, policy);
        if (n < 128) return false;
        ++g_cd.read;
        // An in-process read at submission time, inside the submitting call:
        // its scope is known (FindMatrices rejects snapshots without one).
        s.session = s.epoch = 1;
        s.submission = s.content_version = g.frame;
        s.resource = o->resource;
        s.base_offset = 0; // offsets are relative to the block
        s.complete = s.lifetime_valid = s.constants = true;
        s.sync = na::camera::Sync::AppSyncUnknown;
        s.bytes.assign(bytes.begin(), bytes.begin() + n);
        unwindow(s.bytes.data(), s.bytes.size());
        return true;
    };
    const uint32_t width = g.scene_w ? g.scene_w : g.w, height = g.scene_h ? g.scene_h : g.h;
    const bool viewport_pair = camera_setting() == 1 && vpj_mode() && !window_now() && !window_frame_now() && width && height;
    const bool rank = viewport_pair && fold_frame_mode() != na::fold::Mode::Off &&
                      na::settings::Get().referee_enabled.load(std::memory_order_relaxed);
    // 1. The learned slot: every block bound there this frame is a candidate (bounded).
    std::vector<CamPick> picks;
    for (const Block* o : order) {
        if (!learned(o) || picks.size() >= 8) break;
        na::camera::Snapshot s{};
        if (!read_block(o, s)) continue;
        CamPick c;
        if (!check_learned(s.bytes, &c.vp, &c.reversed)) continue;
        c.injected = holds_jittered(s.bytes, static_cast<size_t>(g.camera_offset));
        c.offset = g.camera_offset;
        c.inv_delta = g.camera_inv_delta;
        if (viewport_pair && !c.injected && !na::camera::scene::Fits(c.vp, width, height)) continue;
        c.score = continuity(c.vp, c.injected);
        c.block = o;
        if (is_interloper(c.vp)) { ++g.stats.camera_interloper_picks; continue; } // the main camera may be among the others
        picks.push_back(c);
    }
    // Revisit the other offsets during a contest. An uncontested learned
    // camera keeps the existing fast path.
    const bool contest = rank && !picks.empty() && g_ballot.frame + 1 >= g.frame &&
                         g_ballot.source == na::observe::LiveSelectionVersion() &&
                         (g_ballot.contested || g_ballot.withhold);
    std::vector<CamPick> fallback;
    if (contest) fallback.swap(picks);
    if (const CamPick* p = picks.empty() ? nullptr : best_pick(picks, rank, width, height)) {
        ++g.stats.camera_learned_hits;
        *vp = p->vp;
        *reversed = p->reversed;
        g_injected = p->injected;
        return true;
    }
    // 2. A full search; a few candidates are compared the same way before the slot is relearned.
    struct BlockNote { uint32_t param, size, uses, read; bool table; uint32_t vp, inv, proj, view; uint64_t resource,offset; };
    std::vector<BlockNote> notes;
    CamPick loose;               // a ViewProjection WITHOUT its inverse that continues the main camera
    bool have_loose = false;     // (accepted for this frame only; the slot is not relearned from it)
    bool boot_seen = false;      // the first ViewProjection of the best-ranked block was judged this frame
    bool have_boot = false;      // ... and completed its streak: the first main camera
    CamPick boot;
    const auto scan_block = [&](const Block* o, bool recovering) {
        na::camera::Snapshot s{};
        const bool read_ok = read_block(o, s, recovering);
        const bool noted = !recovering && notes.size() < 12;
        if (noted) notes.push_back({o->param, o->size, o->uses, read_ok ? static_cast<uint32_t>(s.bytes.size()) : 0u, o->table, 0, 0, 0, 0,o->resource,o->offset});
        if (!read_ok) return;
        const auto scan = na::camera::FindMatrices(s);
        g_cd.cands += scan.candidates.size();
        for (const auto& c : scan.candidates) {
            if (noted) {
                BlockNote& bn = notes.back();
                if (c.kind == na::camera::Kind::ViewProjection) { ++bn.vp; if (c.has_inverse_pair) ++bn.inv; }
                else if (c.kind == na::camera::Kind::Projection) ++bn.proj;
                else ++bn.view;
            }
            if (c.kind == na::camera::Kind::ViewProjection) {
                ++g_cd.vp;
                if (viewport_pair && !na::camera::scene::Fits(c.matrix, width, height) &&
                    !holds_jittered(s.bytes, static_cast<size_t>(c.byte_offset))) continue;
            }
            if (!recovering && c.kind == na::camera::Kind::ViewProjection && !c.has_inverse_pair && !boot_seen && !g_jit_cam.valid && !is_interloper(c.matrix)) {
                boot_seen = true; // the best-ranked block's first camera-shaped matrix, once per frame
                if (boot_camera(o, c)) {
                    boot.vp = c.matrix; boot.reversed = c.reversed; boot.injected = holds_jittered(s.bytes, static_cast<size_t>(c.byte_offset));
                    boot.block = o; boot.offset = static_cast<int64_t>(c.byte_offset); boot.inv_delta = kDerivedInverse;
                    have_boot = true;
                }
            }
            if (!recovering && c.kind == na::camera::Kind::ViewProjection && !c.has_inverse_pair && g_jit_cam.valid) {
                // Why a lone matrix in the camera's direction was not taken: it has another lens (the log's other_lens).
                na::camera::VpGeometry seen{};
                if (na::camera::ContinuesButForLens(g_jit_cam.geo, c.matrix, &seen)) {
                    ++g.stats.camera_other_lens;
                    g.stats.camera_other_lens_sx = static_cast<float>(seen.sx); g.stats.camera_other_lens_sy = static_cast<float>(seen.sy);
                    g.stats.camera_lens_sx = static_cast<float>(g_jit_cam.geo.sx); g.stats.camera_lens_sy = static_cast<float>(g_jit_cam.geo.sy);
                }
            }
            if (!recovering && c.kind == na::camera::Kind::ViewProjection && !c.has_inverse_pair && !have_loose && same_camera(c.matrix) && !is_interloper(c.matrix)) {
                loose.vp = c.matrix;
                loose.reversed = c.reversed;
                loose.injected = holds_jittered(s.bytes, static_cast<size_t>(c.byte_offset));
                loose.block = o;
                have_loose = true;
            }
            if (c.kind != na::camera::Kind::ViewProjection || !c.has_inverse_pair) continue;
            if (is_interloper(c.matrix)) { ++g.stats.camera_interloper_picks; continue; } // never relearn the slot from it
            CamPick k;
            k.vp = c.matrix;
            k.reversed = c.reversed;
            k.block = o;
            k.offset = static_cast<int64_t>(c.byte_offset);
            k.inv_delta = static_cast<int64_t>(c.inverse_byte_offset) - static_cast<int64_t>(c.byte_offset);
            for (const auto& pc : scan.candidates)
                if (pc.kind == na::camera::Kind::Projection && pc.layout == c.layout && is_projection_of(pc.matrix, c.matrix)) {
                    k.proj_delta = static_cast<int64_t>(pc.byte_offset) - static_cast<int64_t>(c.byte_offset);
                    break;
                }
            k.injected = holds_jittered(s.bytes, static_cast<size_t>(c.byte_offset));
            k.score = continuity(k.vp, k.injected);
            picks.push_back(k);
            if (!rank || picks.size() >= 4) break;
        }
    };
    for (const Block* o : order) {
        if (picks.size() >= 4) break;
        if (contest && !g_ballot.withhold) {
            const uint64_t slot = uint64_t(o->param) | (uint64_t(o->table) << 32);
            bool seen = false;
            for (unsigned i = 0; i < g_ballot.count; ++i)
                seen |= g_ballot.bindings[i].slot == slot && g_ballot.bindings[i].count == o->size;
            if (!seen) continue;
        }
        scan_block(o, false);
    }
    if (contest && picks.empty()) {
        const auto* prior = best_pick(fallback, rank, width, height);
        *vp = prior->vp;
        *reversed = prior->reversed;
        g_injected = prior->injected;
        return true;
    }
    bool map_recovered = false;
    if (picks.empty() && !have_boot && !have_loose) {
        // An upload ring can be persistently mapped before Map observation is
        // ready. Retry the strongest bound ranges with a temporary CPU map.
        // Only an inverse pair can teach this path; normal picks keep priority.
        constexpr size_t kRecoveryBlocks = 32;
        for (size_t i = 0; i < (std::min)(order.size(), kRecoveryBlocks) && picks.size() < 4; ++i)
            scan_block(order[i], true);
        map_recovered = !picks.empty();
    }
    const CamPick* p = picks.empty() ? nullptr : best_pick(picks, rank, width, height);
    if (!p && have_boot) {
        // The first main camera, proven by persistence instead of an inverse pair. The slot is
        // learned from it so the next frames read it first; the tracker inverts it itself. The
        // streak is kept: a retry of this frame, or a lost next frame, resumes from it.
        ++g.stats.camera_bootstrapped;
        p = &boot;
    }
    if (!p && have_loose) {
        // The main camera's ViewProjection without an inverse beside it (a smaller per-view
        // block): the tracker inverts it itself; the inverse pair was only a validation, and
        // continuity with the last main camera validates it instead. The slot is left as learned.
        ++g.stats.camera_inverse_computed;
        *vp = loose.vp;
        *reversed = loose.reversed;
        g_injected = loose.injected; // VP-only blocks retain exact patched-sample provenance too
        return true;
    }
    if (!p) {
        // Why the camera was lost (diagnostics for frames like Sniper's steep views).
        if (!g_cd.read) ++g.stats.camera_lost_unread;
        else if (!g_cd.vp) ++g.stats.camera_lost_no_vp;
        else ++g.stats.camera_lost_no_inverse;
        if (g_cd.blocks >= kMaxBlocks) ++g.stats.camera_lost_capped;
        // What the frame held (the last loss only; the status log writes it).
        char* t = g.stats.camera_lost_evidence;
        size_t cap = sizeof g.stats.camera_lost_evidence;
        int n = std::snprintf(t, cap, "frame=%llu lists=%zu binds=%zu blocks=%zu read=%zu vp=%zu cands=%zu learned{param=%lld table=%d off=%lld inv=%lld checked=%zu bounds=%zu shape=%zu inverse=%zu} main_cam=%d blocks[param/table size uses read vp/inv/proj/view resource@offset]:",
                              static_cast<unsigned long long>(g.frame), g_cd.lists, g_cd.binds, g_cd.blocks, g_cd.read, g_cd.vp, g_cd.cands,
                              static_cast<long long>(g.camera_param), g.camera_table ? 1 : 0, static_cast<long long>(g.camera_offset),
                              static_cast<long long>(g.camera_inv_delta),g_cd.learned_seen,g_cd.learned_bounds,g_cd.learned_shape,g_cd.learned_inverse, g_jit_cam.valid ? 1 : 0);
        for (const auto& bn : notes) {
            if (n < 0 || static_cast<size_t>(n) >= cap) break;
            const int m = std::snprintf(t + n, cap - static_cast<size_t>(n), " %u/%d %u %u %u %u/%u/%u/%u %llu@%llu", bn.param, bn.table ? 1 : 0, bn.size, bn.uses, bn.read, bn.vp, bn.inv, bn.proj, bn.view,(unsigned long long)bn.resource,(unsigned long long)bn.offset);
            if (m < 0) break;
            n += m;
        }
        return false;
    }
    g.camera_offset = p->offset;
    g.camera_inv_delta = p->inv_delta;
    g.camera_proj_delta = p->proj_delta;
    g.stats.camera_proj_delta = g.camera_proj_delta == INT64_MIN ? 0 : g.camera_proj_delta;
    g.stats.camera_inv_delta = g.camera_inv_delta;
    ++g.stats.camera_scans;
    g.camera_param = static_cast<int64_t>(p->block->param);
    g.camera_table = p->block->table;
    if (map_recovered && g_camera_resources.size() < 64 && g_camera_resources.insert(p->block->resource).second)
        na::eventlog::Emit("camera_map_recovery", "resource=%llu param=%u table=%u offset=%llu",
                           static_cast<unsigned long long>(p->block->resource), p->block->param,
                           p->block->table ? 1u : 0u, static_cast<unsigned long long>(p->offset));
    publish_camera_resources_locked();
    g.stats.camera_offset = static_cast<uint64_t>(p->offset);
    *vp = p->vp;
    *reversed = p->reversed;
    g_injected = p->injected;
    return true;
}

na::motion::Mat4 to_mat4(const na::camera::Matrix& m)
{
    na::motion::Mat4 r{};
    for (int i = 0; i < 16; ++i) r.m[i] = static_cast<float>(m[i]);
    return r;
}

// Records the DLAA list for this frame. Returns false (nothing recorded worth
// submitting) when a precondition fails.
// inl: record INTO this game command list (inline insertion, during the game's
// recording) instead of J2's own list; *touched reports whether anything was
// recorded into it (the caller then restores the game's state).
// SE5 late-scene diagnostic. Records the first
// scene write after this frame's DLAA; note_late_frame logs it with what placed the DLAA.
void note_late_writer(ID3D12CommandList* list, uint64_t color, uint32_t skip_writes, uint32_t where, uint32_t writes)
{
    if (g.late_frame == g.frame) { g.late_writes += writes; return; }
    g.late_frame = g.frame; g.late_where = where; g.late_writes = writes; g.late_pso = 0; g.late_depth = false;
    std::vector<na::j2::ColorEvent> events;
    if (!list || !na::observe::ListColorEvents(list, color, events)) return;
    uint32_t seen = 0;
    for (const auto& e : events) {
        if (!e.write) continue;
        if (seen++ < skip_writes) continue;
        g.late_pso = e.producer; g.late_depth = e.with_depth; return;
    }
}
// A failure that can pass by itself (motion vectors that could not be built once, a list that was
// rejected once) used to stop DLAA or upscaling until the game was restarted. Those stops are tried
// again after a wait that grows (core/retry_ladder.hpp); three in a row and it stays stopped. Stops
// where the game's own drawing state could not be put back are NOT tried again: staying off is the
// safe answer there.
std::mutex g_latch_retry_m;
na::retry::Ladder g_latch_retry;
bool g_latch_retryable = false;
void note_retryable_latch(const char* what)
{
    std::lock_guard<std::mutex> lock(g_latch_retry_m);
    g_latch_retry.Fail(GetTickCount64());
    g_latch_retryable = true;
    na::eventlog::Emit("j2_session", "stopped what=\"%s\" failures_in_a_row=%u next=%s", what, g_latch_retry.failures,
                       g_latch_retry.GaveUp() ? "stays off (tried three times)" : "tried again after a wait");
}
// True when a retryable stop's wait is over (the caller clears the stop).
bool retryable_latch_due()
{
    std::lock_guard<std::mutex> lock(g_latch_retry_m);
    if (!g_latch_retryable) return false;
    bool retried = false;
    if (!g_latch_retry.MayRun(GetTickCount64(), &retried)) return false;
    g_latch_retryable = false;
    na::eventlog::Emit("j2_session", "trying again after a stop (try %u)", g_latch_retry.retries);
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

// WWII p7632 (2026-11-09): once inline DLAA engaged, the ResourceBarrier hook that calls this
// went from 2 us to ~100 us per call (250-620 ms/s of the translator thread; fps 105 -> 25-37).
// Per-phase wall time of this callback, windowed per status line (j2_inline_cost), so the
// expensive phase is named instead of inferred. A few calls per frame; two clock reads each phase.
enum InlineCostPhase : uint32_t { kIcPre = 0, kIcLock, kIcQuery, kIcMatch, kIcRecord, kIcAfter, kIcCamera, kIcEvaluate, kIcSetup, kIcCopies, kIcFlow, kIcTextures, kIcGameMotion, kIcMotion, kIcAO, kIcFinish, kIcCount };
std::atomic<uint64_t> g_ic_ticks[kIcCount]{}, g_ic_calls{0}, g_ic_deep{0}, g_ic_max{0};
inline uint64_t ic_now() { LARGE_INTEGER c; QueryPerformanceCounter(&c); return static_cast<uint64_t>(c.QuadPart); }
struct InlineCost {
    uint64_t t0 = ic_now(), last = t0, ticks[kIcCount]{};
    uint32_t cur = kIcPre;
    void mark(uint32_t next) { const uint64_t now = ic_now(); ticks[cur] += now - last; last = now; cur = next; }
    ~InlineCost()
    {
        const uint64_t now = ic_now();
        ticks[cur] += now - last;
        for (uint32_t i = 0; i < kIcCount; ++i) if (ticks[i]) g_ic_ticks[i].fetch_add(ticks[i], std::memory_order_relaxed);
        g_ic_calls.fetch_add(1, std::memory_order_relaxed);
        if (cur >= kIcQuery) g_ic_deep.fetch_add(1, std::memory_order_relaxed);
        const uint64_t total = now - t0;
        uint64_t m = g_ic_max.load(std::memory_order_relaxed);
        while (total > m && !g_ic_max.compare_exchange_weak(m, total, std::memory_order_relaxed)) {}
    }
};
thread_local InlineCost* t_ic = nullptr; // record()'s camera search and DLSS evaluate split out of "record"
struct InlineCostBind { InlineCost* prev; explicit InlineCostBind(InlineCost* c) : prev(t_ic) { t_ic = c; } ~InlineCostBind() { t_ic = prev; } };
// The game's own temporal anti-aliasing (core/temporal_aa.hpp, the same core as DX11's). Windows of consecutive traced
// frames feed the temporal-pass search; the scene list's constant blocks give the game's sample shift, in a camera
// matrix or as plain numbers; small boxes of the pictures tell what the pass holds. Its lock is a leaf: taken under g.m
// or g_trace.m, never the other way round.
constexpr uint64_t kTaaViewportPlace = 1; // the game's scene viewport, given to the number search as if it were a buffer
// Small boxes of a picture on their way back from the graphics card (core/temporal_aa_pictures.hpp): of a temporal pass,
// to see that it holds the picture, or of the scene picture, to measure how far it moved. Only while there is something
// to find out; read once the card is done with them, never waited for.
struct TaaBoxes12 {
    ComPtr<ID3D12Resource> buffer;
    uint32_t bytes = 0, pitch = 0, format = 0, w = 0, h = 0; // w 0: not taken
};
struct TaaShot12 {
    enum class Of : uint8_t { Nothing, Pass, Scene } of = Of::Nothing;
    uint64_t frame = 0, key = 0;
    double ours[2] = {0, 0};
    na::nr::native::RecordingLease lease; // the recording that copies them; it keeps the buffers and pictures alive
    TaaBoxes12 input, scene, out[na::taa::PictureCheck::kMaxSlots];
};
struct TaaObserver12 {
    std::mutex m;
    na::taa::FrameRecord rec;
    na::taa::TemporalPasses passes;
    na::taa::GameShift shift;
    na::taa::Schedule schedule{4};
    std::vector<na::taa::MatrixSpot> spots;
    std::vector<uint8_t> bytes;
    std::vector<na::observe::LiveBinding> binds; // the scene list's constant blocks, and those read (core RankBinds)
    na::taa::BlockRank rank;
    std::vector<na::taa::Block> blocks;
    uint64_t frames = 0;       // presents that reached the native trace
    uint64_t camera_frame = 0; // the last frame with the scene in it: its camera blocks were read where wanted
    uint64_t camera_reads = 0; // frames whose camera blocks were read
    uint64_t camera_us = 0, camera_us_max = 0, camera_timed = 0; // the camera reads' own cost on the submitting thread
    uint64_t said_key = 0;
    uint32_t said = 0;
    // DLAA working with the game's TAA (core Way: under it, over it or in its place): the route the last window found and
    // the way in force, decided at each present for the next frame (taa12_frame_end, g.m held).
    na::taa::RouteOne route;
    na::taa::RoutePlan plan;
    na::taa::PictureBook book;    // what the pictures of the game's temporal passes were found to hold
    na::taa::PictureCheck check;
    std::array<TaaShot12, 8> shots;
    na::taa::CameraShiftCheck cam_check;
    na::taa::RouteLedger ledger;  // the books, the same as DX11's (core/temporal_aa.hpp)
    na::taa::RouteNotice notice;  // the two pop-ups, the same as DX11's
    na::taa::RefereeFloor floor;  // taking the pass's place is a change of the picture: the Referee allows, keeps or takes it back
    bool book_changed = false;    // a comparison was settled: the route is chosen again at the frame's end
    bool pass_known = false;      // the last window saw a pass that blends the game's frames
    bool off = false;             // DLAA is switched off, and all of this rests (taa12_off)
    uint64_t shift_state = 0;     // what was known of the game's shift when the route was chosen: chosen again when that changes
    uint64_t seen_frames = 0;     // `frames` at the last frame end: the observer runs while it moves
    uint32_t still = 0;           // frame ends in a row on which it did not move
    uint64_t written_frame = 0;   // g.frame on which record() put DLAA's picture into the pass's output
    uint64_t under_frame = 0;     // or ran before the pass, told the game's shift
    uint64_t ready_frame = 0;     // the scene picture was ready for DLAA and kept back for the pass
    uint32_t under_missed = 0;    // frames in a row the ordinary hand-over never came while the pass read the scene
    uint64_t under_sig = 0;       // the route that count belongs to
    uint64_t last_qpc = 0;        // the last frame end, for the real frame interval (the five-FPS limit)
};
TaaObserver12& g_taa12 = *new TaaObserver12;
// For the menu (its own leaf lock: the menu never takes g.m): what DLAA does about the game's TAA, set at each present.
std::mutex g_taa12_status_m;
na::taa::RouteStatus g_taa12_status;
// For the threads that record the game's lists (its own leaf lock, taken only when the pass's own pipeline comes).
std::mutex g_taa12_route_m;
struct TaaRoute12 {
    na::taa::RouteOne route;
    na::taa::Way way = na::taa::Way::None;
    bool under_at_pass = false; // Under: the ordinary hand-over never comes in this game, the pass itself is the last moment
    uint64_t parts_frame = 0;
    uint32_t parts = 0;         // operations of the pass recorded on that frame
    uint64_t scene_frame = 0;   // the last frame the pass was recorded reading its picture
} g_taa12_route;
na::taa::Way taa12_way() { return na::taa::Way(g_taa12_way.load(std::memory_order_relaxed)); }
// The scene is handed over only at the game's temporal pass: every other hand-over waits. A frame whose pass never comes
// gets no DLAA, and after a few of those DLAA goes back to the ordinary hand-over.
bool taa12_holds() { return taa12_way() >= na::taa::Way::Cover; }

// At the scene list's submission or hand-over (g.m held): this frame's constant blocks. A learning or measuring frame
// reads the 16 blocks that stay bound for the most draws, one at each place (a camera's is bound for nearly all of them);
// other frames read only the places already followed.
void taa12_camera(ID3D12CommandList* const* lists, UINT scene, na_object_id color_id)
{
    if (!lists || !lists[scene] || !color_id) return;
    const uint64_t frame = g.frame;
    std::lock_guard<std::mutex> l(g_taa12.m);
    auto& shift = g_taa12.shift;
    if (g_taa12.camera_frame == frame) return;
    g_taa12.camera_frame = frame;
    if (!shift.WantAny(frame)) return;
    LARGE_INTEGER t0{}, t1{}, hz{};
    QueryPerformanceCounter(&t0);
    ComPtr<ID3D12Resource> colour;
    colour.Attach(na::observe::AcquireResource(color_id));
    if (!colour) return;
    const auto d = colour->GetDesc();
    const uint32_t w = uint32_t(d.Width), h = d.Height;
    if (!w || !h) return;
    // The binding place, not the buffer offset: a game writes its camera block at a new ring offset each frame.
    const auto block_of = [](const na::observe::LiveBinding& b, uint32_t n) {
        na::taa::Block k;
        k.buffer = uint64_t(b.resource);
        k.offset = b.offset;
        k.size = b.table ? b.size : 0; // a root buffer's is not known
        k.place = uint64_t(n) << 44 ^ uint64_t(b.param) << 33 ^ uint64_t(b.table) << 32 ^ (k.size ? k.size : 1024u);
        return k;
    };
    const bool all = shift.WantAll(frame);
    auto& t = g_taa12;
    na::observe::ListRootConstantBuffers(lists[scene], t.binds);
    t.rank.Clear();
    na::taa::RankBinds(t.binds, block_of, [&](uint64_t place) { return all || shift.WantPlace(place, frame); }, t.rank);
    t.rank.Top(na::taa::kBlocksRead, t.blocks);
    t.spots.clear();
    t.bytes.resize(na::taa::GameNumbers::kMaxBytes);
    bool read = false;
    for (const na::taa::Block& b : t.blocks) {
        const bool numbers = shift.numbers.WantPlace(b.place, frame), cameras = shift.cameras.WantPlace(b.place, frame);
        const uint32_t most = numbers ? 4096u : b.size ? 2048u : 1024u;
        const uint32_t n = na::observe::ReadBuffer(na_object_id(b.buffer), b.offset, t.bytes.data(), b.size ? (std::min)(b.size, most) : most);
        if (n < 8) continue;
        read = true;
        if (numbers) shift.numbers.Constants(frame, b.place, t.bytes.data(), n, w, h);
        if (cameras) na::taa::FindSpots(t.bytes.data(), n, b.place, t.spots);
    }
    if (shift.numbers.WantPlace(kTaaViewportPlace, frame)) { // a game may also move its viewport itself by a part of a pixel
        float corner[2] = {0, 0};
        if (na::observe::ListSceneCorner(lists[scene], corner)) {
            read = true;
            shift.numbers.Constants(frame, kTaaViewportPlace, corner, sizeof corner, w, h);
        }
    }
    if (read) ++g_taa12.camera_reads;
    // Our own sample is in the game's matrices only on the matrix route (J1 rewrites the camera block).
    const bool ours = !vpj_mode() && g.jitter_on && g.jit.valid && g.jit.applied;
    shift.cameras.Frame(frame, g_taa12.spots, w, h, ours, ours ? g.jit.px[0] : 0.0, ours ? g.jit.px[1] : 0.0);
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&hz);
    if (hz.QuadPart > 0) {
        const uint64_t us = uint64_t((t1.QuadPart - t0.QuadPart) * 1000000 / hz.QuadPart);
        g_taa12.camera_us += us;
        g_taa12.camera_us_max = (std::max)(g_taa12.camera_us_max, us);
        ++g_taa12.camera_timed;
    }
}

// DLAA is switched off (in the menu, or for the Loupe's picture without it): the game runs as it is, and nothing here is
// searched, traced or left out. What was learned stays for when it is on again.
bool taa12_off() { return !na::settings::EffectsReady() || !g.enabled.load(std::memory_order_relaxed) || Paused(); }

// g_taa12.m held: the route from what is known now, at a window's end (`now`: the observer's present count), or when a
// comparison of pictures or the search for the game's shift was settled in between.
void taa12_choose(uint64_t now, bool window_ended)
{
    auto& t = g_taa12;
    const bool shifting = t.shift.FromCameras() || t.shift.numbers.Proven();
    const uint64_t state = shifting ? 2 : t.shift.numbers.Still() ? 1 : 0;
    if (!window_ended && !t.book_changed && state == t.shift_state) return;
    t.book_changed = false;
    t.shift_state = state;
    const auto shift = t.shift.GetReport();
    const na::taa::RouteOne before = t.route;
    if (window_ended) t.book.Refresh(now, t.book.For(before.picture_key).kind == na::taa::PictureAnswer::Kind::Same);
    t.route = na::taa::RouteOneOf(t.passes, shift, t.book);
    t.pass_known = t.route.shader || t.passes.Best(false);
    const auto v = na::taa::Judge(t.passes, shift, t.route);
    if (window_ended) {
        t.schedule.Verdict(v.key);
        na::taa::WatchAfterWindow(t.schedule, before, t.route, now);
        t.ledger.NewWindow(); // a fresh window: a way that missed its pass may try again
    }
    if (v.key == t.said_key && !(window_ended && t.said < 2)) return;
    t.said_key = v.key;
    ++t.said;
    char line[1600];
    if (na::taa::Describe(line, sizeof line, "dx12", now, v, t.passes, shift, t.book) > 0)
        na::eventlog::Emit("taa_observe", "%s camera_reads=%llu camera_cost_us{avg=%llu max=%llu} numbers{windows=%u found=%d fit=%.3f unit=%s unrest=%.3f}", line,
                           static_cast<unsigned long long>(t.camera_reads),
                           static_cast<unsigned long long>(t.camera_timed ? t.camera_us / t.camera_timed : 0),
                           static_cast<unsigned long long>(t.camera_us_max), t.shift.numbers.windows(), int(t.shift.numbers.Proven()),
                           t.shift.numbers.fit(), t.shift.numbers.unit(), t.shift.numbers.unrest());
}

// g_trace.m held: one present that reached the native trace. Closes a finished window with its verdict and
// returns this present's number for the observer.
uint64_t taa12_present()
{
    std::lock_guard<std::mutex> l(g_taa12.m);
    const uint64_t now = ++g_taa12.frames;
    if (taa12_off()) { g_taa12.schedule.Rest(now); return now; }
    if (g_taa12.schedule.WindowEnded(now)) {
        if (!g_taa12.passes.EndWindow()) { g_taa12.schedule.Cut(now); return now; }
        taa12_choose(now, true);
        if (g_taa12.ledger.AnyInWindow()) {
            // Since the last window: what ran, why it did not, and the real frame interval with DLAA beside the one with
            // the game's own TAA alone.
            auto c = g_taa12.ledger.counts();
            c.blend_refused = g_taa12_hook_refused.exchange(0, std::memory_order_relaxed);
            c.blend_why = g_taa12_hook_why.load(std::memory_order_relaxed);
            char rl[1100];
            if (na::taa::RouteWindowText(rl, sizeof rl, c, g_taa12.ledger.Limit(), int(g_taa12.cam_check.holds())) > 0)
                na::eventlog::Emit("taa_route", "api=dx12 frame=%llu %s", static_cast<unsigned long long>(now), rl);
        }
        g_taa12.ledger.ClearWindow();
    }
    return now;
}
// g_trace.m held: whether `frame` falls in a window (the trace is armed two presents ahead: the first armed
// frame holds lists recorded before arming and is dropped).
bool taa12_due(uint64_t frame)
{
    std::lock_guard<std::mutex> l(g_taa12.m);
    return g_taa12.schedule.Trace(frame);
}
// g_trace.m held: the traced frame `now` into the observer, in submission order. Draws of the scene count only by
// their targets; those that can be a pass over the screen, dispatches and copies with their pictures.
// Returns whether the next frame is in the window too.
bool taa12_feed(uint64_t now, uint64_t presented, uint64_t color, uint64_t depth, uint32_t w, uint32_t h)
{
    std::lock_guard<std::mutex> l(g_taa12.m);
    auto& rec = g_taa12.rec;
    rec.Clear();
    const auto surface = [](const TraceIo& t, char fallback) {
        na::taa::Surface s;
        s.id = t.id;
        s.w = t.w;
        s.h = t.h;
        s.format = t.vfmt ? t.vfmt : t.fmt;
        s.binding = t.binding ? t.binding : fallback;
        return s;
    };
    for (const auto& op : g_trace.frame) {
        if (op.inferred || op.heap_indexing) ++rec.unseen;
        if (op.inferred || op.scene) {
            for (const auto& o : op.out) rec.TargetWritten(surface(o, 'r'));
            continue;
        }
        const auto kind = op.transfer ? na::taa::OpKind::Copy : op.compute ? na::taa::OpKind::Dispatch : na::taa::OpKind::Draw;
        if (!rec.Begin(kind, op.transfer ? 0 : op.pso, false)) continue;
        if (kind == na::taa::OpKind::Draw) rec.Vertices(op.vertices);
        for (const auto& i : op.in) rec.Read(surface(i, op.transfer ? 'c' : 's'));
        // The order taa12_writes numbers them in (RouteOne::slots).
        uint32_t picture_uavs = 0;
        for (const auto& o : op.out) {
            rec.Write(surface(o, op.transfer ? 'c' : op.compute ? 'u' : 'r'));
            if (o.binding == 'u') ++picture_uavs;
        }
        // An operation whose written pictures the game bound only after recording it (its table, read again at
        // submission, named other pictures than at the operation itself).
        if (op.late) {
            bool same = op.out.size() == op.out_rec.size();
            for (size_t k = 0; same && k < op.out.size(); ++k) same = op.out[k].id == op.out_rec[k].id;
            if (!same) rec.LateBound();
        }
        // Unordered writes the trace keeps no picture for (buffers): counted, so a pass writing them is not left out.
        if (op.uavs + op.root_uavs > picture_uavs) rec.OtherWrites(op.uavs + op.root_uavs - picture_uavs);
    }
    rec.unseen += g_trace.untraced;
    na::taa::FrameFacts f;
    f.frame = now;
    f.scene_color = color;
    f.scene_depth = depth;
    f.presented = presented;
    f.scene_w = w;
    f.scene_h = h;
    g_taa12.passes.Frame(f, rec);
    rec.Clear();
    return g_taa12.schedule.Trace(now + 1);
}

// ---- DLAA in, over or before the place of the game's temporal pass ----
// As on DX11: DLAA is told the whole of the sample shift that is in the picture. In the pass's place, its picture goes
// into the pass's output and the pass, the next operation of the recording, is left out; over it, the pass runs and
// DLAA's picture is copied over what it wrote; before it, DLAA runs at its ordinary hand-over and the pass receives its
// picture. The game keeps its own history either way. Whether DLAA was recorded is known before the pass is: on any
// frame it was not, the pass runs as the game recorded it, on that very frame, and nothing of DLAA reaches its output.

// The pictures and buffers the bound operation writes, in the order the trace records them (trace_fill_io).
struct TaaWrite12 {
    uint64_t id = 0; // 0: a buffer
    uint32_t w = 0, h = 0, format = 0;
    uint32_t descriptor = UINT32_MAX; // its place in the snapshot's tables (UINT32_MAX: a render target)
    bool plain = false;               // the whole of a single-sample picture's first level
    ComPtr<ID3D12Resource> resource;
};
// The game's temporal pass as bound when DLAA is put in or over its place: record() takes everything from here.
struct TaaPlace12 {
    struct Out {
        ComPtr<ID3D12Resource> resource;
        uint64_t id = 0;
        uint32_t state = 0, descriptor = UINT32_MAX;
    };
    Out out[na::taa::PictureCheck::kMaxSlots]; // DLAA's picture goes into each
    uint32_t outs = 0, w = 0, h = 0, format = 0;
    ComPtr<ID3D12Resource> input;              // the picture it blends, when that is not the scene picture
    uint64_t input_id = 0;
    bool input_is_scene = true, cover = false;
};
thread_local const TaaPlace12* t_taa12_place = nullptr; // this record() is at the game's temporal pass
// DLAA's picture is in the target of a render pass about to begin: that pass's first draw must be the game's temporal
// pass, and is left out.
struct TaaPending12 { uint64_t list = 0, recording = 0, target = 0, frame = 0; };
thread_local TaaPending12 t_taa12_pending;
// The game's temporal pass while its operation is being recorded: what is left to do right after it (in a render pass,
// after that pass ends: nothing but draws may run in one).
struct TaaPassNow12 {
    uint64_t list = 0, recording = 0; // 0: nothing
    bool cover = false, compare = false;
    TaaPlace12 place;
    std::vector<TaaWrite12> writes;
    ComPtr<ID3D12Resource> input, scene; // to compare: the picture it blends, and the scene picture when that is another
    uint64_t input_id = 0, scene_id = 0;
    uint32_t input_format = 0, scene_format = 0;
    std::shared_ptr<na::observe::NativeOperation> op;
};
thread_local TaaPassNow12 t_taa12_now;
// g.m held: the tables DLAA's place was read from at recording, checked when the list is submitted: the GPU reads them
// then, not when the operation was recorded (taa12_submitted).
struct TaaCommit12 {
    uint64_t list = 0, recording = 0, frame = 0;
    std::shared_ptr<na::observe::NativeOperation> op;
    struct Out { uint32_t descriptor; uint64_t id; };
    std::vector<Out> outs;
} g_taa12_commit;

void taa12_writes(const na::observe::NativeOperation& op, std::vector<TaaWrite12>& out)
{
    out.clear();
    uint32_t buffers = op.root_uavs;
    const auto picture = [&](const na::observe::OperationDescriptor& d, uint32_t view_format, bool whole, uint32_t descriptor) {
        const auto desc = d.resource->GetDesc();
        TaaWrite12 w;
        w.id = d.view.resource;
        w.w = uint32_t(desc.Width);
        w.h = desc.Height;
        w.format = view_format ? view_format : uint32_t(desc.Format);
        w.descriptor = descriptor;
        w.plain = whole && desc.SampleDesc.Count == 1;
        w.resource = d.resource;
        out.push_back(std::move(w));
    };
    for (uint32_t i = 0; i < op.descriptors.size(); ++i) {
        const auto& d = op.descriptors[i];
        if (!d.used || !d.resource || d.view.kind != NA_DESC_UAV) continue;
        if (d.resource->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) { ++buffers; continue; }
        const auto& u = d.view.uav;
        picture(d, d.view.explicit_view ? uint32_t(u.Format) : 0,
                !d.view.explicit_view || (u.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D && !u.Texture2D.MipSlice && !u.Texture2D.PlaneSlice), i);
    }
    for (const auto& d : op.colors) {
        if (!d.resource) continue;
        const auto& r = d.view.rtv;
        picture(d, d.view.explicit_view ? uint32_t(r.Format) : 0,
                !d.view.explicit_view || (r.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D && !r.Texture2D.MipSlice && !r.Texture2D.PlaneSlice), UINT32_MAX);
    }
    out.resize(out.size() + buffers);
}

// The pictures one plain copy moves between (the DX11 route's rule, native_d3d11/shared_resources.cpp).
DXGI_FORMAT taa12_copy_family(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SNORM: case DXGI_FORMAT_R8G8B8A8_SINT:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_SINT:
        return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT: return DXGI_FORMAT_R32G32B32A32_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_UINT:
        return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    default: return f;
    }
}
// The format DLAA writes its picture in for the pass's output, given that output's view: the stored values are the same
// ones, so an encoded (sRGB) view's picture is written as stored.
DXGI_FORMAT taa12_store_format(uint32_t view)
{
    const DXGI_FORMAT f = typed(DXGI_FORMAT(view));
    return f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? DXGI_FORMAT_R8G8B8A8_UNORM : f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ? DXGI_FORMAT_B8G8R8A8_UNORM : f;
}

// g_taa12.m held: a refusal at the hand-over on an engaged frame, for the window line.
void taa12_refused(const char* why) { g_taa12.ledger.Refused(g.frame, why); }
// The same from a thread recording the game's lists (no lock held). Returns false.
bool taa12_refuse(const char* why)
{
    std::lock_guard<std::mutex> l(g_taa12.m);
    g_taa12.ledger.Refused(g_taa12_frame.load(std::memory_order_relaxed), why);
    return false;
}

// What the pictures of a temporal pass hold is known: the route is chosen again at the frame's end (g_taa12.m held).
void taa12_settle_pictures(uint64_t key, const na::taa::PictureAnswer& a)
{
    if (g_taa12.book.Set(key, a, g_taa12.frames)) g_taa12.book_changed = true;
    na::eventlog::Emit("taa_pictures", "api=dx12 frame=%llu pass=%llu pictures=%s slots=%x frames=%u middle_difference=%.3f why=\"%s\"",
                       static_cast<unsigned long long>(g_taa12_frame.load(std::memory_order_relaxed)), static_cast<unsigned long long>(g_taa12.route.shader),
                       a.kind == na::taa::PictureAnswer::Kind::Same ? "same" : "different", a.slots, g_taa12.check.samples(), g_taa12.check.last().median, a.why);
}
// The boxes of one picture's first level, in `state` in `l`, to CPU-readable memory. `keep` holds what the copy uses.
bool taa12_take_boxes(ID3D12GraphicsCommandList* l, ID3D12Resource* r, uint32_t state, uint32_t view_format, TaaBoxes12& b,
                      std::vector<ComPtr<ID3D12Resource>>& keep)
{
    b.w = b.h = 0;
    if (!l || !r || !g.device) return false;
    const auto d = r->GetDesc();
    const uint32_t texel = na::taa::TexelBytes(view_format), w = uint32_t(d.Width), h = d.Height;
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1 || !texel || !na::taa::PicturesFit(w, h)) return false;
    constexpr uint32_t kAlign = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    const uint32_t pitch = (texel * na::taa::kAtlasW + kAlign - 1) / kAlign * kAlign, bytes = pitch * na::taa::kAtlasH;
    if (!b.buffer || b.bytes < bytes) {
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = bytes;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        b.buffer.Reset();
        if (FAILED(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&b.buffer)))) return false;
        b.bytes = bytes;
    }
    std::vector<D3D12_RESOURCE_BARRIER> bars;
    const UINT kSource = D3D12_RESOURCE_STATE_COPY_SOURCE;
    if (state != kSource) { addsub(bars, r, 0, state, kSource); flush(l, bars); }
    D3D12_TEXTURE_COPY_LOCATION from{}, to{};
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    from.pResource = r;
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.pResource = b.buffer.Get();
    to.PlacedFootprint.Footprint = {DXGI_FORMAT(view_format), na::taa::kAtlasW, na::taa::kAtlasH, 1, pitch};
    for (uint32_t i = 0; i < na::taa::kBoxes; ++i) {
        const auto p = na::taa::PlaceOf(i, w, h);
        const D3D12_BOX box{p.x, p.y, 0, p.x + na::taa::kBoxSize, p.y + na::taa::kBoxSize, 1};
        l->CopyTextureRegion(&to, p.ax, p.ay, 0, &from, &box);
    }
    if (state != kSource) { addsub(bars, r, 0, kSource, state); flush(l, bars); }
    keep.push_back(b.buffer);
    // The screen's own picture stays out: a resolution change fails while it is held, and the game's pass in this very
    // list needs it as long as the copy does.
    if (!trace_is_presented(uint64_t(na::observe::IdOf(r)))) keep.emplace_back(r);
    b.pitch = pitch;
    b.format = view_format;
    b.w = w;
    b.h = h;
    return true;
}
TaaShot12* taa12_free_shot()
{
    for (auto& s : g_taa12.shots) if (s.of == TaaShot12::Of::Nothing) return &s;
    return nullptr;
}
bool taa12_keep_shot(ID3D12GraphicsCommandList* l, TaaShot12& s, std::vector<ComPtr<ID3D12Resource>>&& keep)
{
    s.lease = na::nr::native::RetainRecording(l, std::make_shared<std::vector<ComPtr<ID3D12Resource>>>(std::move(keep)));
    if (s.lease) return true;
    s.input = s.scene = {};
    for (auto& o : s.out) o = {};
    return false;
}
// record() (g.m held): the scene picture as the game drew it (our copy of it, readable), before DLAA, on the frames its
// movement is measured on. `ours`: our own shift in it.
void taa12_scene_boxes(ID3D12GraphicsCommandList* l, const double ours[2])
{
    std::lock_guard<std::mutex> lock(g_taa12.m);
    auto& numbers = g_taa12.shift.numbers;
    if (!numbers.Measuring(g.frame)) return;
    TaaShot12* s = taa12_free_shot();
    std::vector<ComPtr<ID3D12Resource>> keep;
    if (!s || !taa12_take_boxes(l, g.color_in.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, uint32_t(g.color_format), s->scene, keep) ||
        !taa12_keep_shot(l, *s, std::move(keep))) {
        numbers.Lost(g.frame);
        return;
    }
    s->of = TaaShot12::Of::Scene;
    s->frame = g.frame;
    s->ours[0] = ours[0];
    s->ours[1] = ours[1];
}
// At a frame's end: what has arrived, oldest first (g.m and g_taa12.m held).
void taa12_read_shots()
{
    using Of = TaaShot12::Of;
    auto& t = g_taa12;
    for (;;) {
        TaaShot12* s = nullptr;
        for (auto& x : t.shots) if (x.of != Of::Nothing && (!s || x.frame < s->frame)) s = &x;
        if (!s) return;
        const bool arrived = s->lease.Completed();
        if (!arrived && g.frame < s->frame + 120) return;
        TaaBoxes12* const all[] = {&s->input, &s->scene, &s->out[0], &s->out[1], &s->out[2], &s->out[3]};
        static_assert(na::taa::PictureCheck::kMaxSlots == 4);
        na::taa::Boxes read[6];
        bool lost = !arrived; // its list was thrown away, or has not run for two seconds
        for (size_t i = 0; i < 6 && !lost; ++i) {
            if (!all[i]->w) continue;
            void* data = nullptr;
            const D3D12_RANGE range{0, SIZE_T(all[i]->pitch) * na::taa::kAtlasH}, nothing{0, 0};
            if (FAILED(all[i]->buffer->Map(0, &range, &data))) { lost = true; break; }
            if (!na::taa::ReadBoxes(read[i], data, all[i]->pitch, all[i]->format, all[i]->w, all[i]->h)) lost = true;
            all[i]->buffer->Unmap(0, &nothing);
        }
        if (s->of == Of::Scene) {
            if (lost || !read[1].ok()) t.shift.numbers.Lost(s->frame);
            else t.shift.numbers.Picture(s->frame, std::move(read[1]), s->ours[0], s->ours[1]);
        } else if (lost || !read[0].ok()) t.check.Lost();
        else {
            const na::taa::Boxes* outs[na::taa::PictureCheck::kMaxSlots] = {};
            for (uint32_t k = 0; k < na::taa::PictureCheck::kMaxSlots; ++k) if (read[2 + k].ok()) outs[k] = &read[2 + k];
            na::taa::PictureAnswer a;
            if (t.check.Add(s->key, read[0], outs, na::taa::PictureCheck::kMaxSlots, read[1].ok() ? &read[1] : nullptr, a))
                taa12_settle_pictures(s->key, a);
        }
        s->of = Of::Nothing;
        s->lease = {};
        for (auto* b : all) {
            b->w = b->h = 0;
            if (!arrived) { b->buffer.Reset(); b->bytes = 0; } // the card may still write it: never used again
        }
    }
}
// The state a picture is in for a read by the operation just recorded in `l`. False: not known.
bool taa12_read_state(ID3D12GraphicsCommandList* l, uint64_t id, uint32_t* state)
{
    const auto known = na::observe::ListStateSub(l, na_object_id(id), 0, state);
    if (known == na::observe::StateLookup::Unavailable) return false;
    if (known == na::observe::StateLookup::Absent && !na::observe::KnownSubStateOnQueueNow(g.queue.Get(), na_object_id(id), 0, state)) return false;
    return *state != 0; // the common state may have been promoted by the read
}
// After the game's temporal pass (no copies of ours in between): the picture it blended and those it wrote.
void taa12_compare(ID3D12GraphicsCommandList* l, TaaPassNow12& now) noexcept
{
    try {
        const na::observe::HostWorkScope host;
        std::lock_guard<std::mutex> lock(g.m);
        if (g.latched || !g.device || !g.queue) return;
        std::lock_guard<std::mutex> tl(g_taa12.m);
        const auto& r = g_taa12.route;
        TaaShot12* s = taa12_free_shot();
        if (!s || (!r.check && !r.confirm)) return;
        const auto unread = [&] {
            if (g_taa12.check.Unread(r.picture_key, g.frame))
                taa12_settle_pictures(r.picture_key, {na::taa::PictureAnswer::Kind::Different, 0, "its pictures could not be read (their size, colour format, state or memory)", true});
        };
        std::vector<ComPtr<ID3D12Resource>> keep;
        // Both states before the first copy is recorded.
        uint32_t state = 0, scene_state = 0;
        if (!taa12_read_state(l, now.input_id, &state) || (now.scene && !taa12_read_state(l, now.scene_id, &scene_state))) { unread(); return; }
        const bool taken = taa12_take_boxes(l, now.input.Get(), state, now.input_format, s->input, keep) &&
                           (!now.scene || taa12_take_boxes(l, now.scene.Get(), scene_state, now.scene_format, s->scene, keep));
        uint32_t outs = 0;
        for (uint32_t k = 0; taken && k < now.writes.size() && k < na::taa::PictureCheck::kMaxSlots; ++k) {
            const auto& w = now.writes[k];
            if (!w.id || !w.plain || w.w != r.w || w.h != r.h) continue;
            const uint32_t want = w.descriptor == UINT32_MAX ? uint32_t(D3D12_RESOURCE_STATE_RENDER_TARGET) : uint32_t(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            const auto known = na::observe::ListStateSub(l, na_object_id(w.id), 0, &state);
            if (known == na::observe::StateLookup::Unavailable || (known == na::observe::StateLookup::Known && state != want)) continue;
            if (taa12_take_boxes(l, w.resource.Get(), want, w.format, s->out[k], keep)) ++outs;
        }
        if (outs && taa12_keep_shot(l, *s, std::move(keep))) {
            s->of = TaaShot12::Of::Pass;
            s->frame = g.frame;
            s->key = r.picture_key;
            g_taa12.check.Sent(s->key, s->frame);
            return;
        }
        // Copies already in the game's list need their memory until it has run, though nobody reads them: the recording
        // keeps it, and this place starts over with memory of its own.
        if (!keep.empty()) taa12_keep_shot(l, *s, std::move(keep));
        *s = {};
        if (!outs) unread();
    } catch (...) {
    }
}

// Submission (g.m held) of the list holding the pass DLAA took the place of: the GPU reads its tables now, not when it
// was recorded. They must still name the pictures DLAA's went into; otherwise this frame's went into others than the
// pass's, and that pass is not taken over again (RouteLedger::LateBound).
void taa12_submitted()
{
    TaaCommit12 c = std::move(g_taa12_commit);
    g_taa12_commit = {};
    if (!c.op || !na::observe::RefreshNativeOperation(*c.op)) return; // nothing written since the operation was recorded
    for (const auto& o : c.outs) {
        if (o.descriptor >= c.op->descriptors.size()) continue;
        const auto& d = c.op->descriptors[o.descriptor];
        bool same = d.view.kind == NA_DESC_UAV && uint64_t(d.view.resource) == o.id;
        if (same && d.view.explicit_view)
            same = d.view.uav.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D && !d.view.uav.Texture2D.MipSlice && !d.view.uav.Texture2D.PlaneSlice;
        if (same) continue;
        uint64_t shader = 0;
        {
            std::lock_guard<std::mutex> l(g_taa12.m);
            g_taa12.ledger.LateBound(g_taa12.route);
            shader = g_taa12.route.shader;
        }
        na::eventlog::Emit("taa_route", "api=dx12 frame=%llu late_binding shader=%llu recorded=%llu submitted=%llu why=\"%s\"",
                           static_cast<unsigned long long>(g.frame), static_cast<unsigned long long>(shader),
                           static_cast<unsigned long long>(o.id), static_cast<unsigned long long>(d.view.resource),
                           "the game filled in the temporal pass's bindings after recording it: DLAA's picture went into another picture than the pass's on this frame");
        return;
    }
}

// g.m and g_taa12.m held: how DLAA works on the frame after `frame`: the same questions as on DX11 (RouteLedger::Decide),
// plus whether this frame trace still runs. Our own sample follows on the next frame. `was`, `delivered`: the way that
// frame ran and whether DLAA delivered. `under_reached`: DLAA ran before the pass, or there was no pass.
void taa12_engage(uint64_t frame, na::taa::Way was, bool delivered, bool under_reached)
{
    using na::taa::Way;
    auto& t = g_taa12;
    const auto& r = t.route;
    na::taa::EngageAsk a;
    a.dlaa_on = !t.off;
    a.trace_running = t.still < 2;
    a.shift_live = t.shift.Live();
    a.shift_quiet = t.shift.Quiet();
    a.shift_stands = t.shift.Stands();
    a.dlaa_ready = g.submitted_frame && frame < g.submitted_frame + 120;
    t.plan = t.floor.Ask(t.ledger.Decide(a, r, frame), r, delivered && was >= Way::Cover, na::referee_ledger::GameTaa{1});
    const Way way = t.plan.way;
    if (t.ledger.Settle(t.plan, was, r))
        na::eventlog::Emit("taa_route", "api=dx12 frame=%llu way=%s why=\"%s\" shader=%llu %s outputs=%u{%llu,%llu,%llu,%llu}%s slots=%x parts=%u in=%ux%u/%u out=%ux%u/%u role=%u camera_holds_shift=%d",
                           static_cast<unsigned long long>(frame), way == Way::None ? "none" : na::taa::WayName(way), t.plan.why ? t.plan.why : "",
                           static_cast<unsigned long long>(r.shader), r.compute ? "cs" : "draw", r.output_count,
                           static_cast<unsigned long long>(r.outputs[0]), static_cast<unsigned long long>(r.outputs[1]),
                           static_cast<unsigned long long>(r.outputs[2]), static_cast<unsigned long long>(r.outputs[3]), r.any_output ? "+" : "",
                           r.slots, r.parts, r.in_w, r.in_h, r.in_format, r.w, r.h, r.format, unsigned(r.role), int(t.cam_check.holds()));
    // Before the pass, DLAA runs at its ordinary hand-over. A game where that one never comes while the pass reads the
    // scene picture gets it at the pass itself, the last moment.
    const uint64_t sig = r.shader && way == Way::Under ? na::taa::RouteLedger::Signature(r) : 0;
    if (sig != t.under_sig) { t.under_sig = sig; t.under_missed = 0; }
    else if (sig && t.under_missed < 8) t.under_missed = under_reached ? 0 : t.under_missed + 1;
    {
        std::lock_guard<std::mutex> rl(g_taa12_route_m);
        g_taa12_route.route = r;
        g_taa12_route.way = way;
        g_taa12_route.under_at_pass = sig && t.under_missed >= 8;
    }
    g_taa12_early.store(way >= Way::Cover || (sig && t.under_missed >= 8), std::memory_order_relaxed);
    g_taa12_way.store(uint8_t(way), std::memory_order_relaxed);
    g_taa12_compute.store(r.compute, std::memory_order_relaxed);
    g_taa12_vertices.store(r.vertices, std::memory_order_relaxed);
    // The pass is met at its own operation while there is something to do there.
    g_taa12_pass.store(r.shader && a.dlaa_on && (way != Way::None || r.check) ? r.shader : 0, std::memory_order_relaxed);
    g_taa12_share.store(uint32_t(way) | uint32_t(r.game_shifts) << 8 | (std::min)(t.shift.GetReport().cycle, 0xffffu) << 16, std::memory_order_relaxed);
    g_taa12_quiet.store(a.dlaa_on && t.shift.WantQuiet(frame + 1), std::memory_order_relaxed);
    na::observe::SetSceneCornerWanted(a.dlaa_on && t.shift.numbers.WantPlace(kTaaViewportPlace, frame + 1));
    switch (t.notice.Frame(way != Way::None, delivered, r.asked_before ? 0 : r.shader, a.dlaa_ready && !r.check)) {
    case na::taa::RouteNotice::Event::Adjusting:
        na::notice::Post(na::taa::kNoticeAdjusting, na::notice::kMaxMs);
        na::eventlog::Emit("taa_notice", "api=dx12 frame=%llu posted=adjusting shader=%llu", static_cast<unsigned long long>(frame),
                           static_cast<unsigned long long>(r.shader));
        break;
    case na::taa::RouteNotice::Event::Successful:
        na::notice::Post(na::taa::kNoticeSuccessful, 3000);
        na::eventlog::Emit("taa_notice", "api=dx12 frame=%llu posted=successful way=%s delivered_in_a_row=%u", static_cast<unsigned long long>(frame),
                           na::taa::WayName(way), na::taa::kNoticeDelivered);
        break;
    case na::taa::RouteNotice::Event::Ended:
        na::notice::End();
        na::eventlog::Emit("taa_notice", "api=dx12 frame=%llu ended why=\"%s\"", static_cast<unsigned long long>(frame),
                           t.plan.why && t.plan.why[0] ? t.plan.why : "DLAA let go of the game's temporal pass");
        break;
    default:
        break;
    }
    std::lock_guard<std::mutex> sl(g_taa12_status_m);
    g_taa12_status = t.ledger.Status(frame, r, t.plan);
}

// End of frame `frame` (g.m held, before it advances): the pictures that came back, what DLAA did about the game's TAA on
// it, its real frame interval, and how DLAA works on the next frame.
void taa12_frame_end(uint64_t frame)
{
    using na::taa::Way;
    auto& t = g_taa12;
    std::lock_guard<std::mutex> l(t.m);
    const Way was = taa12_way();
    if (g_taa12_commit.op && g_taa12_commit.frame + 2 < frame) g_taa12_commit = {}; // its list was thrown away
    taa12_read_shots();
    if (taa12_off()) {
        t.last_qpc = 0;
        t.seen_frames = t.frames;
        t.still = 0;
        if (t.off) return;
        t.off = true;
        taa12_engage(frame, was, false, false);
        return;
    }
    t.off = false;
    if (t.camera_frame == frame) t.shift.EndFrame(frame, t.pass_known, t.route.shader && !t.route.check);
    t.schedule.Seen(t.frames, t.camera_frame == frame, t.shift.Live(), 3); // the trace is armed two presents ahead (taa12_due)
    const bool under_ran = t.under_frame == frame, written = t.written_frame == frame;
    na::taa::RouteFrame f;
    f.way = was;
    f.held = t.ready_frame == frame;
    f.written = written;
    f.delivered = was == Way::Under ? under_ran
                : written && (g_taa12_replaced_frame.load(std::memory_order_relaxed) == frame || g_taa12_covered_frame.load(std::memory_order_relaxed) == frame);
    bool pass_came = false;
    {
        std::lock_guard<std::mutex> rl(g_taa12_route_m);
        pass_came = g_taa12_route.scene_frame == frame;
        f.miss_why = was == Way::Under || g.submitted_frame == frame || pass_came
                         ? (g.stats.reason[0] ? g.stats.reason : "DLAA was not handed the scene on this frame")
                   : g_taa12_route.parts_frame == frame ? "the game's temporal pass did not read the scene picture on this frame"
                                                        : "the game's temporal pass was not drawn on this frame";
    }
    {
        LARGE_INTEGER now{}, hz{};
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&hz);
        if (t.last_qpc && hz.QuadPart > 0)
            t.ledger.Interval(double(uint64_t(now.QuadPart) - t.last_qpc) * 1000.0 / double(hz.QuadPart), f.delivered, was != Way::None);
        t.last_qpc = uint64_t(now.QuadPart);
    }
    t.ledger.EndFrame(frame, f);
    if (t.ledger.AskRecheck()) {
        // The game changed something the way relied on (its TAA setting, its pictures, TAA turned off): a window now,
        // not at the next scheduled one. The trace is armed two presents ahead (taa12_due), hence three.
        t.schedule.Soon(t.frames, 3);
        na::eventlog::Emit("taa_route", "api=dx12 frame=%llu recheck missed=%u why=\"%s\"", static_cast<unsigned long long>(frame),
                           na::taa::RouteLedger::kStepMisses, t.ledger.LastMiss());
    }
    // The observer must still be running: its presents stop when the scene picture is not DLAA's at the screen's size.
    t.still = t.frames != t.seen_frames ? 0u : t.still + 1;
    t.seen_frames = t.frames;
    taa12_choose(t.frames, false);
    taa12_engage(frame, was, f.delivered, under_ran || !pass_came);
}

// The device goes away and the frame count starts over (g.m held): everything seen of this game's TAA is seen anew.
void taa12_reset()
{
    auto& t = g_taa12;
    std::lock_guard<std::mutex> l(t.m);
    t.rec.Clear();
    t.passes = {};
    t.shift = {};
    t.schedule = na::taa::Schedule{4};
    t.route = {};
    t.plan = {};
    t.book = {};
    t.check = {};
    for (auto& s : t.shots) s = {};
    t.cam_check = {};
    t.ledger = {};
    t.notice.Reset();
    t.floor.Release(na::referee_ledger::GameTaa{1});
    t.book_changed = t.pass_known = t.off = false;
    t.frames = t.camera_frame = t.shift_state = t.seen_frames = 0;
    t.written_frame = t.under_frame = t.ready_frame = t.under_sig = t.last_qpc = 0;
    t.still = t.under_missed = 0;
    g_taa12_commit = {};
    g_taa12_way.store(0, std::memory_order_relaxed);
    g_taa12_pass.store(0, std::memory_order_relaxed);
    g_taa12_early.store(false, std::memory_order_relaxed);
    g_taa12_share.store(0, std::memory_order_relaxed);
    g_taa12_quiet.store(false, std::memory_order_relaxed);
    g_taa12_frame.store(0, std::memory_order_relaxed);
    g_taa12_replaced_frame.store(0, std::memory_order_relaxed);
    g_taa12_covered_frame.store(0, std::memory_order_relaxed);
    na::observe::SetSceneCornerWanted(false);
    { std::lock_guard<std::mutex> rl(g_taa12_route_m); g_taa12_route = {}; }
    std::lock_guard<std::mutex> sl(g_taa12_status_m);
    g_taa12_status = {};
}

// record() (g.m held): the game's sample shift on this frame and what is told of it.
struct TaaTold12 {
    na::taa::Way way = na::taa::Way::None;
    bool read = false;        // the game's shift was read on this frame
    bool unread = false;      // it shifts, but the shift was not read on this frame
    bool in_camera = false;   // the camera the motion path reads holds it
    bool by_viewport = false; // the game moves its viewport, not its positions
    bool resolved = false;    // the scene picture comes out of the game's own pass: no shift is left in it
    double game[2] = {0, 0};  // pixels
    // The part of it the picture given to DLAA still has.
    double told(int k) const { return way != na::taa::Way::None && read && !resolved ? game[k] : 0.0; }
};
// `camera`: this frame's own camera as read (nullptr: none), `ours`: our own sample in it. Returns why DLAA cannot take the
// pass's place on this frame (nullptr: it can, or it is not asked to).
const char* taa12_told(TaaTold12& t, uint64_t color_id, const na::camera::Matrix* camera, const double ours[2], uint32_t w, uint32_t h, bool place)
{
    using Holds = na::taa::CameraShiftCheck::Holds;
    std::lock_guard<std::mutex> l(g_taa12.m);
    const auto& r = g_taa12.route;
    t.way = taa12_way();
    t.read = g_taa12.shift.Current(g.frame, &t.game[0], &t.game[1]);
    if (!t.read) t.game[0] = t.game[1] = 0;
    if (camera && t.read) g_taa12.cam_check.Add(*camera, t.game[0] + ours[0], t.game[1] + ours[1], w, h);
    const auto holds = g_taa12.cam_check.holds();
    t.unread = !t.read && r.game_shifts && t.way != na::taa::Way::None;
    t.in_camera = camera && t.read && t.way != na::taa::Way::None && holds == Holds::Yes;
    t.by_viewport = !g_taa12.shift.FromCameras() && g_taa12.shift.numbers.place() == kTaaViewportPlace;
    t.resolved = !place && r.Writes(color_id);
    if (t.unread) g_taa12.ledger.NoShift();
    if (!place) return nullptr;
    if (t.unread) return "the game's sample shift was not read on this frame";
    if (camera && t.read && holds == Holds::Unknown) return "it is not known yet whether the camera holds the game's shift";
    return nullptr;
}

// `picture` (in `state`, handed back in it) into every output of the game's temporal pass, each left in the state the pass
// writes it in. `b`: barriers not recorded yet, before and after.
void taa12_deliver(ID3D12GraphicsCommandList* l, std::vector<D3D12_RESOURCE_BARRIER>& b, const TaaPlace12& place, ID3D12Resource* picture, UINT state)
{
    add(b, picture, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (uint32_t k = 0; k < place.outs; ++k) addsub(b, place.out[k].resource.Get(), 0, place.out[k].state, D3D12_RESOURCE_STATE_COPY_DEST);
    flush(l, b);
    for (uint32_t k = 0; k < place.outs; ++k) {
        D3D12_TEXTURE_COPY_LOCATION from{}, to{};
        from.Type = to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        from.pResource = picture;
        to.pResource = place.out[k].resource.Get();
        const D3D12_BOX box{0, 0, 0, place.w, place.h, 1};
        l->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
        addsub(b, place.out[k].resource.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, place.out[k].state);
    }
    add(b, picture, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
}
// DLAA was recorded with the game's TAA in use (`ok`), or DLSS refused the frame: for the frame's end.
void taa12_ran(const TaaTold12& told, const TaaPlace12* place, bool ok)
{
    if (told.way == na::taa::Way::None) return;
    std::lock_guard<std::mutex> l(g_taa12.m);
    if (!ok) g_taa12.ledger.EvalRefused(g.frame);
    else if (place) g_taa12.written_frame = g.frame;
    else if (told.way == na::taa::Way::Under) g_taa12.under_frame = g.frame;
}

bool record(ID3D12CommandList* const* lists, UINT scene, na_object_id depth_id, na_object_id color_id,
            ID3D12GraphicsCommandList** out_list, PendingHistory& pending, ID3D12GraphicsCommandList* inl = nullptr,
            bool* touched = nullptr, const SceneInput* saved = nullptr, UINT prefix = 0,
            na::j2::flow::Ticket* flow_ticket = nullptr, bool flow_pair_ok = false, bool repeat_only = false)
{
    if (!pending.screen_region) {
        uint64_t selected_depth = 0, selected_color = 0;
        bool requires_screen = false;
        na::observe::GetLiveSelection(&selected_depth, &selected_color, &requires_screen);
        if (requires_screen) return false;
    }
    if (!repeat_only && !(saved && saved->at_present)) taa12_camera(lists, scene, color_id);
    // With DLAA in or over the place of the game's temporal pass, every other hand-over waits for that pass (taa12_fire).
    // Not a refusal: a frame whose pass never takes DLAA says why at its end. (The source at Present works on the
    // finished picture, after that pass.)
    const TaaPlace12* const place = t_taa12_place;
    if (!place && taa12_holds() && !repeat_only && !(saved && saved->at_present)) {
        { std::lock_guard<std::mutex> tl(g_taa12.m); g_taa12.ready_frame = g.frame; }
        reason("DLAA takes the place of the game's own TAA: the hand-over waits for the game's temporal pass.");
        return false;
    }
    // The pass keeps this frame when DLAA cannot be put in its place: the game's TAA then runs as it was recorded.
    const auto taa_refuse = [&](const char* why) {
        { std::lock_guard<std::mutex> tl(g_taa12.m); taa12_refused(why); }
        char text[220];
        std::snprintf(text, sizeof text, "The game's own TAA runs this frame: %s.", why);
        reason(text);
        return false;
    };
    // repeat_only (projection window): this windowed frame could not be evaluated; put the last
    // DLSS result back into the scene colour so the clipped corner is never presented raw.
    // P4-4 Layer2: an optional immutable physical snapshot for these logical ids.
    std::shared_ptr<const PhysicalInput> phys;
    PhysicalReport phys_report;
    {
        PhysicalInputProvider pp;
        { std::lock_guard<std::mutex> lk(g_up_m); pp = g_phys; }
        if (pp.lookup && !(saved && saved->at_present)) {
            const PhysicalLookup pl = pp.lookup(pp.ctx, color_id, depth_id,
                inl ? inl : pp.source_recording ? static_cast<ID3D12GraphicsCommandList*>(lists[scene]) : nullptr, &phys);
            if (pl == PhysicalLookup::Unavailable) {
                phys_report.arm(pp, phys ? phys->generation : 0);
                phys_report.result = PhysicalOutcome::Unavailable;
                std::snprintf(phys_report.why, sizeof phys_report.why, "replacement unavailable");
                reason("Layer2: this recording was redirected but its replacement is unavailable; not evaluated.");
                return false;
            }
            if (pl != PhysicalLookup::Provided) phys.reset();
            else {
                phys_report.arm(pp, phys ? phys->generation : 0);
                if (!phys || !phys->color || !phys->depth || !phys->output || !phys->owner || !phys->render_w || !phys->render_h ||
                    phys->logical_color != color_id || phys->logical_depth != depth_id || phys->output == phys->color) {
                    phys_report.fail("the physical snapshot is incomplete or names other logical ids");
                    reason("Layer2: the physical snapshot is incomplete or names other logical ids.");
                    return false;
                }
            }
        }
    }
    const auto phys_fail = [&](const char* why) {
        if (phys) phys_report.fail(why);
        reason(why);
        return false;
    };
    ComPtr<ID3D12Resource> color, depth;
    if (phys) { color = phys->color; depth = phys->depth; } // logical ids remain the identity
    else {
        color.Attach(na::observe::AcquireResource(color_id));
        if (saved && saved->native_depth_snapshot) depth=saved->native_depth_snapshot;
        else depth.Attach(na::observe::AcquireResource(depth_id));
    }
    if (place && phys) return taa_refuse("the game's 3D picture is drawn small");
    // The pass blends a picture the game made from the scene picture: DLAA takes that one. Whose history it is stays the
    // scene's (a game may use another picture each frame).
    const bool place_input = place && !place->input_is_scene;
    if (place_input) color = place->input;
    if (!color || !depth) { reason("Scene resources are not available."); return false; }
    const D3D12_RESOURCE_DESC cd = color->GetDesc(), dd = depth->GetDesc();
    g.stats.color_mips = cd.MipLevels ? cd.MipLevels : 1;
    g.stats.color_slices = cd.DepthOrArraySize;
    g.stats.color_samples = cd.SampleDesc.Count;
    g.stats.depth_samples = dd.SampleDesc.Count;
    g.stats.depth_slices = dd.DepthOrArraySize;
    // One rule for every kind of game anti-aliasing, in the same words on both APIs (Cort 2026-11-22): several samples per
    // pixel in the scene's colour or depth mean the game's own is on, and DLAA stays off until it is switched off.
    // Since Dec 22 it is switched off from here (VARIANT referee/centred-samples, game_msaa.hpp): the scene goes ahead once
    // its samples are drawn at the pixel centre, where all of them hold the plain picture.
    const uint32_t scene_samples = (std::max)(cd.SampleDesc.Count, dd.SampleDesc.Count);
    na::game_msaa::SceneIs(static_cast<uint32_t>(cd.Width), cd.Height, scene_samples);
    const bool game_aa = scene_samples > 1 && !na::game_msaa::InForce(scene_samples);
    na::native_present::small_window::GameAntiAliasing(game_aa); // the smaller window waits at full size meanwhile
    if (scene_samples > 1) {
        static int said = -1;
        if (const int now = game_aa ? 1 : 0; said != now) {
            said = now;
            na::eventlog::Emit("dx12_game_aa", "frame=%llu on=%d color_samples=%u depth_samples=%u size=%ux%u %s", static_cast<unsigned long long>(g.frame),
                               now, cd.SampleDesc.Count, dd.SampleDesc.Count, static_cast<uint32_t>(cd.Width), cd.Height,
                               now ? na::game_msaa::Why() : "the game's MSAA is turned off: every sample is drawn at the pixel centre");
        }
    }
    if (game_aa) return phys_fail(na::game_msaa::Why());
    if (cd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || dd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        reason("The scene colour or depth is not a 2D texture.");
        return false;
    }
    // The subresources (mip + slice) the scene pass rendered into, from its views:
    // arrays and mip chains are fine, J2 works on exactly that one through its own copies.
    uint32_t csub = 0, dsub = 0;
    if (phys) { csub = phys->color_sub; dsub = phys->depth_sub; }
    else if (saved) { csub = saved->color_sub; dsub = saved->depth_sub; }
    if ((!phys && !saved && !na::observe::ListSceneSubresource(lists[scene], color_id, depth_id, &csub, &dsub)) || csub == 0xFFFFFFFFu || dsub == 0xFFFFFFFFu) {
        if (phys) return phys_fail("Layer2: the physical subresources are invalid.");
        reason("The scene is drawn through a view NeuralAlias cannot place (several array slices at once, or an unusual view).");
        return false;
    }
    if (place_input) csub = 0;
    // States of exactly the two subresources J2 copies from and restores.
    uint32_t sc = 0, sd = 0;
    // Inline: the state recorded so far in this list, else the state all submitted work left.
    const auto state_now = [&](na_object_id id, uint32_t sub, uint32_t* st) {
        const auto evidence = na::observe::ListStateSub(inl, id, sub, st);
        if(evidence==na::observe::StateLookup::Known){if(id==depth_id)pending.depth_source=1;return true;}
        if(evidence==na::observe::StateLookup::Absent && na::observe::KnownSubStateOnQueueNow(g.queue.Get(),id,sub,st)){
            if(id==depth_id)pending.depth_source=2;return true;
        }
        return false;
    };
    const auto entry_state = [&](na_object_id id, uint32_t sub, uint32_t* st) {
        return prefix ? state_after(lists, prefix - 1, id, sub, st)
                      : na::observe::KnownSubStateInCurrentSubmission(id, sub, st);
    };
    const auto state_of = [&](na_object_id id, uint32_t sub, uint32_t* st) {
        if (inl && saved && saved->require_current_states) return state_now(id,sub,st);
        if (saved && saved->at_present) { // I1.4: after the whole frame was submitted
            if (!na::observe::KnownSubStateOnQueueNow(g.queue.Get(), id, sub, st)) return false;
            if (id == depth_id) pending.depth_source = 2;
            return true;
        }
        if(inl&&saved&&saved->native_states&&saved->native_serial&&saved->color==color_id&&saved->depth==depth_id){
            const auto current=na::observe::ListStateSub(inl,id,sub,st);
            if(current==na::observe::StateLookup::Known)return true;
            if(current==na::observe::StateLookup::Unavailable)return false;
            // The team 697b223 (c): the producer's Close-time state can be stale if another
            // list transitioned it since. A producer already submitted on this queue
            // makes the queue's established state current, so that comes first.
            if(saved->native_origin.Ready(g.queue.Get())&&na::observe::KnownSubStateOnQueueNow(g.queue.Get(),id,sub,st)){
                if(id==depth_id)pending.depth_source=2;
                return true;
            }
            // Producer not submitted yet (scene and upscale in one ExecuteCommandLists):
            // its end state is still imported, as before, and counted. OPEN (the team c):
            // replace with a private colour/depth snapshot recorded at the producer's
            // Close before the redirect is enabled; refusing here stopped every
            // separate-list DLSS (host_j2_native_scale_test, 8d5c5e9).
            g_nb.depth_state_refused.fetch_add(1,std::memory_order_relaxed);
            if(id==color_id&&sub==saved->color_sub){*st=saved->color_state;return true;}
            if(id==depth_id&&sub==saved->depth_sub){*st=saved->depth_state;pending.depth_source=3;return true;}
        }
        return inl ? state_now(id, sub, st) : saved ? entry_state(id, sub, st) : state_after(lists, scene, id, sub, st);
    };
    // Layer2 companions are private textures, not observed: their exact states come with them.
    // I1.4: the Present-time source never touches the scene colour (DLSS reads the presented
    // picture), so its state at Present is not needed.
    const bool skip_color = saved && saved->at_present;
    const bool late_input = inl && saved && saved->late_input;
    const bool have_sc = late_input ? true : phys ? (sc = phys->color_state, true) : skip_color ? true : state_of(place_input ? na_object_id(place->input_id) : color_id, csub, &sc);
    bool have_sd = phys ? (sd = phys->depth_state, true) :
        saved && saved->native_depth_snapshot ? (sd = D3D12_RESOURCE_STATE_COPY_DEST, true) :
        state_of(depth_id, dsub, &sd);
    // Never replace missing state provenance with a state learned on old frames.
    // Private completion bookkeeping must preserve the real carried state instead.
    if(have_sd && !pending.depth_source)pending.depth_source=phys?3u:4u;
    if (!have_sc || !have_sd) {
        ++g.stats.no_state;
        if (!have_sc) ++g.stats.no_state_color; else ++g.stats.no_state_depth;
        if (!have_sd) na::observe::DescribeStateEvidence(inl ? inl : saved ? nullptr : lists[scene], depth_id, dsub,
                                                        g.stats.depth_state_evidence, sizeof g.stats.depth_state_evidence);
        reason(!have_sc ? "Waiting: the scene colour's state at the end of the scene pass is not established."
                        : "Waiting: the scene depth's state at the end of the scene pass is not established.");
        return false;
    }
    if (place && place->cover && !sc) return taa_refuse("the state its input was read in is not recorded"); // the read may have promoted it
    g.stats.color_sub = csub;
    const uint32_t cmip = csub % g.stats.color_mips;
    const uint32_t dmip = dsub % (dd.MipLevels ? dd.MipLevels : 1u);
    const uint32_t w = (std::max)(1u, static_cast<uint32_t>(cd.Width >> cmip)), h = (std::max)(1u, cd.Height >> cmip);
    const bool depth24 = na::depth::IsDepth24(dd.Format);
    if ((std::max)(1u, static_cast<uint32_t>(dd.Width >> dmip)) != w || (std::max)(1u, dd.Height >> dmip) != h) {
        reason("Scene depth does not match the colour size.");
        return false;
    }
    if (!depth24 && !na::depth::PlaneZeroCopiesToR32F(dd.Format)) {
        reason("The scene depth format is not supported by DLAA.");
        return false;
    }
    const DXGI_FORMAT cf = typed(cd.Format); // our copies' format
    const bool color_msaa = cd.SampleDesc.Count > 1, depth_msaa = dd.SampleDesc.Count > 1;
    const bool depth_compute = depth24 || depth_msaa;

    // P4-4: upscaling destination (slider route). Any reason not to use it falls back
    // to DLAA at the scene's size, written back as before.
    UpscaleTarget up;
    { std::lock_guard<std::mutex> lk(g_up_m); up = g_up; }
    ComPtr<ID3D12Resource> dest;
    uint32_t rw = w, rh = h, ow = w, oh = h, dsub_out = 0, sdest = 0;
    const auto refuse_upscale = [&](const char* why) {
        dest.Reset();
        rw = ow = w; rh = oh = h;
        ++g.stats.upscale_refused;
        // The log says WHY, once per change of reason (this runs every frame while it holds).
        if (std::strncmp(g.stats.upscale_note, why, sizeof g.stats.upscale_note - 1) != 0)
            na::eventlog::Emit("j2_upscale", "refused: %s (scene %ux%u; the picture stays at full size)", why, w, h);
        std::snprintf(g.stats.upscale_note, sizeof g.stats.upscale_note, "%s", why);
    };
    if (phys) { // Layer2: the destination and extent come from the same snapshot
        up.dest = 0;
        up.dest_sub = phys->output_sub;
        up.render_w = phys->render_w;
        up.render_h = phys->render_h;
    }
    if (phys || up.dest || up.resource) {
        if (phys) dest = phys->output;
        else if (up.resource) dest = up.resource;
        else dest.Attach(na::observe::AcquireResource(up.dest));
        const uint32_t erw = up.render_w ? up.render_w : w, erh = up.render_h ? up.render_h : h;
        if (!dest) refuse_upscale("Upscale destination is not available.");
        else if (erw > w || erh > h) refuse_upscale("The render extent is larger than the scene colour.");
        else {
            const D3D12_RESOURCE_DESC od = dest->GetDesc();
            const uint32_t omips = od.MipLevels ? od.MipLevels : 1u;
            const uint32_t omip = up.dest_sub % omips;
            const uint32_t dw = (std::max)(1u, static_cast<uint32_t>(od.Width >> omip)), dh = (std::max)(1u, od.Height >> omip);
            if (od.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || od.SampleDesc.Count != 1 ||
                up.dest_sub >= omips * od.DepthOrArraySize)
                refuse_upscale("The upscale destination is not a single-sample 2D texture.");
            else if (typed(od.Format) != cf)
                refuse_upscale("The upscale destination's format differs from the scene colour (no conversion yet).");
            else if (dw < erw || dh < erh)
                refuse_upscale("The upscale destination is smaller than the render extent.");
            else {
                rw = erw; rh = erh; ow = dw; oh = dh; dsub_out = up.dest_sub;
            }
        }
    }
    if (phys) {
        // A Layer2 frame never falls back to DLAA: that would write into its private companion.
        if (!dest) return phys_fail(g.stats.upscale_note[0] ? g.stats.upscale_note : "Layer2: the physical output cannot be used.");
        sdest = phys->output_state;
    } else {
        if (dest && up.resource) sdest = up.state; // private: its state is ours
        else {
        if (dest && up.dest == color_id) refuse_upscale("The upscale destination is the scene colour itself.");
        // The destination may be untouched by the game until after J2's insertion: then the
        // state all submitted work left it in.
        if (dest && !state_of(up.dest, dsub_out, &sdest) && (up.require_delivery || !na::observe::KnownSubStateOnQueueNow(g.queue.Get(),up.dest, dsub_out, &sdest))) refuse_upscale("Waiting: the upscale destination's state is not established.");
        }
    }
    if (up.require_delivery && !dest) {
        reason(g.stats.upscale_note[0] ? g.stats.upscale_note : "Waiting for a valid full-output DLSS destination.");
        return false;
    }
    const bool upscaling = dest != nullptr;
    // Projection window: this frame's scene was drawn into the top-left corner of the
    // scene colour/depth (J1 wrote the windowed camera). DLSS reads that corner and the
    // full-size output is written back into the scene colour exactly like DLAA.
    const bool windowed = !phys && !upscaling && g.jit.windowed && g.jit.frame == g.frame && g.win.last_frame == g.frame &&
                          g.jit.ew && g.jit.eh && g.jit.ew <= w && g.jit.eh <= h && w == g.win.w && h == g.win.h;
    // Render-small: the scene is the game's own (render-size) frame; DLSS runs at Present.
    const bool deferred = g_render_small.load(std::memory_order_relaxed) && na::present::Scaling() && !phys && !upscaling && !windowed;
    if (windowed) {
        if (color_msaa) { reason("Projection window: MSAA scene colour is not supported."); return false; }
        rw = g.jit.ew; rh = g.jit.eh; ow = w; oh = h;
    }
    DXGI_FORMAT of = cf; // the format DLSS writes its picture in
    if (place) {
        // DLAA's picture goes into the pass's own output, which may have another colour format and be larger than the
        // picture the pass reads (it then also scales up, and DLSS does so in its place).
        if (upscaling || windowed || repeat_only || skip_color || late_input) return taa_refuse("the picture is already scaled up inside this frame");
        if (color_msaa) return taa_refuse("the picture it blends is multisampled");
        of = taa12_store_format(place->format);
        for (uint32_t k = 0; k < place->outs; ++k)
            if (taa12_copy_family(place->out[k].resource->GetDesc().Format) != taa12_copy_family(of))
                return taa_refuse("its output's colour format is another than its view says");
        if (of != cf && of != g.out_format && !uav_store(of)) return taa_refuse("DLSS cannot write its output's colour format");
        if (!na::taa::SizesFit(w, h, place->w, place->h)) return taa_refuse("it writes a picture of a size DLSS cannot make from the one it blends");
        ow = place->w; oh = place->h;
        if (deferred && (ow != w || oh != h || taa12_copy_family(of) != taa12_copy_family(cf)))
            return taa_refuse("the smaller window needs the size and colour format of the picture it blends");
    }
    const bool taa_scales = place && (ow != w || oh != h);
    // A repeat needs a DLSS result of this scene's size to copy back; the output is at ow x oh.
    const bool can_repeat = windowed && g.output && g.output_kept && g.ow == w && g.oh == h && g.color_format == cf && g.out_format == cf && g.cam_f1;
    if (repeat_only && !can_repeat) { reason("Projection window: nothing to repeat for this frame."); return false; }

    // Camera first (nothing is allocated for a frame that cannot run); the tracker
    // update comes after the size check, because a resize resets the tracker.
    na::camera::Matrix vp{};
    bool reversed = false;
    bool held = false, from_j1 = false, held_still=false, extrapolated=false;
    const int camera_use = camera_setting(); // 1 use when found, 0 never look, 2 required
    const bool camera_off = camera_use == 0; // nothing below reads a camera
    if (saved && saved->has_camera && !camera_off) { vp = saved->vp; reversed = saved->reversed; }
    if (repeat_only) { vp = g.cam_u1; reversed = g.cam_rev; held = true; } // no camera search: the last one is only a placeholder
    na::j2::InterloperFilter judged = g.interlopers;
    if (t_ic) t_ic->mark(kIcCamera);
    na::wwii::SceneCameraReceipt world_camera;
    if (inl && !repeat_only && !camera_off && vpj_mode() && g.wwii_scene_camera.load(std::memory_order_relaxed)) {
        if (g.wwii_submitted_camera.Matches(g.frame, color_id, depth_id))
            world_camera = g.wwii_submitted_camera;
        if (lists && lists[scene]) {
            const auto draws = na::observe::ListInsertionDecision(lists[scene], color_id).writes;
            if (draws > world_camera.writes) {
                const auto current = wwii_scene_camera(lists[scene], color_id, depth_id, draws);
                if (current.writes) world_camera = current;
            }
        }
    }
    if (world_camera.writes) {
        vp = world_camera.camera.vp;
        reversed = true;
    }
    const bool found = !camera_off && (world_camera.writes || repeat_only ||
        (saved ? saved->has_camera : find_camera(lists, scene, depth_id, &vp, &reversed, &judged)));
    if (!world_camera.writes && saved && saved->judged && !repeat_only) judged = saved->interlopers;
    if (t_ic) t_ic->mark(kIcRecord);
    if (!found && !camera_off && g.jit.valid && g.jit.applied && g.cam_f1) {
        // The team: the scene list's own blocks may not hold the camera, but
        // J1 found this frame's camera in an earlier batch and rewrote it with this sample:
        // that is the camera the frame was rendered with, and its jitter is known.
        const auto L = g.jit.layout ? na::camera::Layout::ColumnMajor : na::camera::Layout::RowMajor;
        const std::vector<uint8_t> jb(g.jit.jvp[g.jit.layout], g.jit.jvp[g.jit.layout] + 64);
        const na::camera::Matrix m = na::camera::LoadMatrix(jb, 0, L);
        na::camera::Candidate c{};
        if (na::camera::ViewProjection(m, c)) {
            vp = m;
            reversed = g.cam_rev;
            from_j1 = true;
            ++g.stats.camera_from_j1;
        }
    }
    if (!found && !from_j1 && !camera_off) {
        // A camera read within the last few frames: predict this frame's (unjittered,
        // so no jitter is claimed for it) rather than leave the game's raw picture showing.
        // A still camera (the last two reads identical: SE5's menu) holds much longer; a
        // moving one stays within the tracker's gap limit. The same frame may also reuse
        // its own camera (an earlier attempt read it but did not run).
        constexpr uint64_t kMaxHeldFrames = 4, kMaxStillHeldFrames = 120;
        bool still = g.cam_f0 != 0;
        for (size_t i = 0; still && i < 16; ++i)
            still = std::fabs(g.cam_u0[i] - g.cam_u1[i]) <= 1e-7 * (std::max)(1.0, std::fabs(g.cam_u1[i]));
        const uint64_t limit = still ? kMaxStillHeldFrames : kMaxHeldFrames;
        const bool fresh = g.cam_f1 && g.frame >= g.cam_f1 && g.frame - g.cam_f1 <= limit;
        if (fresh && !g.resume_reset) {
            const bool velocity = g.cam_f0 && g.cam_f1 == g.cam_f0 + 1 && g.frame == g.cam_f1 + 1;
            vp = velocity ? na::camera::ExtrapolateViewProjection(g.cam_u0, g.cam_u1) : g.cam_u1;
            reversed = g.cam_rev;
            held = true;
            held_still=still;extrapolated=velocity;
            ++g.stats.camera_held;
            if (velocity) ++g.stats.camera_extrapolated;
        }
    }
    // VARIANT: camera/optional
    // No camera this frame. Required: the frame waits for one, as before. Otherwise the pair's
    // motion is measured on the two pictures (compute_flow, Frame::total) wherever this path can do
    // that; where it cannot yet, the frame waits and the reason names the path.
    const bool viewport = vpj_mode();
    float vx = 0.f, vy = 0.f;
    const auto raster = viewport ? vpj_declared(lists, scene, depth_id, saved, inl != nullptr, &vx, &vy) : na::observe::SceneViewportSample{};
    const bool viewport_sample_known = raster.packed != 0;
    const float raster_border = raster.border;
    pending.viewport_border = raster_border;
    const bool unstable_viewport = na::viewport::Unstable(raster.mixed_translation, raster_border, g.submitted_frame, g.delivered_border);
    const bool missing_pose = !found && !held && !from_j1;
    const bool no_camera = missing_pose;
    const char* cannot_measure = !g.arbiter_ok ? "the motion pass is unavailable" : windowed ? "projection window" :
        // An upscaled frame whose small picture fills its own texture (the world drawn small) is measured on
        // that picture, as the DX11 route measures it. Only a picture in a corner of a larger one is not yet.
        (upscaling && (rw != w || rh != h)) ? "the small picture is a corner of a larger one" :
        (saved && saved->at_present) ? "Present-time source" : nullptr;
    if (missing_pose && !camera_off) g.camera_offset = g.camera_param = -1; // relearn
    if (camera_use == 2) depth_evidence_want(false); // a camera is required: its own answer is the only one used
    if (no_camera && (camera_use == 2 || cannot_measure)) {
        ++g.stats.no_camera;
        char why[200];
        if (!camera_off)
            std::snprintf(why, sizeof why, "Waiting for the camera (lists %zu, binds %zu, blocks %zu, read %zu, matrices %zu, view-proj %zu).",
                          g_cd.lists, g_cd.binds, g_cd.blocks, g_cd.read, g_cd.cands, g_cd.vp);
        else
            std::snprintf(why, sizeof why, "No camera is looked for, and motion cannot be measured on this path yet (%s).", cannot_measure);
        reason(why);
        return false;
    }
    // VARIANT: depth/direction-from-depth-writes
    // Which end of the depth is near. With a camera: its own answer, as before. Without one it is
    // proven from how the game writes this depth (observe's DepthWriteEvidence, decided by the rule
    // the DX11 provider uses). The counting runs only while a frame may have to do without a camera:
    // always with the camera never looked for, otherwise from the first frame that has none until
    // 300 frames in a row have had one.
    if (camera_use == 2) {} // switched off above
    else if (camera_off || missing_pose) { g.camera_streak = 0; depth_evidence_want(true); }
    else if (g.depth_evidence && ++g.camera_streak >= 300) depth_evidence_want(false);
    if (g.depth_evidence) {
        // Weighed on what the queue has been given this frame, up to this hand-over: the batch
        // being submitted counts up to the insertion point; an inline hand-over adds what its own
        // recording has drawn so far, which only becomes evidence if that recording is submitted.
        const bool at_present = saved && saved->at_present;
        const bool in_batch = !inl && lists && lists == g.depth_batch.lists && g.depth_batch.submission == g.stats.submissions;
        const UINT before = in_batch ? (saved ? prefix : scene + 1) : UINT_MAX;
        na::native11::DepthEvidence own{}, de{};
        if (inl) own = depth_facts(na::observe::ListDepthWriteEvidence(inl, depth_id));
        na::native11::DepthVerdict verdict = na::native11::DepthVerdict::NoWrites;
        const na::native11::DepthCompare near_end = depth_weigh_locked(depth_id, before, inl ? &own : nullptr, &verdict, &de);
        if (!at_present) { // (a Present-time evaluation belongs to the frame that has just closed)
            pending.depth_cut = true;
            pending.depth_inline = inl != nullptr;
            pending.depth_lists = in_batch ? before : 0;
            pending.depth_submission = in_batch ? g.depth_batch.submission : 0;
            pending.depth_id = depth_id;
            pending.depth_prefix = own;
        }
        const uint32_t near_code = static_cast<uint32_t>(near_end), verdict_code = static_cast<uint32_t>(verdict);
        if (near_code != g.stats.depth_near) // a decision made or changed: once, with the evidence that made it
            na::eventlog::Emit("j2_depth_direction", "near=%s verdict=%s writes_less=%u writes_greater=%u equal=%u other=%u clears=%u clear=%.3f mixed=%u camera=%u",
                               near_end == na::native11::DepthCompare::NearIsLess ? "less" : near_end == na::native11::DepthCompare::NearIsGreater ? "greater" : "none",
                               na::native11::DepthVerdictName(verdict), de.less, de.greater, de.equal, de.other, de.clears, de.clear,
                               de.clear_mixed ? 1u : 0u, missing_pose ? 0u : 1u);
        g.stats.depth_near = near_code; g.stats.depth_verdict = verdict_code;
        g.stats.depth_writes_less = de.less; g.stats.depth_writes_greater = de.greater;
        g.stats.depth_writes_equal = de.equal; g.stats.depth_clears = de.clears; g.stats.depth_clear = de.clear;
        if (missing_pose) {
            if (near_end == na::native11::DepthCompare::None) {
                ++g.stats.depth_unproven;
                char why[224];
                std::snprintf(why, sizeof why, "No camera, and which end of the depth is near is not proven yet (%s: depth-writing draws less %u, greater %u, equal %u; clears %u).",
                              na::native11::DepthVerdictName(verdict), de.less, de.greater, de.equal, de.clears);
                reason(why);
                return false;
            }
            reversed = near_end == na::native11::DepthCompare::NearIsGreater;
        } else if (near_end != na::native11::DepthCompare::None && (near_end == na::native11::DepthCompare::NearIsGreater) != reversed) {
            ++g.stats.depth_camera_disagrees;
        }
    }
    if(t_ic) t_ic->mark(kIcSetup);
    pending.camera_source=no_camera?0u:(saved && saved->has_camera)?6u:from_j1?2u:held?(extrapolated?5u:held_still?3u:4u):1u;
    pending.camera_age=held?g.frame-g.cam_f1:0u;
    if (!held && !no_camera) remember_main_camera(vp); // J1: the main camera, for earlier batches next frame
    // Ring slot (never wait) and size/format changes (only once the GPU is done with the old set).
    const UINT64 done = g.fence->GetCompletedValue();
    Slot& s = g.slots[g.slot];
    if(s.native_scale_use&&!s.native_scale_use.Completed()) {++g.stats.busy;reason("Waiting for the recorded native-scale output to finish.");return false;}
    if (done == UINT64_MAX) { reason("Device removed."); return false; }
    if (s.fence_value && done < s.fence_value) { ++g.stats.busy; reason("Skipped: the previous use of this frame slot is still running."); return false; }
    // The team: J1 jitters the camera with the extent known at that moment
    // (g.rw/g.rh), which a render-scale change only updates below. The frame was rasterised with
    // a clip offset of 2*px/old_extent, i.e. px*new/old pixels at the new extent: rescale it.
    const uint32_t jit_rw = g.jit.frame == g.frame && g.jit.ew ? g.jit.ew : g.rw, jit_rh = g.jit.frame == g.frame && g.jit.eh ? g.jit.eh : g.rh;
    // A projection window changes only the active extent: the working textures keep the
    // scene's size, so no wait for the GPU (a frame drawn into the corner must not skip).
    bool extent_changed = false; // for the Referee's account of restarts (a game that changes its render size by itself)
    if (g.output && g.color_in && g.w == w && g.h == h && g.ow == ow && g.oh == oh && (g.rw != rw || g.rh != rh) && ow == w && oh == h) {
        g.rw = rw; g.rh = rh;
        g.resume_reset = true; // a new extent restarts DLSS history
        extent_changed = true;
    }
    const bool resize = !g.output || !g.color_in || g.w != w || g.h != h || g.color_format != cf || g.out_format != of ||
                        g.rw != rw || g.rh != rh || g.ow != ow || g.oh != oh ||
                        g.samples != cd.SampleDesc.Count || g.sample_quality != cd.SampleDesc.Quality ||
                        g.depth_samples != dd.SampleDesc.Count || g.depth_quality != dd.SampleDesc.Quality ||
                        depth_working_key(g.depth_format, g.depth_samples) != depth_working_key(dd.Format, dd.SampleDesc.Count);
    if (resize) {
        for(const auto& old:g.slots)if(old.native_scale_use&&!old.native_scale_use.Completed()) {
            ++g.stats.busy;reason("Waiting for the previous native scene size to finish.");return false;
        }
        if (done + 1 < g.fence_next) { ++g.stats.busy; reason("Waiting for the previous picture size to finish."); return false; }
        if (!uav_store(cf) || !uav_store(of) || !uav_store(DXGI_FORMAT_R32G32_FLOAT)) { reason("This scene colour format cannot be written by DLSS here."); return false; }
        g.msaa = MsaaResolve{};
        g.output_from_sharp = false;
        if (color_msaa || depth_compute) {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT support{cf};
            if (FAILED(g.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)) ||
                (color_msaa && !(support.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE)) ||
                !g.msaa.Init(g.device.Get(), w, h, cf, dd, cd.SampleDesc, kRing)) {
                g.output.Reset();
                reason("Could not prepare the scene resolve or depth conversion pipeline.");
                return false;
            }
        }
        if (!texture(w, h, DXGI_FORMAT_R32_FLOAT, depth_compute, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, g.depth32) ||
            !texture(w, h, DXGI_FORMAT_R32G32_FLOAT, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, g.motion) ||
            !texture(w, h, DXGI_FORMAT_R8_UINT, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, g.provenance) ||
            !texture(ow, oh, of, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, g.output) ||
            !texture(w, h, cf, true, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, g.color_in) ||
            !texture(ow, oh, of, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, g.sharp)) {
            g.output.Reset();
            reason("Could not allocate the DLAA working textures.");
            return false;
        }
        g.w = w; g.h = h; g.color_format = cf; g.out_format = of;
        g.rw = rw; g.rh = rh; g.ow = ow; g.oh = oh;
        na::vram::Set("dlaa_core_dx12", na::vram::SizeOf(g.depth32.Get()) + na::vram::SizeOf(g.motion.Get()) + na::vram::SizeOf(g.provenance.Get()) +
                      na::vram::SizeOf(g.output.Get()) + na::vram::SizeOf(g.color_in.Get()) + na::vram::SizeOf(g.sharp.Get()),
                      "DLAA's working textures at this picture size (depth, motion, provenance, colour in, output, sharpened)");
        g.samples = cd.SampleDesc.Count; g.sample_quality = cd.SampleDesc.Quality;
        g.depth_samples = dd.SampleDesc.Count; g.depth_quality = dd.SampleDesc.Quality; g.depth_format = dd.Format;
        g.resume_reset = true; // remains pending if this recording is not submitted
    }
    const double zero[2] = {0, 0};
    const double* injected = vpj_mode() ? zero : (deferred && g.jitter_unseen) ? zero : held ? zero : from_j1 ? g.jit.px : saved ? (saved->has_camera ? saved->jitter : zero) : g_injected ? g.jit.px : zero; // sample belongs to the captured camera
    double rescaled[2] = {0, 0};
    if (injected != zero && jit_rw && jit_rh && (jit_rw != rw || jit_rh != rh)) {
        rescaled[0] = injected[0] * double(rw) / double(jit_rw);
        rescaled[1] = injected[1] * double(rh) / double(jit_rh);
        injected = rescaled;
        ++g.stats.jitter_extent_rescaled;
    }
    // The game's own TAA: its sample shift on this frame, beside ours. The camera path takes out of its matrix only what
    // that matrix holds (motion corrected once), and DLSS is told the whole of the shift that is in the picture.
    const double matrix_ours[2] = {injected[0], injected[1]};
    TaaTold12 taa;
    if (!repeat_only)
        if (const char* why = taa12_told(taa, color_id, !no_camera && !held && !skip_color && rw == w && rh == h ? &vp : nullptr, matrix_ours, w, h, place != nullptr))
            return taa_refuse(why);
    if (skip_color) taa.resolved = true; // the finished picture, after the game's own pass
    double with_game[2] = {matrix_ours[0] + taa.game[0], matrix_ours[1] + taa.game[1]};
    if (taa.in_camera) injected = with_game;
    if (!vpj_mode() && !saved && !held && !from_j1 && !g_injected && g.jitter_on) { // a DLAA frame without J1's jitter: why (viewport jitter reports its own coverage)
        if (!g.jit.valid) ++g.stats.unjit_no_sample;
        else if (!g.jit.applied) ++g.stats.unjit_not_applied;
        else ++g.stats.unjit_not_held;
    }
    // Projection window safety: the scene's own camera block held the game's FULL-SIZE camera
    // (J1's windowed copy did not reach it), so the frame was drawn unpacked and scissored to
    // the corner. Upscaling that corner shows a 1/scale zoom of the top left (the tester's 8a0ce83 run:
    // 1-2 frame pops while panning). Never evaluate it: show the last windowed result again.
    const bool unpacked = windowed && !held && !from_j1 && (saved ? !saved->injected : !g_injected);
    if (unpacked) {
        ++g.stats.window_unpacked;
        const uint32_t vpo = g.camera_offset >= 0 ? static_cast<uint32_t>(g.camera_offset) : 0u;
        std::snprintf(g.stats.window_unpacked_note, sizeof g.stats.window_unpacked_note,
                      "frame=%llu jit_frame=%llu applied=%d other_camera_blocks=%llu slot_other=%llu off=%u",
                      static_cast<unsigned long long>(g.frame), static_cast<unsigned long long>(g.jit.frame), g.jit.applied ? 1 : 0,
                      static_cast<unsigned long long>(g.stats.other_camera_blocks),
                      static_cast<unsigned long long>(g.stats.jitter_slot_other_camera), vpo);
        if (!can_repeat || resize) {
            reason("Projection window: this frame was drawn full size and there is no result to repeat.");
            return false;
        }
    }
    if(late_input && !g_late_input_copy.Prepare(g.device.Get(),g.color_in.Get(),s.late_input_buffer,*saved->late_input)){
        reason("The native input's GPU copy could not be prepared.");return false;
    }
    const bool repeat = unpacked || repeat_only;
    if (repeat && g.win.last_eval && g.frame > g.win.last_eval + 4) ++g.stats.window_repeat_stale; // an old picture, still better than a clipped one
    pending.tracker = g.tracker;
    pending.interlopers = judged;
    pending.has_interlopers = true;
    // DLSS's history is the last frame it evaluated, and the tracker's previous
    // camera is that same frame, so motion stays correct across a few skipped game
    // frames (a frame whose scene submissions differed): no reset, no visible
    // restart. A long gap (or resume/resize) starts over.
    // 2026-11-04 (the team 20cddb8 point 2): a gap caused by OUR acquisition (the same live scene
    // selection, so the same scene epoch) keeps the pose history: the previous camera is still
    // exactly the last frame DLSS evaluated, so the motion stays correct over the longer step.
    // Only a different selection, resume or resize starts over. Real cuts are still detected.
    constexpr uint64_t kMaxGapFrames = 4, kMaxSameEpochGapFrames = 32;
    pending.selection_version = na::observe::LiveSelectionVersion();
    const bool same_epoch = g.eval_selection_version && g.eval_selection_version == pending.selection_version;
    const uint64_t max_gap = same_epoch ? kMaxSameEpochGapFrames : kMaxGapFrames;
    pending.scene_inputs = {color_id, depth_id, csub, dsub};
    const bool scene_changed = g.eval_selection_version && pending.selection_version && !same_epoch &&
                               g.last_scene_inputs[0] && pending.scene_inputs != g.last_scene_inputs;
    const bool gap_restart = g.resume_reset || (g.submitted_frame && g.frame > g.submitted_frame &&
        !diagnostics::ContinuousScene(g.submitted_frame, g.frame, true, max_gap));
    // After a frame delivered with no camera the tracker's previous camera is older than the frame
    // DLSS saw last. (The frame the camera comes back on feeds the tracker, so the one after it pairs
    // with it as usual.)
    const bool tracker_stale = !no_camera && g.no_camera_last;
    const bool tracker_restart = scene_changed || gap_restart || tracker_stale;
    if (tracker_restart) pending.tracker.Reset();
    na::camera::CameraTracker::Limits lim{};
    lim.max_frame_gap = max_gap;
    lim.confirm_cuts = !world_camera.writes; // a verified scene-pose cut belongs to the current frame
    if (g.submitted_frame && g.frame > g.submitted_frame + 1) { // per-frame motion limits over the whole step
        const double steps = static_cast<double>((std::min)(g.frame - g.submitted_frame, max_gap));
        lim.max_translation *= steps;
        lim.max_rotation = (std::min)(lim.max_rotation * steps, 3.0);
    }
    if (same_epoch && g.submitted_frame && g.frame > g.submitted_frame + kMaxGapFrames && !tracker_restart) ++g.stats.gap_bridged;
    const auto* origin = world_camera.writes ? &world_camera.camera.origin : nullptr;
    // A viewport moves the sample and also widens the projection. Keep the
    // translation separate, but track both frames on their actual raster grids.
    na::camera::CameraFrame cam{}; // no camera: stays empty, and nothing below reads its matrices
    if (!no_camera) {
        const auto raster_vp = na::native11::RasterViewProjection(vp, raster_border, rw, rh);
        cam = pending.tracker.Update(raster_vp, g.frame, rw, rh, injected, lim, origin);
        if (!cam.valid) { ++g.stats.no_camera; reason("The camera matrix could not be inverted."); return false; }
    }
    // VARIANT: motion/measured-total
    // This frame's motion is measured on the pictures: there is no camera, or the camera has just
    // come back after measured frames. In the second case its tracker has no previous camera yet and
    // would ask for a reset the pictures do not need: the frame still pairs with the measured one
    // before it, and the camera takes over on the next.
    // VARIANT: camera/cut-confirmed-by-pictures
    // A cut the camera reports (a jump, a turn or a zoom past its limits) restarts DLSS's history only when
    // the two pictures confirm a new scene (the measured cut test): until then the frame is measured, the
    // camera's motion for it is dropped and the history kept. A camera the setting requires keeps the old rule.
    const bool camera_cut_unconfirmed = !no_camera && cam.camera_cut && camera_use == 1 && !cannot_measure && !gap_restart && !resize &&
                                        !g.measured_refused;
    // VARIANT: camera/judged-by-pictures
    // A camera the pictures keep contradicting is dropped by the Referee (diag/camera_trust.hpp): the frame is
    // measured, exactly as when no camera was found. A camera the setting requires is not judged.
    using CameraDecision = na::camera_trust::Decision;
    const auto camera_decision = !no_camera && camera_use == 1 && !cannot_measure
        ? na::camera_trust::Frame(na::j2::compute_flow::CameraLane::Dx12, pending.selection_version, g.frame,
                                  scene_changed || gap_restart || resize)
        : CameraDecision::Camera;
    pending.verify_camera_cut = camera_cut_unconfirmed && !scene_changed && na::camera_trust::PoseJump(cam.cut_reason);
    const bool checking_camera_cut = camera_decision == CameraDecision::VerifyCut;
    const bool ranked_pair = !no_camera && found && !held && !from_j1 && !world_camera.writes && !repeat_only &&
        camera_use == 1 && g_ballot.frame == g.frame && g_ballot.source == pending.selection_version &&
        g_ballot.winner == vp && na::settings::Get().referee_enabled.load(std::memory_order_relaxed);
    const bool camera_refuted = checking_camera_cut ||
        (ranked_pair && g_ballot.withhold && !scene_changed && !cannot_measure && !gap_restart && !resize && !g.measured_refused) ||
        (camera_decision == CameraDecision::Measured && !gap_restart && !resize && !g.measured_refused);
    const bool needs_measurement = no_camera || camera_cut_unconfirmed || camera_refuted ||
                          (tracker_stale && cam.camera_cut && camera_use != 2 && !cannot_measure && !gap_restart && !resize &&
                           !g.measured_refused);
    // Preserve the real pose in the tracker. Only the changing grid needs
    // another supplier, and only if this path can actually measure the pair.
    const bool viewport_measure = unstable_viewport && !needs_measurement && camera_use == 1 && !cannot_measure;
    bool measured = needs_measurement || viewport_measure;
    bool flow_ready = true;
    // First-time set-up never runs on the game's thread (as on the DX11 route): the motion measurement's
    // working set for this picture size is built on its own thread, also after a change of size, and
    // until it is there the frame is left as the game drew it. Not built when nothing would measure.
    if (phys && phys->world_level && (rw != ow || rh != oh)) {
        // Keep the native return size ready while this reduced scene owns the frame.
        if (measured || na::j2::flow::Enabled() || na::nr::WantsInputs())
            na::j2::compute_flow::Prepare(g.device.Get(), g.queue.Get(), ow, oh);
        else
            na::j2::compute_flow::Keep(ow, oh);
    }
    if ((measured || na::j2::flow::Enabled()) && g.color_in) {
        const auto picture = g.color_in->GetDesc();
        if (!na::j2::compute_flow::Warm(g.device.Get(), g.queue.Get(), static_cast<unsigned>(picture.Width), picture.Height)) {
            if (!viewport_measure) {
                ++g.stats.busy; reason("DLAA is getting ready (first-time set-up runs beside the game; the game keeps drawing)."); return false;
            }
            measured = flow_ready = false;
        }
    }
    if (!phys) {
        // The world drawn small: the small picture's motion
        // working set is built beside the game before the first small frame needs it and kept while a level is
        // asked for, so that frame is not left out; and Balanced, which exists only as a smaller picture, becomes
        // Quality where the smaller picture is held, so the menu never names a level that is not on screen.
        const auto world = na::scale::GetAutomaticSceneStats();
        if (world.manages_levels && world.requested_level && world.render_w && world.render_h && (measured || na::j2::flow::Enabled())) {
            na::j2::compute_flow::Prepare(g.device.Get(), g.queue.Get(), world.render_w, world.render_h);
            na::j2::compute_flow::Keep(world.render_w, world.render_h);
        }
        static uint32_t balanced_held = 0;
        balanced_held = world.manages_levels && world.held && world.requested_level == na::fold::kLevelBalanced ? balanced_held + 1 : 0;
        if (balanced_held >= 300) {
            balanced_held = 0;
            na::settings::Get().j2_fold_mode.store(1, std::memory_order_relaxed);
            na::eventlog::Emit("dlss_level", "api=dx12 asked=Balanced now=Quality why=\"%s\"", world.reason);
        }
    }
    if (viewport) {
        cam.jitter_px_x = vx; cam.jitter_px_y = vy; cam.jitter_known = true;
    }
    const double ours_px[2] = {viewport ? double(vx) : matrix_ours[0], viewport ? double(vy) : matrix_ours[1]};
    if (taa.way != na::taa::Way::None) { // the picture's sample is both together, whatever the camera path took out of its matrix
        cam.jitter_px_x = ours_px[0] + taa.told(0); cam.jitter_px_y = ours_px[1] + taa.told(1); cam.jitter_known = true;
    }
    // The sample this picture was drawn with is known: a viewport carried ours, or none of ours was asked for and the
    // game's was read.
    const auto& asked_sample = g.vpj[g.frame % 8];
    const bool sample_known = viewport_sample_known || (viewport && taa.way != na::taa::Way::None && taa.read &&
        (asked_sample.frame != g.frame || (asked_sample.x == 0.f && asked_sample.y == 0.f)));
    const neural_alias::JitterDiagnostic debug_jitter{na::settings::Get().j2_debug_jitter.load(std::memory_order_relaxed)};
    const auto jitter_history = neural_alias::JitterHistoryForFrame(g.jitter_history, g.jitter_on,
        cam.jitter_px_x != 0.0 || cam.jitter_px_y != 0.0, debug_jitter);
    const bool jitter_switched = !deferred && neural_alias::JitterHistoryChanged(g.jitter_history, jitter_history);
    // Measured motion adds its own resets below for a missing pair or a measured scene cut.
    const bool hist_reset = scene_changed || jitter_switched ||
        (measured ? (gap_restart || resize) : (cam.camera_cut || resize || g.resume_reset));
    // Why this frame restarts DLSS's history, for the Referee's account (core/referee_restarts.hpp, part 11).
    using RestartWhy = na::referee::RestartWhy;
    RestartWhy restart_why = !hist_reset ? RestartWhy::Unsaid : jitter_switched ? RestartWhy::JitterChange : resize ? RestartWhy::Size :
                             extent_changed ? RestartWhy::Extent : scene_changed ? RestartWhy::SceneChanged : g.resume_reset ? RestartWhy::Resume :
                             measured ? RestartWhy::Gap : RestartWhy::SceneCut;
    pending.measured = measured;
    pending.no_camera = no_camera;
    pending.frame = g.frame;
    using Tool = referee::RecoveryTool;
    const int smear = smear_mode();
    const bool recover = settings::Get().referee_enabled.load(std::memory_order_relaxed) && g.recovery_swapchain &&
        !upscaling && !deferred && !windowed && !phys && !repeat && !skip_color && !smear &&
        !g_debug_view.load(std::memory_order_relaxed) && rw == ow && rh == oh &&
        g.router.Mode() == RouteMode::Auto;
    if (recover) {
        const auto logical_color = pending.referee_logical_color ? pending.referee_logical_color : color_id;
        pending.recovery_scene = {logical_color, depth_id, rw, rh, csub, dsub};
        pending.recovery_scene.inline_route = inl != nullptr;
        pending.recovery_scene.reader = pending.referee_boundary;
        pending.recovery_scene.generation = g.router.Current().history_generation;
        pending.recovery_scene.selection = pending.selection_version;
    }
    const auto preset_setting = settings::Get().j2_preset.load();
    const auto base_quality = phys && phys->world_level ? WorldQuality(phys->world_level)
                                                      : na::dlss::QualityForScale(rw, rh, ow, oh);
    const auto current_configuration = [&](uint32_t effective_preset) {
        return referee::EvaluationConfiguration(effective_preset, cf, dd.Format,
            is_float_color(cf), reversed, camera_use, measured, g.jitter_on, flow::Enabled(), debug_jitter.value);
    };
    const bool same_recovery = recover && g.recovery.Matches(pending.recovery_scene);
    const bool recovering_kept = g.placement_trial.AllowsStageRecovery() && pending.referee_handoff &&
        g.placement_trial.Matches({pending.recovery_scene.color, depth_id, pending.recovery_scene.generation,
                                   pending.selection_version, g.placement_lighting});
    Tool tool = same_recovery && !hist_reset && (!g.placement_trial.OwnsComparison() || recovering_kept)
        ? g.recovery.ToolInUse() : Tool::None;
    const auto shown_quality = phys && phys->world_level ? base_quality : fold::ShownQuality(base_quality, g_fold.pass.hand.shown);
    if (tool != Tool::None && g.recovery.Configuration() != current_configuration(PresetFor(preset_setting, shown_quality,
            !(phys && phys->world_level) && g_fold.pass.hand.shown != fold::Mode::Off ? PresetRoute::Fold : PresetRoute::InFrame)))
        tool = Tool::None;
    const auto recorded = [&](Tool option) {
        pending.recovery_tools |= referee::Bit(option);
        if (option == tool) pending.recovery_applied |= referee::Bit(option);
    };

    if (!held && !no_camera) { // the newest read camera (one per frame: a later attempt in the same frame replaces it)
        if (g.cam_f1 != g.frame) { g.cam_u0 = g.cam_u1; g.cam_f0 = g.cam_f1; }
        // Held cameras go through the raster transform again. Cache the game
        // projection, and keep the last accepted one during an unconfirmed cut.
        if (!viewport) g.cam_u1 = cam.unjittered;
        else if (!cam.cut_deferred) g.cam_u1 = taa.in_camera ? na::camera::UnjitterViewProjection(vp, taa.game[0], taa.game[1], rw, rh) : vp;
        g.cam_f1 = g.frame; g.cam_rev = reversed;
    }
    pending.cut = cam.camera_cut && !measured;
    if (cam.cut_deferred) {
        static const char* const kHeld[] = {"none", "no_history", "gap", "translation", "rotation", "fov", "origin"};
        na::eventlog::Emit("camera_cut_held", "why=%s value=%.4g", kHeld[cam.cut_reason < 7 ? cam.cut_reason : 0], cam.cut_value);
    }
    if (cam.camera_cut) { // The tester 2026-11-02: an on/off blink every ~30 s matched cuts while standing still: record why
        static const char* const kWhy[] = {"none", "no_history", "gap", "translation", "rotation", "fov", "origin"};
        const char* why = gap_restart ? (g.resume_reset ? "restart_resume" : "restart_gap") : tracker_stale ? "after_measured" : kWhy[cam.cut_reason < 7 ? cam.cut_reason : 0];
        char one[120];
        std::snprintf(one, sizeof one, "%llu:%s=%.3g%s%s ", static_cast<unsigned long long>(GetTickCount64() / 100 % 100000000),
                      why, cam.cut_value, held ? "/held" : "", from_j1 ? "/j1" : "");
        // Newest first, keep what fits.
        char merged[sizeof g.stats.recent_cuts];
        std::snprintf(merged, sizeof merged, "%s%s", one, g.stats.recent_cuts);
        std::memcpy(g.stats.recent_cuts, merged, sizeof merged);
        // Event log: every camera cut, timed to the frame (a "fov" cut is a zoom, e.g. a scope).
        na::eventlog::Emit("camera_cut", "api=dx12 why=%s value=%.4g held=%u from_j1=%u verdict=%s", why, cam.cut_value, held ? 1u : 0u, from_j1 ? 1u : 0u,
                           measured ? "measured_instead (history kept unless the pictures show a new scene)" : "reset");
        if (gap_restart) ++g.stats.cut_restarts;
        else if (tracker_stale) ++g.stats.cut_after_measured; // the camera returning after measured frames: no reset when that frame is measured too
        else if (cam.cut_reason == 2) ++g.stats.cut_gap;
        else if (cam.cut_reason >= 3 && cam.cut_reason <= 5) ++g.stats.cut_motion;
    }
    // P4-0b: moving-object motion (between-lists route only). The pre list is
    // submitted right before this list; the flow pairs with the frame the camera
    // history pairs with. Any failure leaves this frame camera-only.
    // Flow works on the whole colour at DLAA size; upscaled frames stay camera-only for now.
    // When DLSS needs measured motion, it prefers NVIDIA's vectors. FSR uses the AMD search.
    // With a compatible NVIDIA ticket, compute_flow reads that grid in place
    // of the AMD search. Where this ticket has no pair (inline route, multisampled colour, an upscaled
    // or corner frame, engine missing or latched off), the AMD search runs as before.
    // An upscaled frame (the world drawn small, Layer2) is measured on its own small picture, exactly as
    // the DX11 route does it: NVIDIA's engine is given that picture too. With a camera such frames stay
    // camera-only, as before.
    const bool fsr = na::dlss::UsingFsr316();
    // VARIANT: flow/small-picture-at-levels (settings.hpp): off by default, a level is measured on the whole picture.
    const bool small_levels = !checking_camera_cut && !(ranked_pair && g_ballot.withhold) &&
        na::settings::Get().flow_small_picture_at_levels.load(std::memory_order_relaxed) != 0;
    const bool levels_nvidia = !small_levels && na::settings::Get().flow_nvidia_on_levels.load(std::memory_order_relaxed) != 0;
    // VARIANT: flow/nvidia-on-the-small-picture
    // A level drawn in blocks: NVIDIA's engine measures the level's small picture (read from the whole
    // picture: the fold's own planes are made later, on this list), and its vectors go to the search on
    // the folded picture below. Until its engine has a pair at this size (the first frames after a change
    // of mode) the AMD search measures.
    na::j2::flow::Fold nvidia_fold;
    if (small_levels && fold_frame_mode() != na::fold::Mode::Off && g_fold.rate_set != 0 && g.frame > g_fold.rate_frame) {
        const auto nb = na::fold::BlockFor(fold_frame_mode());
        const auto np = na::fold::Pick(fold_frame_mode());
        nvidia_fold = {static_cast<uint8_t>(nb.x), static_cast<uint8_t>(nb.y), static_cast<uint8_t>(np.x), static_cast<uint8_t>(np.y)};
    }
    const bool nvidia_asked = !fsr && flow_ticket && !inl && !color_msaa && (!upscaling || measured) && !windowed && na::j2::flow::Enabled() &&
        na::j2::flow::Warm(g.device.Get(), g.queue.Get(), w, h, cf, nvidia_fold); // its set-up runs beside the game, never in this call
    // Variant flow/nvidia-on-block-shaded-levels (settings.hpp flow_nvidia_on_levels), on by default:
    // Where NVIDIA's engine can measure this picture, it measures the levels too: the whole picture, its
    // blocks averaged in the engine's encode, and only the kept pixels decided (sampled motion). Where it
    // cannot run, the AMD search measures the whole picture the same way. Nothing is measured on the folded
    // picture unless flow/small-picture-at-levels is switched on.
    const bool nvidia_measures = levels_nvidia && nvidia_asked && measured && vpj_mode() && na::j2::flow::Usable(w, h, cf);
    if (nvidia_asked) {
        na::j2::flow::Source fs;
        if (fold_frame_mode() != na::fold::Mode::Off && g_fold.rate_set != 0 && g.frame > g_fold.rate_frame) { // a folded frame: drawn in blocks
            const auto nb = na::fold::BlockFor(fold_frame_mode());
            fs.block_x = static_cast<uint8_t>(nb.x); fs.block_y = static_cast<uint8_t>(nb.y);
        }
        fs.color = color.Get();
        fs.subresource = csub;
        fs.state = sc;
        fs.format = cf;
        fs.width = w;
        fs.height = h;
        fs.frame = g.frame;
        fs.previous_frame = g.submitted_frame;
        fs.generation = g.route_gen_applied;
        fs.reset = measured ? hist_reset : (tracker_restart || cam.camera_cut || resize);
        fs.allow_pair = flow_pair_ok;
        fs.jitter_px[0] = static_cast<float>(cam.jitter_px_x);
        fs.jitter_px[1] = static_cast<float>(cam.jitter_px_y);
        fs.slot = g.slot;
        fs.fold = nvidia_fold;
        *flow_ticket = na::j2::flow::Prepare(g.device.Get(), g.queue.Get(), fs);
    }
    // Layer2 payload lifetime, before any command references it: J2's own list keeps it in its
    // ring slot (released when the slot is reused, after its fence); a game list retains it
    // through every submission (the existing recording retention). No retention = no use.
    if (phys && inl) {
        const auto lease = na::nr::native::RetainRecording(inl, std::shared_ptr<void>(std::const_pointer_cast<PhysicalInput>(phys)));
        if (!lease) return phys_fail("Layer2: the game list's recording could not retain the physical inputs.");
    }
    if (!inl) s.physical = phys; // the previous use of this slot has completed (checked above)
    if (!inl && (FAILED(s.alloc->Reset()) || FAILED(s.list->Reset(s.alloc.Get(), nullptr)))) { reason("Could not reset the DLAA command list."); return false; }
    // Our own list starts a new recording here. The game's lists tell the recording tracker so
    // through the Reset hook; ours do not pass through it, so the slot's list kept the token of its
    // previous use, and from the second time round the ring (frame 7) the measuring pass refused
    // it as "already belongs to this executable recording" (the R4, 2026-11-16, shown by
    // applying and removing exactly this line). Never for a game-owned inline recording.
    if (!inl) na::nr::native::Reset(s.list.Get());
    ID3D12GraphicsCommandList* l = inl ? inl : s.list.Get();
    if (touched) *touched = true;
    std::vector<D3D12_RESOURCE_BARRIER> b;
    constexpr UINT NPSR = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, SRC = D3D12_RESOURCE_STATE_COPY_SOURCE,
                   DST = D3D12_RESOURCE_STATE_COPY_DEST, UAV = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (repeat) { // the last DLSS result (already sharpened) back into the scene colour; no DLSS, no history change
        auto* result = g.output_from_sharp && g.sharp ? g.sharp.Get() : g.output.Get();
        add(b, result, UAV, SRC);
        addsub(b, color.Get(), csub, sc, DST);
        flush(l, b);
        D3D12_TEXTURE_COPY_LOCATION cs{}, cdst{};
        cs.Type = cdst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        cs.pResource = result;
        cdst.pResource = color.Get();
        cdst.SubresourceIndex = csub;
        l->CopyTextureRegion(&cdst, 0, 0, 0, &cs, nullptr);
        add(b, result, SRC, UAV);
        addsub(b, color.Get(), csub, DST, sc);
        flush(l, b);
        if (!inl && FAILED(l->Close())) { reason("Could not close the repeat list."); return false; }
        pending.tracker = g.tracker; // the tracker's previous camera stays the last evaluated frame
        pending.interlopers = g.interlopers;
        pending.cut = false;
        pending.keep_reset = true;
        ++g.stats.window_repeated;
        if (unpacked) ++g.win.recent_repeated;
        *out_list = l;
        return true;
    }
    if(t_ic) t_ic->mark(kIcCopies);
    // 1. Copy or resolve exactly the scene views into single-sample DLSS inputs.
    const UINT color_source = color_msaa ? D3D12_RESOURCE_STATE_RESOLVE_SOURCE : SRC;
    const UINT color_dest = color_msaa ? D3D12_RESOURCE_STATE_RESOLVE_DEST : DST;
    // The game's depth is read where it is when it can be (MsaaResolve::ReadableAsIs): no copy of it first.
    const bool depth_as_is = depth_compute && dsub == 0 && MsaaResolve::ReadableAsIs(dd);
    const UINT depth_read = depth_as_is ? NPSR : SRC;
    addsub(b, depth.Get(), dsub, sd, depth_read);
    add(b, g.depth32.Get(), NPSR, depth_compute ? UAV : DST);
    if (!skip_color) {
        if(!late_input)addsub(b, color.Get(), csub, sc, color_source);
        add(b, g.color_in.Get(), NPSR, color_dest);
    }
    flush(l, b);
    if (skip_color) {
    } else if(late_input){
        g_late_input_copy.Record(l,*saved->late_input,s.late_input_buffer,g.color_in.Get());
    } else if (color_msaa) {
        l->ResolveSubresource(g.color_in.Get(), 0, color.Get(), csub, cf);
    } else {
        D3D12_TEXTURE_COPY_LOCATION cs{}, cdst{};
        cs.Type = cdst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        cs.pResource = color.Get(); // the subresource the scene was drawn into
        cs.SubresourceIndex = csub;
        cdst.pResource = g.color_in.Get();
        l->CopyTextureRegion(&cdst, 0, 0, 0, &cs, nullptr);
    }
    if (!skip_color) add(b, g.color_in.Get(), color_dest, NPSR);
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.Type = dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.pResource = depth.Get();
    src.SubresourceIndex = dsub; // plane 0 of the slice / mip the scene used
    dst.pResource = depth_compute ? g.msaa.DepthCopy() : g.depth32.Get();
    dst.SubresourceIndex = 0;
    // With the game's MSAA turned off every sample of a pixel holds one depth: the first is read, not all of them.
    const bool samples_alike = depth_msaa && na::game_msaa::InForce(dd.SampleDesc.Count);
    if (depth_as_is) {
        flush(l, b);
        g.msaa.ResolveDepth(l, depth.Get(), g.depth32.Get(), w, h, reversed, samples_alike, g.slot);
        b.push_back(uav_barrier(g.depth32.Get()));
        add(b, g.depth32.Get(), UAV, NPSR);
        addsub(b, depth.Get(), dsub, NPSR, sd);
    } else {
        l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        addsub(b, depth.Get(), dsub, SRC, sd);
        if (depth_compute) {
            addsub(b, g.msaa.DepthCopy(), 0, DST, NPSR);
            flush(l, b);
            g.msaa.ResolveDepth(l, g.msaa.DepthCopy(), g.depth32.Get(), w, h, reversed, samples_alike, g.slot);
            b.push_back(uav_barrier(g.depth32.Get()));
            add(b, g.depth32.Get(), UAV, NPSR);
            addsub(b, g.msaa.DepthCopy(), 0, NPSR, DST);
        } else add(b, g.depth32.Get(), DST, NPSR);
    }
    flush(l, b);
    if (!skip_color && !place_input) taa12_scene_boxes(l, ours_px); // while the game's shift is measured on its pictures
    if(t_ic) t_ic->mark(kIcFlow);
    // 2/3. camera motion vectors
    if (!deferred && !(saved && saved->at_present)) smear_step(); // smear test variants: native DLAA only
    bool have_motion = false;
    bool in_tier1_fed = false;
    bool measured_failed = false, measured_no_pair = false, measured_cut = false;
    na::j2::compute_flow::Tier3 flow_tier{}; // evidence capture
    // Sampled motion: while a folded level is on screen and nothing else
    // needs the whole field, the search still runs on the whole picture, but the per-pixel passes
    // (`measure` with no camera, then the arbiter) decide only the pixel that level keeps of each block,
    // written straight into its folded motion plane. Each kept vector is the one the whole-picture pass
    // gives that pixel (flow_motion_dump --sample --compare). Not while a level warms up beside DLAA, a
    // capture or debug view runs.
    na::fold::Mode sampled_mode = na::fold::Mode::Off;
    ID3D12Resource* sampled_motion = nullptr;
    {
        const na::fold::Mode shown = g_fold.pass.hand.shown;
        const na::fold::Mode asked = na::fold::ModeFrom(na::settings::Get().j2_fold_mode.load(std::memory_order_relaxed));
        if (shown != na::fold::Mode::Off && asked == shown && g_fold.pass.hand.preparing == na::fold::Mode::Off && g.arbiter_ok && !deferred &&
            rw == w && rh == h && (place || (ow == w && oh == h)) && !color_msaa && smear < 0 && g_debug_view.load(std::memory_order_relaxed) == 0) {
            const auto blk = na::fold::BlockFor(shown);
            const auto& planes = g_fold.pass.PlanesFor(shown);
            if (planes.motion && planes.w == na::fold::Folded(rw, blk.x) && planes.h == na::fold::Folded(rh, blk.y)) {
                sampled_mode = shown;
                sampled_motion = planes.motion.Get();
            }
        }
        static bool was_sampled = false;
        if ((sampled_mode != na::fold::Mode::Off) != was_sampled) {
            was_sampled = sampled_mode != na::fold::Mode::Off;
            na::eventlog::Emit("fold", "motion %s at frame %llu (level %s)", was_sampled ? "SAMPLED: the per-pixel passes decide only the kept pixels" : "for the whole picture",
                               static_cast<unsigned long long>(g.frame), na::fold::Name(was_sampled ? sampled_mode : shown));
        }
    }
    // Folded flow:
    // with no camera in use the whole measuring stage (search, fit, measure) runs on the level's own folded
    // picture, a half or a quarter of the pixels, and the sampled arbiter scales its vectors to full-size
    // pixels beside the full-size tiers (the game's own vectors, draw replay). Same conditions as sampled
    // motion; with a camera in use the whole-picture search stays.
    // The folded size's working set is built on its own thread from the moment a level is asked for (the
    // waiting period, DLAA still on screen), and the level's first shown frame records its folded picture
    // beside the whole-picture pair (priming), so the switch neither waits on anything nor restarts DLSS.
    static uint64_t folded_last_frame = 0; // the frame whose folded picture the folded working set holds
    static na::fold::Mode folded_last_mode = na::fold::Mode::Off;
    bool folded_ready = false;
    {
        const na::fold::Mode fold_asked = na::fold::ModeFrom(na::settings::Get().j2_fold_mode.load(std::memory_order_relaxed));
        // The whole picture's working set is kept while motion is measured (a level searching its folded
        // picture does not use it, but DLAA and a missed folded frame do); other sizes go once unused.
        if (measured) na::j2::compute_flow::Keep(rw, rh);
        if (small_levels && fold_asked != na::fold::Mode::Off && measured && g_fold.pass.Ok()) {
            const auto asked_blk = na::fold::BlockFor(fold_asked);
            na::j2::compute_flow::Prepare(g.device.Get(), g.queue.Get(), na::fold::Folded(rw, asked_blk.x), na::fold::Folded(rh, asked_blk.y));
        }
        // The asked level's own NVIDIA working set is made beside the game while the picture before it is still
        // on screen; DLAA's set stays, so neither switch makes
        // or releases anything on the game's frames.
        if (fold_asked != na::fold::Mode::Off && measured && g_fold.pass.Ok() && small_levels && nvidia_asked) {
            const auto ab = na::fold::BlockFor(fold_asked);
            const auto ap = na::fold::Pick(fold_asked);
            na::j2::flow::Warm(g.device.Get(), g.queue.Get(), w, h, cf,
                               na::j2::flow::Fold{static_cast<uint8_t>(ab.x), static_cast<uint8_t>(ab.y), static_cast<uint8_t>(ap.x), static_cast<uint8_t>(ap.y)});
        }
        if (small_levels && sampled_mode != na::fold::Mode::Off && measured && !nvidia_measures && g_fold.pass.Ok()) {
            const auto& ready_planes = g_fold.pass.PlanesFor(sampled_mode);
            folded_ready = na::j2::compute_flow::Ready(ready_planes.w, ready_planes.h);
        }
    }
    const bool folded_flow = folded_ready && folded_last_mode == sampled_mode && folded_last_frame != 0 && folded_last_frame == g.submitted_frame;
    const bool folded_prime = folded_ready && !folded_flow;
    // Match the already drawn scene during level handover, including the flow input.
    const uint32_t material_rate = !fsr && g.frame > g_fold.rate_frame ? g_fold.rate_set : 0u;
    {
        static int was_folded_flow = -1;
        if (static_cast<int>(folded_flow) != was_folded_flow) {
            was_folded_flow = folded_flow ? 1 : 0;
            na::eventlog::Emit("fold", "motion search %s at frame %llu: %s", folded_flow ? "ON THE FOLDED PICTURE" : "on the whole picture",
                               static_cast<unsigned long long>(g.frame),
                               folded_flow ? "a settled folded level with no camera in use"
                               : folded_prime ? "the folded picture before this one was not delivered: this frame records it beside the whole-picture pair"
                               : sampled_mode == na::fold::Mode::Off ? "no settled folded level, or something needs the whole motion field (warm-up, capture, debug view, MSAA)"
                               : !measured ? "a camera is in use (the search serves the camera fit at full size)"
                               : !small_levels ? "levels are measured at full size (flow/small-picture-at-levels is off)"
                               : !g_fold.pass.Ok() ? "the fold pass is not available" : "the folded size's working set is still being built");
        }
    }
    if (g.arbiter_ok) {
        na::motion::gpu::Inputs in{};
        in.depth = g.depth32.Get();
        in.tier2_valid_flag = !measured; // measured: no reprojection, no matrices, no identity stand-in
        in.depth_clear = reversed ? 0.0f : 1.0f;
        na::motion::gpu::FitBasis fit_basis{};
        const auto use_camera = [&] {
            in.tier2_valid_flag = true;
            // One composed current->previous clip matrix (double, then float); the
            // arbiter's second matrix is identity. Never chain two float matrices
            // through world space (false motion on a still camera -> DLAA blur).
            const na::camera::Matrix composed = na::camera::ComposeReprojectionRow(cam.inv_view_proj_current_row, cam.view_proj_previous_row);
            in.inv_view_proj_current = to_mat4(composed);
            // M3 (camera_fit_gpu.hpp): basis of the six rigid camera corrections around this composed
            // matrix; compute_flow fits them on the GPU from depth + this pair's flow.
            if (na::motion::gpu::MakePerspectiveFitBasis(composed.data(), cam.inv_view_proj_current_row.data(),
                                                         cam.view_proj_previous_row.data(), fit_basis))
                in.fit_basis = &fit_basis;
            na::camera::Matrix id{};
            id[0] = id[5] = id[10] = id[15] = 1.0;
            in.view_proj_previous = to_mat4(id);
        };
        if (!measured) use_camera();
        // J1: this frame's raster sample sits at pixel centre - jitter in the unjittered
        // projection; the arbiter removes it before reprojecting (378663e finding).
        in.jitter_current_px[0] = static_cast<float>(cam.jitter_px_x);
        in.jitter_current_px[1] = static_cast<float>(cam.jitter_px_y);
        // AMD is an in-list dispatch, after this frame's resolved pre-DLAA
        // colour/depth copies. It needs no batch split or external queue wait.
        // Camera reconstruction (the tester 2026-11-04: flow on removed the oily smear because the M3 fit
        // lived inside the flow toggle). When the selected matrix carries no view for 30 frames in a
        // row, the camera term is zero whatever the player does. Use measured screen motion
        // until 30 frames with a usable view restore the normal camera route.
        static int no_view_streak = 0, view_streak = 0;
        static bool reconstruct = false;
        if (no_camera) {} // no matrix this frame: it says nothing about the camera's own matrices
        else if (na::motion::gpu::CarriesNoView(cam.view_proj_current_row.data())) { ++no_view_streak; view_streak = 0; }
        else { ++view_streak; no_view_streak = 0; }
        if (!reconstruct && no_view_streak >= 30) reconstruct = true;
        if (reconstruct && view_streak >= 30) reconstruct = false;
        const bool object_flow = na::j2::flow::Enabled();
        // A confirmed camera and a whole-picture NVIDIA grid belong in the
        // same fit. Prime the shared history on the first ticket as well.
        // Keep direct fusion for unconfirmed samples and incompatible grids.
        const bool camera_grid = !measured && object_flow && flow_ticket && flow_ticket->valid &&
            sample_known && in.fit_basis && !nvidia_fold.On() &&
            (levels_nvidia || !material_rate);
        if (measured || (flow_ready && (object_flow || reconstruct) && !windowed && !(saved && saved->at_present) &&
                         (inl || !flow_ticket || !flow_ticket->valid || camera_grid))) {
            // Both suppliers pair this picture with the last DELIVERED frame's: that is the frame
            // DLSS's history holds, so the motion and the history always span the same step.
            na::j2::compute_flow::Frame frame;frame.frame=g.frame;frame.previous=g.submitted_frame;
            frame.generation=g.router.Current().history_generation;frame.slot=g.slot;
            frame.reset=hist_reset || (camera_grid && !flow_ticket->pair);frame.hdr=is_float_color(cf);
            frame.jitter[0]=in.jitter_current_px[0];frame.jitter[1]=in.jitter_current_px[1];
            frame.raster_jitter[0]=frame.jitter[0];frame.raster_jitter[1]=frame.jitter[1];frame.raster_sample=true;
            {   // A folded frame (core/fold_shading.hpp): the picture is in blocks, and the offline trials
                // (trial 7) found the strict acceptance rules best for a half-size picture.
                const bool folded = fold_frame_mode() != na::fold::Mode::Off;
                if (folded && g_fold.rate_set != 0 && g.frame > g_fold.rate_frame) {
                    const auto fb = na::fold::BlockFor(fold_frame_mode());
                    frame.block_x = static_cast<uint8_t>(fb.x); frame.block_y = static_cast<uint8_t>(fb.y);
                    frame.verify_stillness = !fsr && !hist_reset && fold_frame_mode() ==
                        na::fold::ModeFrom(na::settings::Get().j2_fold_mode.load(std::memory_order_relaxed));
                }
                na::j2::compute_flow::SetLoosen(folded ? 0u : na::settings::kObjectFlowLoosen);
                if (sampled_mode != na::fold::Mode::Off && !folded_flow) {
                    const auto sb = na::fold::BlockFor(sampled_mode);
                    const auto sp = na::fold::Pick(sampled_mode);
                    frame.sample_x = static_cast<uint8_t>(sb.x); frame.sample_y = static_cast<uint8_t>(sb.y);
                    frame.sample_pick_x = static_cast<uint8_t>(sp.x); frame.sample_pick_y = static_cast<uint8_t>(sp.y);
                }
            }
            // Measured with viewport jitter: the sample is the viewports' own, exactly zero when no
            // draw carried one, so an unjittered first picture pairs with the jittered one after it.
            frame.raster_confirmed=measured ? (vpj_mode() || (frame.jitter[0]==0.f && frame.jitter[1]==0.f)) : sample_known;
            frame.camera_lane = na::j2::compute_flow::CameraLane::Dx12;
            frame.coverage_trial = na::referee::CoverageMotion(1).Current();
            frame.rank_camera = ranked_pair;
            // VARIANT camera/kept-scoring-when-dropped: the found camera goes with the pair also when this frame is
            // measured without it, so the Referee can keep scoring it (not on a cut the camera reported).
            if (!no_camera && cam.valid && !cam.camera_cut && !cam.cut_deferred && camera_use == 1) {
                const na::camera::Matrix composed = na::camera::ComposeReprojectionRow(cam.inv_view_proj_current_row, cam.view_proj_previous_row);
                for (size_t i = 0; i < 16; ++i) frame.camera.clip_to_previous[i] = static_cast<float>(composed[i]);
                frame.camera.jitter_px[0] = static_cast<float>(cam.jitter_px_x);
                frame.camera.jitter_px[1] = static_cast<float>(cam.jitter_px_y);
                frame.camera.depth_clear = in.depth_clear;
                frame.camera.valid = true;
            }
            frame.source_generation=pending.selection_version;
            frame.residual=object_flow;frame.camera_reconstruct=reconstruct && !measured;
            // Draw replay can also consume the fit. Keep it out of a single-variable comparison.
            const bool compare_fit = !settings::Get().j2_draw_replay.load(std::memory_order_relaxed);
            frame.use_screen_fit = tool != Tool::ScreenFit || !compare_fit || checking_camera_cut;
            frame.total=measured;frame.last_reset_frame=g.last_reset_frame;
            na::j2::compute_flow::Tier3 tier;
            if (folded_flow || folded_prime) {
                // The level's folded colour and depth now (the fold before DLSS makes them again, after
                // anything that changes the picture in between), on the warm-up's table: no level warms here.
                const auto fold_blk = na::fold::BlockFor(sampled_mode);
                const auto fold_pick = na::fold::Pick(sampled_mode);
                auto& fold_planes = g_fold.pass.PlanesFor(sampled_mode);
                g_fold.pass.Dispatch(l, g.color_in.Get(), g.depth32.Get(), g.motion.Get(), fold_planes, fold_blk, fold_pick,
                                     (g.slot % kRing) * 2 + 1, true);
                std::vector<D3D12_RESOURCE_BARRIER> fold_bars;
                fold_bars.push_back(uav_barrier(fold_planes.color.Get())); fold_bars.push_back(uav_barrier(fold_planes.depth.Get()));
                add(fold_bars, fold_planes.color.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                add(fold_bars, fold_planes.depth.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                flush(l, fold_bars);
                // The kept pixel's sample in folded pixels: the same offset DLSS is told for this level.
                na::motion::gpu::Inputs fold_in = in;
                fold_in.depth = fold_planes.depth.Get();
                na::j2::compute_flow::Frame fold_frame = frame;
                fold_frame.block_x = fold_frame.block_y = 1; // the folded picture has one shaded value a pixel
                fold_frame.camera.valid = false; // the Referee scores a camera on whole pictures only
                fold_frame.sample_x = fold_frame.sample_y = 1; fold_frame.sample_pick_x = fold_frame.sample_pick_y = 0;
                fold_frame.jitter[0] = na::fold::DeclaredJitter(fold_blk.x, fold_pick.x, in.jitter_current_px[0]);
                fold_frame.jitter[1] = na::fold::DeclaredJitter(fold_blk.y, fold_pick.y, in.jitter_current_px[1]);
                fold_frame.picture_scale_x = static_cast<uint8_t>(fold_blk.x);
                fold_frame.picture_scale_y = static_cast<uint8_t>(fold_blk.y);
                fold_frame.raster_jitter[0] = fold_frame.jitter[0]; fold_frame.raster_jitter[1] = fold_frame.jitter[1];
                fold_in.jitter_current_px[0] = fold_frame.jitter[0]; fold_in.jitter_current_px[1] = fold_frame.jitter[1];
                // NVIDIA's vectors of the level's small picture, when its ticket measured this very fold.
                if (folded_flow && nvidia_fold.On() && nvidia_fold.x == fold_blk.x && nvidia_fold.y == fold_blk.y &&
                    nvidia_fold.pick_x == fold_pick.x && nvidia_fold.pick_y == fold_pick.y && frame.raster_confirmed &&
                    flow_ticket && flow_ticket->pair) {
                    na::j2::flow::GridView nv;
                    if (na::j2::flow::TakeGrid(*flow_ticket, &nv, l)) {
                        fold_frame.engine_grid = nv.grid; fold_frame.engine_block = nv.block; fold_frame.engine_scale = nv.scale;
                        g_folded_nvidia_pairs.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                na::j2::compute_flow::Tier3 fold_tier;
                auto fold_ticket = na::j2::compute_flow::Record(l,g.queue.Get(),fold_planes.color.Get(),fold_planes.depth.Get(),fold_in,fold_frame,fold_tier);
                add(fold_bars, fold_planes.color.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                add(fold_bars, fold_planes.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                flush(l, fold_bars);
                folded_last_frame = fold_ticket.context ? g.frame : 0; folded_last_mode = sampled_mode;
                if (folded_flow) {
                    pending.compute_flow = fold_ticket; tier = fold_tier;
                    in.estimated_folded = true; // the arbiter reads it at the output position and scales it by the block
                } else {
                    pending.compute_flow_prime = fold_ticket; // its picture only; this frame's motion is the whole-picture pair's
                }
            }
            // NVIDIA's vectors for this pair, when its ticket has one and both encodes used the same sample.
            const bool level_blocks = !levels_nvidia && (frame.block_x != 1 || frame.block_y != 1); // a level is measured by the AMD search
            if (!folded_flow && frame.raster_confirmed && !level_blocks && flow_ticket && flow_ticket->pair) {
                na::j2::flow::GridView nv;
                if (na::j2::flow::TakeGrid(*flow_ticket, &nv, l)) { frame.engine_grid = nv.grid; frame.engine_block = nv.block; frame.engine_scale = nv.scale; }
            }
            if ((measured || frame.raster_confirmed) && !folded_flow) { // report the engine used by the shared fit or the measured field
                const char* why = frame.engine_grid ? "" :
                    fsr ? "FSR selects AMD optical flow" :
                    !na::j2::flow::Enabled() ? "NVIDIA's flow is not switched on for this game" :
                    na::j2::flow::Held() ? "the Referee chose AMD's search for this game (flow_ladder)" :
                    inl ? "the game draws the scene and what follows in one batch, so NVIDIA's separate engine has no gap to run in" :
                    color_msaa ? "the scene colour is multisampled" :
                    windowed ? "the scene is drawn into a corner" :
                    !frame.raster_confirmed ? "the jitter sample of this picture is not confirmed" :
                    level_blocks ? "the picture is shaded in blocks: a level is measured by the AMD search" :
                    !flow_ticket || !flow_ticket->valid ? "NVIDIA's engine is not available or was switched off after a failure" :
                    "NVIDIA's engine has no pair for this picture yet";
                static const char* last_why = nullptr;
                static uint64_t last_change = 0;
                if (why != last_why && (!last_change || g.frame >= last_change + 120 || !last_why)) {
                    last_why = why; last_change = g.frame;
                    if (!why[0]) na::eventlog::Emit("flow_engine", "api=dx12 measured motion: NVIDIA optical flow supplies the vectors (picture shaded in blocks of %ux%u)",
                                                    static_cast<unsigned>(frame.block_x), static_cast<unsigned>(frame.block_y));
                    else if (fsr) na::eventlog::Emit("flow_engine", "api=dx12 FSR selects AMD optical flow for measured motion");
                    else na::eventlog::Emit("flow_engine", "measured motion: AMD optical flow supplies the vectors, because %s (%s)", why, na::j2::flow::GetStats().reason);
                }
            }
            na::flow_pairs::Frame("dx12");
            na::flow_ladder::Frame(true);
            if (!folded_flow)
            pending.compute_flow=na::j2::compute_flow::Record(l,g.queue.Get(),g.color_in.Get(),g.depth32.Get(),in,frame,tier);
            in.still_regions = tier.still_regions;
            in.measured_decisions = tier.measured_decisions;
            if (viewport_measure && (!pending.compute_flow.context || !pending.compute_flow.pair || !tier.total)) {
                // A first picture can still prime the next pair. No reason to
                // lose this frame, or force a reset, while its camera is usable.
                measured = pending.measured = false;
                use_camera();
            }
            if(measured){
                // Nothing can be measured at all (the programs or working memory are missing, or the
                // pair's own pass failed): the frame is left as the game drew it, and tried again.
                if(!pending.compute_flow.context || (pending.compute_flow.pair && !tier.total))measured_failed=true;
                else if(pending.compute_flow.pair){
                    // TOTAL motion, labelled as estimated (never as the game's own), standing BEHIND tier 1:
                    // the game's own vectors or the draw replay's, when there are any below, take the pixels
                    // they cover, and every other pixel keeps its measured vector. Before, either of them
                    // replaced the measured field whole, and with no camera tier on this path everything
                    // outside their mask was handed no motion at all (2026-11-17; the tester's Sniper Elite
                    // Resistance run of 3621e3a8: draw replay on stilled the shimmer while standing and
                    // lost the picture's motion while walking).
                    if (compare_fit && (tier.screen_model || (!frame.use_screen_fit && tier.total_valid))) recorded(Tool::ScreenFit);
                    in.estimated_valid_flag=true;in.estimated_motion=tier.total;in.estimated_valid=tier.total_valid;
                    measured_cut=pending.compute_flow.cut_reset;
                }else measured_no_pair=true; // the first picture of a pair
            }else{
                // The residual was derived against the fitted camera: tier 2 must use the same fix.
                if (tier.residual) {
                    in.tier3_valid_flag = true;
                    in.image_verified_residuals = true;
                    in.tier3_residual = tier.residual;
                    in.tier3_valid = tier.valid;
                    in.tier3_mask = tier.mask;
                    in.pair_observations = tier.pair_observations;
                }
                in.fix=tier.fix; // also without a residual (camera reconstruction only)
            }
            flow_tier=tier;
        }
        // P4-0b: camera + accepted moving-object residual (tier 3) when this frame's pair ran.
        na::j2::flow::Tier3 t3;
        if (flow_ticket && flow_ticket->pair && !flow_ticket->taken && na::j2::flow::RecordFusion(l, *flow_ticket, g.depth32.Get(), in, &t3)) {
            in.image_verified_residuals = true;
            in.tier3_residual = t3.residual;
            in.fix = nullptr; // the NVOFA residual is relative to the unfitted camera
            in.tier3_mask = t3.mask;
            in.pair_observations = t3.pair_observations;
            in.tier3_valid = t3.valid;
            in.tier3_valid_flag = true;
        }
        in.prefer_camera_without_residual = tool == Tool::CameraResidual;
        // Tier 1: the game's own motion texture, used only once it predicts the picture (moving
        // characters in a still menu get ~0 from the camera and smear; the tester 2026-11-06).
        if (g.game_motion_ok && !(saved && saved->at_present)) {
            static const uint32_t kMotionFormats[] = {
                DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_UNORM, DXGI_FORMAT_R16G16_SNORM};
            na_object_id ids[6] = {};
    if(t_ic) t_ic->mark(kIcTextures);
            const uint32_t found_n = na::observe::FindTextures(kMotionFormats, 4, w, h, ids, 6);
    if(t_ic) t_ic->mark(kIcGameMotion);
            ComPtr<ID3D12Resource> hold[na::j2::game_motion::kCandidates];
            na::j2::game_motion::Candidate cands[na::j2::game_motion::kCandidates];
            uint32_t nc = 0;
            for (uint32_t i = 0; i < found_n && nc < na::j2::game_motion::kCandidates; ++i) {
                uint32_t st = 0;
                // The same state rule as the scene colour/depth (inline: this list so far; otherwise the
                // batch up to the scene list, then the state carried in). p43052: the queue-only lookup
                // never knew it (the game writes it earlier in the same batch).
                const bool known = state_of(ids[i], 0, &st);
                if (!known) continue;
                ID3D12Resource* r = na::observe::AcquireResource(ids[i]);
                if (!r) continue;
                hold[nc].Attach(r);
                const auto rd = r->GetDesc();
                if (rd.SampleDesc.Count != 1 || rd.DepthOrArraySize != 1 || r == g.motion.Get()) { hold[nc].Reset(); continue; }
                cands[nc].resource = r;
                cands[nc].state = static_cast<D3D12_RESOURCE_STATES>(st);
                cands[nc].id = ids[i];
                ++nc;
            }
            g.game_motion.SetForce(smear_mode() == 5);
            const auto permit = na::referee_ledger::Permission(na::referee::Control::GameMotion, 1);
            const auto gm = g.game_motion.Record(l, g.slot, cands, nc, g.color_in.Get(), rw, rh, hist_reset, g.game_motion_used, permit);
            if (gm.motion) { // the game's own vectors come before a measured field, and keep their own label
                in_tier1_fed = true;
                in.tier1_motion = gm.motion;
                in.tier1_valid = gm.valid;
                in.tier1_valid_flag = true;
                in.tier1_source = na::motion::Tier1Source::Engine;
            }
            const auto gs = g.game_motion.GetStats();
            const int used = gm.recipe;
            if (used >= 0 && used != g.game_motion_used)
                na::referee_ledger::Judge(na::referee::Control::GameMotion, true, uint64_t(g.game_motion_used + 1), true, false);
            if (used != g.game_motion_used || (!g.game_motion_logged && gs.measured >= 64)) {
                char text[sizeof g.stats.game_motion];
                g.game_motion.Describe(text, sizeof text);
                na::eventlog::Emit("game_motion", "%s %s", used != g.game_motion_used ? (used >= 0 ? "use" : "none") : "first", text);
                g.game_motion_used = used;
                na::referee_ledger::Judge(na::referee::Control::GameMotion, true, uint64_t(used + 1), false, false);
                if (gs.measured >= 64) g.game_motion_logged = true;
            }
        }
    if(t_ic) t_ic->mark(kIcMotion);
        bool use_replay_motion = false;
        // Tier 1 from the game's own draws replayed with stream output (producers.cpp "Draw replay"):
        // per-object motion where the game's own motion texture is unavailable.
        // Seal the current recording even when this evaluation must reset history.
        // Leave an ambiguous frame unsealed: replay requires the immediately
        // preceding frame's sealed positions, so neither adjacent pair uses it.
        if (g.replay_ok && !unstable_viewport && inl && !(saved && saved->at_present)) {
            // The replayed positions of the game's draws hold its own shift, unless it moves its viewport instead.
            float viewport_jitter[2] = {static_cast<float>(ours_px[0]), static_cast<float>(ours_px[1])}, held_px[2] = {0.f, 0.f};
            for (int k = 0; k < 2 && taa.way != na::taa::Way::None; ++k) {
                if (taa.unread) held_px[k] = std::numeric_limits<float>::quiet_NaN(); // and how much is not known on this frame
                else if (taa.read) (taa.by_viewport ? viewport_jitter : held_px)[k] += static_cast<float>(taa.game[k]);
            }
            // The screen's own motion the pass compares each draw with, to learn which draws move by
            // themselves (core/replay_movers.hpp): the camera this frame used, or with no camera the
            // screen motion fitted for this pair. Neither: nothing is learned from this frame.
            na::j2::replay_motion::Reference learn{};
            learn.depth_far = in.depth_clear;
            if (!measured && in.tier2_valid_flag) {
                learn.mode = 1;
                std::memcpy(learn.matrix, in.inv_view_proj_current.m, sizeof learn.matrix);
                learn.fix = in.fix;
            } else if (measured && flow_tier.screen_model && !folded_flow) { // a folded model is in folded pixels: nothing learned
                learn.mode = 2;
                learn.model = flow_tier.screen_model;
            }
            const auto rm = g.replay.Record(l, g.queue.Get(), g.depth32.Get(), rw, rh, reversed,
                                            hist_reset || in_tier1_fed ||
                                            depth_msaa || !vpj_mode() || (g.jitter_on && !sample_known), viewport_jitter, &learn,
                                            raster_border, held_px);
            if (rm.motion && !in_tier1_fed && na::settings::Get().j2_draw_replay.load(std::memory_order_relaxed)) {
                in_tier1_fed = true;
                use_replay_motion = true;
                in.tier1_motion = rm.motion;
                in.tier1_valid = rm.valid;
                in.tier1_valid_flag = true;
                in.tier1_source = na::motion::Tier1Source::Engine;
            }
        }
        if (smear_mode() == 1) { // smear test: no motion at all (identity reprojection, no other tier)
            na::camera::Matrix unit{};
            unit[0] = unit[5] = unit[10] = unit[15] = 1.0;
            in.inv_view_proj_current = to_mat4(unit);
            in.tier1_valid_flag = in.tier3_valid_flag = in.estimated_valid_flag = false;
            in.fix = nullptr;
            in.jitter_current_px[0] = in.jitter_current_px[1] = 0.f;
        }
        na::motion::gpu::Outputs o{};
        o.xy = g.motion.Get();
        o.provenance = g.provenance.Get();
        o.width = rw; // the active extent (top left); render pixels
        o.height = rh;
        if (sampled_mode != na::fold::Mode::Off) { // straight into the level's folded plane (UNORDERED_ACCESS at rest)
            const auto sb = na::fold::BlockFor(sampled_mode);
            const auto sp = na::fold::Pick(sampled_mode);
            const auto& planes = g_fold.pass.PlanesFor(sampled_mode);
            o.xy = sampled_motion;
            o.width = planes.w; o.height = planes.h; // the provenance's top left holds the kept pixels' tags
            o.block_x = sb.x; o.block_y = sb.y; o.pick_x = sp.x; o.pick_y = sp.y;
            o.source_width = rw; o.source_height = rh;
        }
        na::motion::gpu::RecordedSuppliers suppliers;
        have_motion = !measured_failed && g.arbiter.Dispatch(l, in, o, g.slot, &suppliers);
        if (suppliers.camera_with_residual_available) recorded(Tool::CameraResidual);
        if (!suppliers.estimated) {
            pending.recovery_tools &= uint8_t(~referee::Bit(Tool::ScreenFit));
            pending.recovery_applied &= uint8_t(~referee::Bit(Tool::ScreenFit));
        }
        if (have_motion && use_replay_motion && in.tier1_valid_flag) g.replay_fed_frame = g.frame;
    }
    if(t_ic) t_ic->mark(kIcAO);
    if (!have_motion) {
        if (inl) { // hand the game's list back with the scene colour in its own state
            if(!late_input)addsub(b, color.Get(), csub, color_source, sc);
            flush(l, b);
        } else {
            l->Close();
        }
        if (measured_failed) { // not a fault of the list: nothing is latched, the next frame tries again
            ++g.stats.measured_unavailable;
            if (!no_camera && !checking_camera_cut) g.measured_refused = true; // the next frame uses the trusted camera, with a reset
            reason(!pending.compute_flow.context ? "No camera in use, and motion could not be measured: the measuring pass is not available (see the j2measured line)."
                                                 : "No camera in use, and motion could not be measured: this pair's pass failed (see the j2measured line).");
            return false;
        }
        reason("Stopped: motion vectors could not be built.");
        g.latched = true;
        note_retryable_latch("motion vectors could not be built");
        return false;
    }
    b.push_back(uav_barrier(g.motion.Get()));
    add(b, g.motion.Get(), UAV, NPSR);
    flush(l, b);
    sharpen::NoteScene(color->GetDesc().Format);
    if (deferred) { // render-small: depth/motion retained for Present
        // This early return skips the DLAA mask gate below. Retire only the reusable slot.
        see_through_listen(false);
        if (g.slot < 2 * kRing) g_see.held[g.slot].reset();
        if (!skip_color && !late_input) addsub(b, color.Get(), csub, color_source, sc);
        add(b, g.motion.Get(), NPSR, UAV);
        if (place) taa12_deliver(l, b, *place, g.color_in.Get(), NPSR); // the picture as drawn: DLSS smooths it at Present
        flush(l, b);
        if (!inl && FAILED(l->Close())) { reason("Render-small: could not close the depth and motion list."); g.latched = true; return false; }
        const bool carry = g.def.valid && g.def.reset; // a reset whose frame never reached DLSS still applies
        g.def.valid = true;
        g.def.frame = g.frame;
        // With the game's own TAA running, the finished picture has the game's shift resolved already.
        g.def.jx = static_cast<float>(cam.jitter_px_x - (place ? 0.0 : taa.told(0)));
        g.def.jy = static_cast<float>(cam.jitter_px_y - (place ? 0.0 : taa.told(1)));
        // The smaller window measures its motion like DLAA when the frame has no camera (or the pictures contradict
        // it), so the resets of a measured pair apply here too: its first picture, and a cut the pictures show.
        if (measured_no_pair) { ++g.stats.measured_no_pair; g.stats.measured_last_no_pair = pending.compute_flow.no_pair; }
        if (measured_cut) ++g.stats.measured_cut_resets;
        g.def.reset = hist_reset || measured_no_pair || measured_cut || carry;
        g.def.camera_valid = !no_camera;
        pending.reset = g.def.reset; // the measuring stage counts a restart as answered from this frame on
        g.def.reversed = reversed;
        g.def.w = w; g.def.h = h;
        g.def.vp_cur = cam.view_proj_current_row; g.def.vp_prev = cam.view_proj_previous_row; g.def.inv_cur = cam.inv_view_proj_current_row;
        g.def.eye = cam.position; g.def.forward = cam.forward;
        g.def.camera_source = pending.camera_source; g.def.camera_age = pending.camera_age;
        g.def.selection_version = pending.selection_version;
        g.def.tracker_restart = tracker_restart; g.def.cut_reason = cam.cut_reason;
        g.def.flow_ran = flow_tier.total != nullptr || flow_tier.residual != nullptr || flow_tier.fix != nullptr;
        g.def.motion_origin = pending.compute_flow.origin;
        g.def.cut = compute_flow::CutShowOf(pending.compute_flow);
        g.def.scene_color = g.color_in.Get();
        g.def.flow_jitter_x=pending.compute_flow.frame.jitter[0];g.def.flow_jitter_y=pending.compute_flow.frame.jitter[1];
        g.def.flow_jitter_convention=pending.compute_flow.colour_convention;g.def.flow_jitter_epoch=pending.compute_flow.colour_epoch;
        g.def.flow_residual = flow_tier.residual; g.def.flow_valid = flow_tier.valid; g.def.flow_mask = flow_tier.mask;
        if (saved && saved->at_present) ++g.stats.small_present_source;
        else { ++g.stats.small_deferred; g.small_color = color_id; g.small_depth = depth_id; g.small_csub = csub; g.small_dsub = dsub; }
        g.stats.width = w; g.stats.height = h;
        g.stats.color_format = static_cast<uint32_t>(cd.Format);
        g.stats.render_w = rw; g.stats.render_h = rh;
        g.stats.jitter_phases = jitter_phases();
        {   // said once per change, in the same words as the DX11 route
            static uint32_t said = 0;
            static const char* said_sequence = nullptr;
            const auto& set = na::settings::Get();
            const char* const sequence = neural_alias::jitter_sequence_name(set.j2_jitter_r2.load(std::memory_order_relaxed) != 0,
                g.stats.jitter_phases, na::dlss::UsingFsr316(), set.j2_preset.load(std::memory_order_relaxed));
            if (said != g.stats.jitter_phases || said_sequence != sequence) {
                said = g.stats.jitter_phases; said_sequence = sequence;
                const bool blocks = g_fold.spacing.block.x * g_fold.spacing.block.y > 1;
                na::eventlog::Emit("jitter_cycle", "api=dx12 positions=%u sequence=%s method=%s render=%ux%u output=%ux%u", said, sequence,
                                   blocks ? "upscaled-shading" : g.rw < g.ow ? "upscaled" : "dlaa", g.rw, g.rh, g.ow, g.oh);
            }
        }
        taa12_ran(taa, place, true);
        *out_list = l;
        return true;
    }
    if(t_ic) t_ic->mark(kIcSetup);
    // 4. DLSS at native resolution
    na::dlss::EvalDesc e{};
    e.color = g.color_in.Get();
    // Jitter shift: the declared offset moved into the colour, so the picture does not shake.
    bool shifted = false;
    flush(l, b); // colour is readable (NON_PIXEL_SHADER_RESOURCE) before the shift reads it
    if (!vpj_mode() && (cam.jitter_px_x != 0 || cam.jitter_px_y != 0) && na::settings::Get().j2_jitter_shift.load(std::memory_order_relaxed) != 0 &&
        jshift_target(g.jshift, rw, rh, typed(cf))) {
        shifted = jshift_dispatch(l, e.color, g.jshift.Get(), rw, rh, typed(cf), static_cast<float>(cam.jitter_px_x), static_cast<float>(cam.jitter_px_y), g.slot);
        if (shifted) {
            b.push_back(uav_barrier(g.jshift.Get()));
            add(b, g.jshift.Get(), UAV, NPSR);
            flush(l, b);
            e.color = g.jshift.Get();
        }
    }
    e.depth = g.depth32.Get();
    e.motion = g.motion.Get();
    e.output = g.output.Get();
    e.render_w = e.max_render_w = rw; // active extent at the top left of the inputs
    e.render_h = e.max_render_h = rh;
    e.out_w = ow;
    e.out_h = oh;
    e.quality = base_quality;
    e.preset = PresetFor(preset_setting, e.quality);
    e.view_id = kViewId;
    if (phys && phys->world_level) {
        const auto level = phys->world_level;
        e.view_id = kViewId + 0x100 + level;
    }
    const auto declared = debug_jitter.Declared(static_cast<float>(cam.jitter_px_x), static_cast<float>(cam.jitter_px_y));
    e.jitter_x = declared.x;
    e.jitter_y = declared.y;
    if (inl) {
        g.stats.inline_jitter_x = e.jitter_x;
        g.stats.inline_jitter_y = e.jitter_y;
    }
    e.reset = hist_reset;
    if (measured_no_pair) {
        // The first picture of a pair: nothing to measure against yet. DLSS starts a new history on
        // it (a reset needs no motion), and the next frame is measured against it.
        if (!e.reset) { ++g.stats.measured_no_pair; restart_why = RestartWhy::NoPair; }
        g.stats.measured_last_no_pair = pending.compute_flow.no_pair;
        e.reset = true;
    } else if (measured_cut && !e.reset) {
        // A scene cut measured on an earlier pair, learned without waiting on the GPU: this frame
        // carries the reset. Until now those frames showed their own picture (RecordCutShow below).
        ++g.stats.measured_cut_resets;
        e.reset = true;
        restart_why = RestartWhy::SceneCut;
        char numbers[256] = "";
        na::j2::compute_flow::FormatCutNumbers(numbers, sizeof numbers);
        na::eventlog::Emit("camera_cut", "api=dx12 frame=%llu verdict=reset_confirmed_by_pictures %s", static_cast<unsigned long long>(g.frame), numbers);
    }
    e.hdr = is_float_color(cf);
    e.depth_inverted = reversed;
    if (fsr && cam.valid) na::fsr316::SetPerspective(e, cam.view_proj_current_row);
    g.stats.depth_reversed = reversed;
    e.auto_exposure = true;
    {
        // The tester 2026-11-04: after a few mode changes DLAA turned dark (highlights pinned near 1.0
        // in DLSS's raw output, run p27200) and stayed dark; Quality, on its own feature, was fine.
        // Coming back to DLAA from render-small therefore starts a fresh DLAA feature, so no state
        // the old one built up survives a mode change.
        static uint64_t small_seen = 0;
        if (g.stats.small_dlss != small_seen) { small_seen = g.stats.small_dlss; na::dlss::ReleaseView(kViewId); ++g.stats.dlaa_fresh_features; }
    }
    if (smear == 2 && smear_ones(l, rw, rh)) e.bias_current_color = g_smear.ones.Get();
    {   // smear test 4: preset L on a fresh feature, and a fresh one again afterwards (presets apply at creation)
        static bool preset_test = false;
        if ((smear == 4) != preset_test) { preset_test = smear == 4; na::dlss::ReleaseView(kViewId); e.reset = true; }
        if (smear == 4) e.preset = 12; // NVSDK_NGX_DLSS_Hint_Render_Preset_L
    }
    g.since_restart = e.reset ? 0u : g.since_restart + 1u; // jitter/ramp-after-restart
    // Fold the shading (core/fold_shading.hpp). The mode on screen keeps running while everything a newly
    // asked mode needs is made beside it, off the frame; the screen changes once it all exists (Handover).
    ID3D12Resource* const full_color = e.color; // full size: what a measured cut shows (RecordCutShow)
    na::fold::Mode fold_shown = na::fold::Mode::Off;
    e.ordered_feature_group = kViewId;
    {
        using na::fold::Mode;
        const bool world_owns_frame = (phys && phys->world_level) || na::scale::AutomaticWorldOwnsNextFrame();
        const Mode asked = world_owns_frame ? Mode::Off : na::fold::ModeFrom(na::settings::Get().j2_fold_mode.load(std::memory_order_relaxed));
        const char* why = nullptr;
        if (asked != Mode::Off || g_fold.pass.hand.shown != Mode::Off) {
            const DXGI_FORMAT in_format = e.color->GetDesc().Format;
            if (rw != w || rh != h || (!place && (ow != w || oh != h))) why = "the picture is not at full size on this path";
            else if (smear >= 0) why = "a smear test is running"; // smear_mode(): -1 when no test runs
            else if (g_fold.vrs_checked && !g_fold.vrs_ok) why = na::fold::kNoCoarseShading; // refused: a level without the shading saving is not faster than DLAA
            else if (!fold_init()) why = "the fold pass could not be prepared on this graphics card";
            else for (const Mode m : {asked, g_fold.pass.hand.shown})
                if (m != Mode::Off && !why && !fold_targets(m, rw, rh, in_format, ow, oh, of)) why = "the folded working textures could not be made for this colour format";
        }
        fold_why(why);
        if (why) ++g_fold.unable_frames;
        // One DLSS feature at a time (coordinator 2026-11-27). The mode asked for is ready once its folded
        // planes (above) and its measured-motion working set exist and its DLSS feature has been made: that
        // is started right after an Evaluate (below) on a thread of its own, and the next frame shows the
        // mode, waiting here only for whatever of NVIDIA's work is left (about none when a frame takes
        // longer than the creation). The old mode's feature is never evaluated after the new one exists.
        bool ready = false;
        g_fold.prepare_wait_ms = 0;
        const Mode shown_before = g_fold.pass.hand.shown;
        const Mode target = why ? Mode::Off : (asked != Mode::Off && asked == g_fold.pass.hand.refused ? shown_before : asked);
        if (target != shown_before) {
            bool others = true;
            // Only flow/small-picture-at-levels measures a level at its own size; otherwise nothing would use this set.
            if (measured && (target == Mode::Off || na::settings::Get().flow_small_picture_at_levels.load(std::memory_order_relaxed) != 0)) {
                const auto blk = na::fold::BlockFor(target);
                const unsigned mw = target == Mode::Off ? rw : na::fold::Folded(rw, blk.x), mh = target == Mode::Off ? rh : na::fold::Folded(rh, blk.y);
                na::j2::compute_flow::Prepare(g.device.Get(), g.queue.Get(), mw, mh);
                // Waits only while that size is being built: a size the flow cannot work at (too small) leaves the
                // level on the whole picture's motion, as before.
                others = na::j2::compute_flow::Ready(mw, mh) || !na::j2::compute_flow::Building(mw, mh);
                // ...and for at most 1.5 s: the mode never waits on a working set that does not come.
                static ULONGLONG waiting_since = 0;
                if (others) waiting_since = 0;
                else if (!waiting_since) waiting_since = GetTickCount64();
                else if (GetTickCount64() - waiting_since > 1500) others = true;
            }
            if (others) {
                na::dlss::EvalDesc want{};
                if (target == Mode::Off) want = e;
                else na::fold::Pass::Describe(e, target, kFoldViewId, preset_setting, &want);
                auto st = na::dlss::PreparedState(want);
                if (st == na::dlss::Prepared::Making) {
                    st = na::dlss::WaitPrepared(want, &g_fold.prepare_wait_ms);
                    g_fold.prepare_wait_longest_ms = (std::max)(g_fold.prepare_wait_longest_ms, g_fold.prepare_wait_ms);
                }
                if (st == na::dlss::Prepared::Ready) ready = true;
                else if (st == na::dlss::Prepared::Failed) {
                    g_fold.pass.hand.Refuse(target);
                    fold_why("NVIDIA did not make the DLSS feature for this level");
                    na::eventlog::Emit("fold", "REFUSED %s: NVIDIA did not make its DLSS feature (%ux%u -> %ux%u). The screen stays on %s.",
                                       na::fold::Name(target), want.render_w, want.render_h, want.out_w, want.out_h, na::fold::Name(shown_before));
                } else if (st == na::dlss::Prepared::None) {
                    g_fold.prepare_desc = want; // started right after this frame's Evaluate
                    g_fold.prepare_after = true;
                }
            }
        }
        if (world_owns_frame) g_fold.prepare_after = false;
        const auto step = g_fold.pass.hand.Begin(asked, !why && !world_owns_frame, ready);
        if (step.switched)
            g_fold.release_view_after = shown_before == Mode::Off ? kViewId : kFoldViewId + static_cast<uint64_t>(shown_before);
        // Planes of a mode neither on screen nor asked for are given back (a few seconds later: Collect).
        for (const Mode m : {Mode::Quality, Mode::Performance})
            if (m != step.show && m != asked) g_fold.pass.Release(m);
        g_fold.pass.Collect();
        // This frame's scene was drawn in blocks only if that was asked for before its draws were recorded.
        const bool coarse = g_fold.rate_set != 0 && g.frame > g_fold.rate_frame;
        if (step.show_reset) {
            if (!e.reset) restart_why = RestartWhy::Level;
            e.reset = true;
        }
        // Sampled motion holds only the kept pixels of the level decided before this point. Should the
        // screen not show that level after all (refused, or its planes were made again), this frame has no
        // usable motion: DLSS restarts its history on it (a reset needs no motion), and the log says so.
        const bool sampled_ok = sampled_mode != Mode::Off && step.show == sampled_mode &&
                                g_fold.pass.PlanesFor(sampled_mode).motion.Get() == sampled_motion;
        if (sampled_mode != Mode::Off && !sampled_ok) {
            if (!e.reset) restart_why = RestartWhy::Motion;
            e.reset = true;
            na::eventlog::Emit("fold", "sampled motion for %s not usable at frame %llu (screen shows %s): DLSS history restarted on this frame",
                               na::fold::Name(sampled_mode), static_cast<unsigned long long>(g.frame), na::fold::Name(step.show));
        }
        if (step.show != Mode::Off) {
            na::dlss::EvalDesc fe{};
            g_fold.pass.Record(l, e, step.show, g.slot, false, &fe, kFoldViewId, preset_setting, sampled_ok);
            e = fe;
            fold_shown = step.show;
            ++(coarse ? g_fold.coarse_frames : g_fold.fine_frames);
        }
        ++g_fold.shown_frames[static_cast<uint32_t>(step.show)];
        const auto cs = na::observe::GetCoarseShadingStats();
        if (step.switched)
            na::eventlog::Emit("fold", "SWITCHED to %s at frame %llu: DLSS input %ux%u -> output %ux%u, coarse shading %s, history %s. asked=%s switches=%llu refusals=%llu",
                               na::fold::Name(step.show), static_cast<unsigned long long>(g.frame), e.render_w, e.render_h, e.out_w, e.out_h,
                               g_fold.vrs_ok ? "available" : "NOT available", step.show_reset ? "restarted" : "already warm",
                               na::fold::Name(asked), static_cast<unsigned long long>(g_fold.pass.hand.switches), static_cast<unsigned long long>(g_fold.pass.hand.refusals));
        if ((asked != Mode::Off || step.show != Mode::Off) && g.frame % 600 == 0)
            na::eventlog::Emit("fold", "asked=%s shown=%s warming=%s good=%u | frames dlaa=%llu quality=%llu performance=%llu warm=%llu warm_failed=%llu drawn_in_blocks=%llu drawn_per_pixel=%llu unable=%llu | "
                               "coarse rate=%u draws=%llu sets=%llu restores=%llu no_interface=%llu shaders_on_surface{rewritten=%llu nothing_to_do=%llu refused=%llu new_style_left=%llu new_style_partly=%llu} | jitter phases=%u declared=%.4f,%.4f input=%ux%u kept_pixel=last flow_rules=strict motion=%s sampled_pairs=%llu folded_nvidia=%llu",
                               na::fold::Name(asked), na::fold::Name(step.show), na::fold::Name(g_fold.pass.hand.preparing), g_fold.pass.hand.waited,
                               static_cast<unsigned long long>(g_fold.shown_frames[0]), static_cast<unsigned long long>(g_fold.shown_frames[1]),
                               static_cast<unsigned long long>(g_fold.shown_frames[2]), static_cast<unsigned long long>(g_fold.warm_frames),
                               static_cast<unsigned long long>(g_fold.warm_failed), static_cast<unsigned long long>(g_fold.coarse_frames),
                               static_cast<unsigned long long>(g_fold.fine_frames), static_cast<unsigned long long>(g_fold.unable_frames),
                               cs.rate, static_cast<unsigned long long>(cs.draws), static_cast<unsigned long long>(cs.sets),
                               static_cast<unsigned long long>(cs.restores), static_cast<unsigned long long>(cs.unavailable),
                               static_cast<unsigned long long>(cs.on_surface), static_cast<unsigned long long>(cs.on_surface_same),
                               static_cast<unsigned long long>(cs.on_surface_refused), static_cast<unsigned long long>(cs.on_surface_new_style),
                               static_cast<unsigned long long>(cs.on_surface_partly),
                               jitter_phases(), e.jitter_x, e.jitter_y, e.render_w, e.render_h,
                               folded_flow ? "folded-search" : sampled_mode != Mode::Off ? "sampled" : "whole", static_cast<unsigned long long>(na::j2::compute_flow::GetStats().sampled_pairs),
                               static_cast<unsigned long long>(g_folded_nvidia_pairs.load(std::memory_order_relaxed)));
        g_fold.st.asked.store(static_cast<uint32_t>(asked), std::memory_order_relaxed);
        g_fold.st.shown.store(static_cast<uint32_t>(step.show), std::memory_order_relaxed);
        g_fold.st.warming.store(static_cast<uint32_t>(g_fold.pass.hand.preparing), std::memory_order_relaxed);
        g_fold.st.good.store(g_fold.pass.hand.waited, std::memory_order_relaxed);
        g_fold.st.refused.store(static_cast<uint32_t>(g_fold.pass.hand.refused), std::memory_order_relaxed);
        g_fold.st.w.store(e.render_w, std::memory_order_relaxed);
        g_fold.st.h.store(e.render_h, std::memory_order_relaxed);
    }
    {   // VARIANT: dlss/see-through-mask: where the game painted something see-through over the scene this frame.
        namespace st = na::j2::see_through;
        na::memory_watch::Tick(g.device.Get()); // the card's memory budget, once a second (diag/memory_watch.hpp)
        const char* see_why = nullptr;
        if (!na::settings::Get().j2_see_through.load(std::memory_order_relaxed)) see_why = "switched off";
        else if (na::memory_watch::Short()) see_why = "graphics memory is short (released until it is enough again)";
        else if (fold_shown != na::fold::Mode::Off) see_why = "an upscaled level is shown (DLAA only for now)";
        else if (smear >= 0) see_why = "a smear test is running";
        else if (place_input) see_why = "the game's temporal pass blends another picture than the scene picture";
        else if (color_msaa || csub != 0) see_why = "the scene picture is multisampled or not a plain picture";
        else if (rw != w || rh != h || (phys && phys->world_level)) see_why = "the picture is not at full size on this path";
        see_through_listen(!see_why); // nothing is copied while the mask is not used
        if (see_why && g.slot < 2 * kRing) g_see.held[g.slot].reset(); // this slot's last pass has left the card
        if (!see_why) {
            auto see_t = g_see.targets;
            if (!see_t || !see_t->below || !see_t->Fits(color.Get())) {
                see_t = std::make_shared<st::Targets>();
                if (!st::Make(g.device.Get(), color.Get(), true, *see_t)) see_t.reset();
                std::atomic_store(&g_see.targets, see_t);
                g_see.last_frame = 0;
                na::eventlog::Emit("see_through", "api=dx12 working pictures %s for %ux%u", see_t ? "made" : "COULD NOT be made", w, h);
                na::vram::Set("see_through_dx12", see_t ? na::vram::SizeOf(see_t->below.Get()) + na::vram::SizeOf(see_t->mask.Get()) : 0,
                              "the see-through mask: a copy of the scene before its first see-through draw, and the mask");
            }
            if (g.slot < 2 * kRing) g_see.held[g.slot] = see_t; // kept until this slot's frame has left the card
            if (see_t) {
                const bool see_follows = g_see.last_frame && g.frame == g_see.last_frame + 1;
                if (inl) na::gputime::Begin(l, 3);
                const bool see_made = st::Mask(g_see.pass, l, *see_t, g.color_in.Get(), typed(g.color_in->GetDesc().Format), typed(cf), g.slot, 2 * kRing);
                if (inl) na::gputime::End(l, 3);
                g_see.last_frame = g.frame;
                if (see_made && see_follows) { e.bias_current_color = see_t->mask.Get(); g_see.masks.fetch_add(1, std::memory_order_relaxed); }
                else g_see.not_used.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (g.frame % 600 == 0) {
            const auto see_gt = na::gputime::GetStats(3);
            na::eventlog::Emit("see_through", "api=dx12 state=%s why=\"%s\" masks_given=%llu frames_not_used=%llu copies_recorded=%llu scene_shading_draws=%llu "
                               "unknown_reads=%llu other_state=%llu not_kept=%llu shaders_judged=%zu mask_gpu_ms last=%.3f avg=%.3f samples=%llu",
                               see_why ? "off" : "on", see_why ? see_why : "", static_cast<unsigned long long>(g_see.masks.load()),
                               static_cast<unsigned long long>(g_see.not_used.load()), static_cast<unsigned long long>(g_see.copies.load()),
                               static_cast<unsigned long long>(g_see.shading_draws.load()), static_cast<unsigned long long>(g_see.unknown_reads.load()),
                               static_cast<unsigned long long>(g_see.other_state.load()), static_cast<unsigned long long>(g_see.not_kept.load()),
                               [] { std::lock_guard<std::mutex> see_lock(g_see.m); return g_see.shading.size(); }(), see_gt.last_ms, see_gt.avg_ms,
                               static_cast<unsigned long long>(see_gt.samples));
        }
    }
    if (t_ic) t_ic->mark(kIcEvaluate);
    bool history_reset = false;
    // DLSS's own GPU time in the status line (dlss_gpu_ms; it read 0.00 on this path, so a slow stretch could
    // not be put on DLSS or cleared of it). Only on the game's own list: the timer learns of the submission
    // from the game's ExecuteCommandLists.
    if (inl) na::gputime::Begin(l);
    {   // VARIANT: dlss/levels-warmed-at-start: the levels' features as they will be asked for, made and released in
        // the background before DLAA's first one (once per picture size).
        static uint32_t warmed_w = 0, warmed_h = 0;
        if (e.render_w == e.out_w && e.render_h == e.out_h && (warmed_w != e.out_w || warmed_h != e.out_h)) {
            warmed_w = e.out_w;
            warmed_h = e.out_h;
            na::dlss::EvalDesc q{}, p{};
            na::fold::Pass::Describe(e, na::fold::Mode::Quality, kFoldViewId, preset_setting, &q);
            na::fold::Pass::Describe(e, na::fold::Mode::Performance, kFoldViewId, preset_setting, &p);
            na::dlss::WarmLevels(q, p);
        }
    }
    // Decided before the upscaler: the sharpener that follows keeps the game's alpha when it can (sharpen::CanKeepAlpha), else
    // the upscaler's own small pass puts it back (EvalDesc::keep_scene_alpha). It is then written over our copy of the game's
    // full-size colour, as on the DX11 route. Not with a projection window, whose result may be shown again next frame, nor
    // when this frame did not make that copy itself.
    const int debug_view = g_debug_view.load(std::memory_order_relaxed);
    const bool debug_shown = debug_view >= 1 && debug_view <= 3;
    const uint32_t sharpen_strength = debug_shown || smear == 3 || place ? 0u // in the place of the game's TAA it becomes the game's own history
        : na::settings::SharpenStrength(na::settings::Get().j2_sharpness.load(std::memory_order_relaxed), tool == Tool::Sharpen);
    const bool sharpen_keeps_alpha = fsr && sharpen_strength && !windowed && !skip_color &&
        sharpen::CanKeepAlpha(g.device.Get(), g_sharpen, 2 * kRing, g.color_in.Get(), g.ow, g.oh, cf);
    if (sharpen_keeps_alpha) e.keep_scene_alpha = false;
    na::level_change::BeforeFrame(g.queue.Get(), g.device.Get(), {e.view_id, static_cast<uint32_t>(e.quality), e.out_w, e.out_h}, "dx12");
    const bool evaluated = na::dlss::Evaluate(l, e, &history_reset);
    if (inl) na::gputime::End(l);
    {   // One DLSS feature at a time (the fold block above): the view the old mode used is released on the
        // frame the new one is shown, and the next mode's feature is started now, right after this Evaluate.
        if (g_fold.release_view_after) { na::dlss::ReleaseView(g_fold.release_view_after); g_fold.release_view_after = 0; }
        // (DLSS <-> FSR 3.1 being switched refuses frames for a moment: not the level's fault.)
        if (evaluated) g_fold.pass.hand.EvaluationSucceeded();
        else if (fold_shown != na::fold::Mode::Off && !na::dlss::UpscalerSwitchPending()) {
            const auto backend = na::dlss::GetStats();
            const bool refused = g_fold.pass.hand.EvaluationFailed(fold_shown);
            if (refused) fold_why(backend.reason);
            na::eventlog::Emit("fold", "%s %s at frame %llu: %s (jitter=%.3f,%.3f input=%ux%u)",
                               refused ? "REFUSED" : "retrying", na::fold::Name(fold_shown),
                               static_cast<unsigned long long>(g.frame), backend.reason, e.jitter_x, e.jitter_y, e.render_w, e.render_h);
        }
        if (g_fold.prepare_after) {
            g_fold.prepare_after = false;
            na::dlss::PrepareFeature(g_fold.prepare_desc);
        }
    }
    if (evaluated) e.reset = history_reset;
    pending.reset = e.reset;
    // The Referee's account: once for every frame DLSS was given with a restart. One the route gave no reason
    // for is DLSS's own working set made anew (its first frame, a level, a size, DLSS | FSR 3.1).
    if (evaluated && e.reset) na::referee::gpu::NoteRestart(restart_why != RestartWhy::Unsaid ? restart_why : RestartWhy::Feature);
    if (evaluated && g_live_fg.load(std::memory_order_relaxed) && na::fg::WantsInputs()) {
        // Live Frame Generation: the depth and motion DLSS just used, with no game camera (the
        // all-zero camera of the offline proof) and a reset on our confirmed scene cut.
        na::fg::EvalInputs fin{};
        fin.engine_frame = g.frame;
        fin.depth = e.depth;
        fin.motion = e.motion;
        fin.render_w = e.render_w;
        fin.render_h = e.render_h;
        fin.out_w = e.out_w;
        fin.out_h = e.out_h;
        fin.jitter_x = e.jitter_x;
        fin.jitter_y = e.jitter_y;
        fin.mv_scale_x = e.mv_scale_x;
        fin.mv_scale_y = e.mv_scale_y;
        fin.mv_low_res = !e.mv_display_res;
        fin.depth_inverted = e.depth_inverted ? 1u : 0u;
        fin.mv_jittered = e.mv_jittered ? 1u : 0u;
        fin.reset = e.reset ? 1u : 0u;
        fin.reset_reason = !e.reset ? 0u : (measured_cut ? 1u : 2u);
        fin.camera_near = e.camera_near; fin.camera_far = e.camera_far;
        fin.vertical_fov = e.vertical_fov; fin.infinite_depth = e.infinite_depth;
        fin.camera_free = true;
        fin.picture = {na::nr::FrameSource::Dx12, g.frame};
        na::fg::OnEvaluate(l, fin);
    }
    if (evaluated && na::nr::WantsInputs()) {
        // Neural Rendering on the route where NeuralAlias adds DLSS: the depth and motion DLSS just used
        // (NVIDIA's model needs no camera). Copied on this list, published when it is submitted.
        na::nr::EvalInputs nin{};
        nin.depth = e.depth;
        nin.motion = e.motion;
        nin.render_w = e.render_w;
        nin.render_h = e.render_h;
        nin.out_w = e.out_w;
        nin.out_h = e.out_h;
        nin.mv_scale_x = e.mv_scale_x;
        nin.mv_scale_y = e.mv_scale_y;
        nin.mv_low_res = e.mv_display_res ? 0u : 1u;
        nin.depth_inverted = e.depth_inverted ? 1u : 0u;
        nin.reset = e.reset ? 1u : 0u;
        nin.frame = {na::nr::FrameSource::Dx12, g.frame};
        na::nr::OnEvaluate(l, nin);
    }
    {   // The tester saw a flash of colour bars at a switch to Performance (f98ae48c) and the log held nothing
        // about that moment: every frame from a switch on, for a short while, says what DLSS was given.
        static na::fold::Mode last_shown = na::fold::Mode::Off;
        static uint32_t after_switch = 0;
        if (fold_shown != last_shown) { last_shown = fold_shown; after_switch = 12; }
        if (after_switch) {
            --after_switch;
            na::eventlog::Emit("fold", "after switch: frame=%llu level=%s dlss_ok=%d reset=%d input=%ux%u output=%ux%u declared=%.4f,%.4f blocks_asked=%u since_frame=%llu warming=%s",
                               static_cast<unsigned long long>(g.frame), na::fold::Name(fold_shown), evaluated ? 1 : 0, e.reset ? 1 : 0, e.render_w, e.render_h,
                               e.out_w, e.out_h, e.jitter_x, e.jitter_y, g_fold.rate_set, static_cast<unsigned long long>(g_fold.rate_frame),
                               na::fold::Name(g_fold.pass.hand.preparing));
        }
    }
    if (evaluated) pending.jitter_history = jitter_history;
    const bool capture_armed = evaluated && na::capture::j2::Armed();
    if (evaluated && !capture_armed && g_debug_view.load(std::memory_order_relaxed) == 0 &&
        na::capture::j2::RefereeWanted()) {
        na::capture::j2::Planes planes;
        planes.color = e.color;
        planes.motion = e.motion;
        planes.output = e.output;
        na::capture::j2::Identity id;
        id.present_ordinal = g.frame;
        id.jitter_x = e.jitter_x;
        id.jitter_y = e.jitter_y;
        const auto& requested = g.vpj[g.frame % 8];
        if (requested.frame == g.frame && viewport_sample_known && !debug_jitter.value &&
            tool == referee::RecoveryTool::None)
            id.referee_jitter_amount = referee::VerifiedJitterAmount(requested.amount, requested.x, requested.y, // ours alone, beside the game's
                                                                    declared.x - static_cast<float>(taa.told(0)), declared.y - static_cast<float>(taa.told(1))); // full-size pixels (e's are folded ones in a folded mode)
        id.mv_scale_x = e.mv_scale_x;
        id.mv_scale_y = e.mv_scale_y;
        id.reset = e.reset ? 1u : 0u;
        id.dlss_mv_jittered = e.mv_jittered;
        id.dlss_mv_lowres = !e.mv_display_res;
        using na::referee::shadow::Path;
        const auto& route = g.router.Current();
        const auto logical_color = pending.referee_logical_color ? pending.referee_logical_color : color_id;
        na::referee::shadow::Context context{
            {inl ? Path::Inline : Path::Between, pending.referee_boundary}, logical_color, depth_id, route.history_generation, csub};
        context.trial_configuration = current_configuration(e.preset);
        if (recover && !recovering_kept && g.placement_trial.Matches({logical_color, depth_id, route.history_generation,
                                                                    pending.selection_version, g.placement_lighting})) {
            if (g.placement_trial.UsesCandidate() == pending.referee_handoff)
                context.trial_ticket = g.placement_trial.Ticket(g.frame);
        } else if (same_recovery) {
            context.trial_ticket = g.recovery.Ticket(g.frame);
            if (recovering_kept) {
                context.recovery_region = g.placement_trial.RecoveryRegion();
                context.recovery_floor = g.placement_trial.RecoveryFloor();
            }
        }
        pending.capture = na::capture::j2::RecordReferee(l, planes, id, e.render_w, e.render_h, e.out_w, e.out_h, context);
    } else if (evaluated && e.reset) {
        na::referee::gpu::NotifyEvaluationReset();
    }
    // A measured scene cut that DLSS has not been reset for yet: the temporal output still holds the
    // old scene, so those frames show the picture DLSS was given instead. Decided on the GPU, in
    // execution order, with no wait (compute_flow.hpp RecordCutShow). Nothing happens on other frames.
    // (Not on an upscaled frame: the picture DLSS was given is smaller than the output, as on the DX11 route.)
    if (!upscaling && !taa_scales && of == cf && measured && evaluated && pending.compute_flow.pair) {
        b.push_back(uav_barrier(g.output.Get()));
        flush(l, b);
        na::j2::compute_flow::RecordCutShow(l, pending.compute_flow, full_color, g.output.Get());
    }
    if (t_ic) t_ic->mark(kIcFinish);
    if (!evaluated) ++g.stats.dlss_failed;
    else { std::lock_guard<std::mutex> retry_lock(g_latch_retry_m); g_latch_retry.Good(); } // a good stretch forgives an earlier stop
    if (capture_armed) {
        // Evidence capture: copied in this same list right after the evaluate, so the GPU
        // order makes them exactly this evaluation's inputs and raw DLSS output.
        na::capture::j2::Planes cp;
        cp.color = e.color;
        cp.depth = e.depth;
        cp.motion = e.motion;
        cp.output = e.output;
        if (e.color != g.color_in.Get())
            cp.extra[cp.extra_count++] = {"source_color", g.color_in.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        if (e.depth != g.depth32.Get())
            cp.extra[cp.extra_count++] = {"source_depth", g.depth32.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        {   // last frame's HUD sheet as it stood before the game's first HUD draw (a capture's diagnostic)
            std::lock_guard<std::mutex> sheet_lock(g_hud_sheet.m);
            if (g_hud_sheet.has && g_hud_sheet.copy && g_hud_sheet_id.load(std::memory_order_relaxed))
                cp.extra[cp.extra_count++] = {"hud_sheet_before_prev", g_hud_sheet.copy.Get(), D3D12_RESOURCE_STATE_COPY_DEST};
        }
        na::capture::j2::Identity ci;
        ci.present_ordinal = g.frame;
        ci.submission = g.stats.submissions;
        ci.recording = inl ? na::observe::ListRecording(inl) : 0;
        ci.view_color = color_id;
        ci.view_depth = depth_id;
        ci.view_id = static_cast<uint32_t>(e.view_id);
        const auto& rd = g.router.Current();
        ci.route = static_cast<uint32_t>(inl ? na::j2::Route::Inline : na::j2::Route::Between);
        ci.route_mode = static_cast<uint32_t>(g.router.Mode());
        ci.history_generation = rd.history_generation;
        // Inline: the root-layout hash of the consumer class that triggered DLAA, when a class did,
        // else the route's boundary signature.
        ci.insertion_signature = inl ? (g.class_fired ? g.fired_class.root : rd.signature) : 0;
        ci.referee_boundary = pending.referee_boundary;
        ci.color_sub = csub;
        ci.width = e.render_w;
        ci.height = e.render_h;
        ci.color_format = static_cast<uint32_t>(e.color->GetDesc().Format);
        ci.jitter_x = e.jitter_x;
        ci.jitter_y = e.jitter_y;
        ci.mv_scale_x = e.mv_scale_x;
        ci.mv_scale_y = e.mv_scale_y;
        ci.reset = e.reset ? 1u : 0u;
        ci.camera_cut = cam.camera_cut ? 1u : 0u;
        ci.preset = static_cast<uint32_t>(e.preset);
        ci.sharpness = smear == 3 ? 0u : na::settings::Get().j2_sharpness.load(std::memory_order_relaxed);
        ci.debug_view = static_cast<uint32_t>(g_debug_view.load(std::memory_order_relaxed));
        ci.entry_pipeline=g.capture_entry.pipeline;ci.entry_root=g.capture_entry.root;
        ci.entry_destination=g.capture_entry.destination;ci.entry_operation=g.capture_entry.operation;
        ci.entry_barrier=g.capture_entry.barrier;ci.entry_kind=static_cast<uint32_t>(g.capture_entry.op);
        // The native path's own camera and DLSS facts (were blank here; RC 2026-11-06).
        ci.inputs_frame = g.frame;
        ci.camera_valid = !no_camera;
        for (int i = 0; i < 16; ++i) { ci.vp_cur[i] = cam.view_proj_current_row[i]; ci.vp_prev[i] = cam.view_proj_previous_row[i]; ci.inv_vp_cur[i] = cam.inv_view_proj_current_row[i]; }
        for (int i = 0; i < 3; ++i) ci.eye[i] = cam.position[i];
        ci.camera_source = pending.camera_source; ci.camera_age = pending.camera_age;
        ci.selection_version = pending.selection_version;
        ci.tracker_restart = tracker_restart ? 1u : 0u; ci.cut_reason = static_cast<uint32_t>(cam.cut_reason);
        ci.depth_reversed = reversed ? 1u : 0u;
        ci.flow_ran = (flow_tier.total != nullptr || flow_tier.residual != nullptr || flow_tier.fix != nullptr) ? 1u : 0u;
        ci.motion_origin = pending.compute_flow.origin;
        ci.flow_loosen = na::settings::kObjectFlowLoosen;
        ci.raster_jitter_x = static_cast<float>(cam.jitter_px_x); ci.raster_jitter_y = static_cast<float>(cam.jitter_px_y);
        ci.flow_jitter_x=pending.compute_flow.frame.jitter[0];ci.flow_jitter_y=pending.compute_flow.frame.jitter[1];
        ci.flow_jitter_convention=pending.compute_flow.colour_convention;ci.flow_jitter_epoch=pending.compute_flow.colour_epoch;
        ci.dlss_hdr = e.hdr; ci.dlss_depth_inverted = e.depth_inverted; ci.dlss_auto_exposure = e.auto_exposure && !e.exposure;
        ci.dlss_mv_lowres = !e.mv_display_res; ci.dlss_mv_jittered = e.mv_jittered;
        ci.dlss_pre_exposure = e.pre_exposure; ci.dlss_exposure_scale = e.exposure_scale;
        ci.dlss_quality = static_cast<uint32_t>(e.quality); ci.dlss_bias_mask = e.bias_current_color != nullptr;
        ci.jitter_shifted = shifted; ci.smear_mode = smear;
        ci.game_motion_fed = in_tier1_fed;
        // Game velocity candidates: two-channel float/norm
        // textures with exactly the scene's extent, copied in their known state so a capture
        // shows whether the game writes per-pixel motion (vectors on movers, ~0 on walls).
        ComPtr<ID3D12Resource> velocity_hold[2];
        {
            static const uint32_t kVelocityFormats[] = {
                DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_UNORM,
                DXGI_FORMAT_R16G16_SNORM}; // not RG32: J2's own motion and flow planes use it
            static const char* const kVelocityNames[2] = {"velocity_candidate_0", "velocity_candidate_1"};
            na_object_id ids[6] = {};
            const uint32_t found_n = na::observe::FindTextures(kVelocityFormats, 4, w, h, ids, 6);
            uint32_t used = 0;
            for (uint32_t i = 0; i < found_n && used < 2 && cp.extra_count < na::capture::j2::kMaxExtra; ++i) {
                uint32_t st = 0;
                // The same state rule as the scene colour/depth (inline: this list so far; otherwise the
                // batch up to the scene list, then the state carried in). p43052: the queue-only lookup
                // never knew it (the game writes it earlier in the same batch).
                const bool known = state_of(ids[i], 0, &st);
                if (!known) {
                    ++g.stats.velocity_capture_unknown_state;
                    // p19692: still never known. Say why, once per texture (every 600th after that).
                    static std::unordered_map<uint64_t, uint32_t> told;
                    if (told[ids[i]]++ % 600 == 0) {
                        char why[400] = {};
                        na::observe::DescribeStateEvidence(inl ? static_cast<ID3D12CommandList*>(inl) : lists[scene], ids[i], 0, why, sizeof why);
                        uint32_t qs = 0, ss = 0;
                        const bool on_queue = na::observe::KnownSubStateOnQueueNow(g.queue.Get(), ids[i], 0, &qs);
                        const bool in_sub = na::observe::KnownSubStateInCurrentSubmission(ids[i], 0, &ss);
                        char per_list[48] = {}; // batch lists 0..scene: K known, A absent, U unavailable
                        for (UINT k = 0; k <= scene && k < sizeof per_list - 1; ++k) {
                            uint32_t ks = 0;
                            const auto ev = na::observe::ListStateSub(lists[k], ids[i], 0, &ks);
                            per_list[k] = ev == na::observe::StateLookup::Known ? 'K' : ev == na::observe::StateLookup::Absent ? 'A' : 'U';
                        }
                        na::eventlog::Emit("velocity_state", "id=%llu inline=%d scene=%u lists=%s queue_known=%d(0x%x) submission_known=%d(0x%x) evidence=%s",
                                           static_cast<unsigned long long>(ids[i]), inl ? 1 : 0, scene, per_list, on_queue ? 1 : 0, qs, in_sub ? 1 : 0, ss, why);
                    }
                    continue;
                }
                ID3D12Resource* r = na::observe::AcquireResource(ids[i]);
                if (!r) continue;
                velocity_hold[used].Attach(r);
                if (r->GetDesc().SampleDesc.Count != 1 || r == g.motion.Get()) { velocity_hold[used].Reset(); continue; }
                cp.extra[cp.extra_count++] = {kVelocityNames[used], r, static_cast<D3D12_RESOURCE_STATES>(st)};
                ++used;
                ++g.stats.velocity_captured;
            }
            g.stats.velocity_candidates = found_n;
            // The half-size companions (p25748: R16G16_FLOAT at half render size too).
            static const char* const kHalfNames[2] = {"velocity_half_0", "velocity_half_1"};
            ComPtr<ID3D12Resource> half_hold[2];
            na_object_id hids[6] = {};
            const uint32_t half_n = na::observe::FindTextures(kVelocityFormats, 4, (w + 1) / 2, (h + 1) / 2, hids, 6);
            const uint32_t half_n2 = half_n ? half_n : na::observe::FindTextures(kVelocityFormats, 4, w / 2, h / 2, hids, 6);
            uint32_t hused = 0;
            for (uint32_t i = 0; i < half_n2 && hused < 2 && cp.extra_count < na::capture::j2::kMaxExtra; ++i) {
                uint32_t st = 0;
                if (!state_of(hids[i], 0, &st)) { ++g.stats.velocity_capture_unknown_state; continue; }
                ID3D12Resource* r = na::observe::AcquireResource(hids[i]);
                if (!r) continue;
                half_hold[hused].Attach(r);
                if (r->GetDesc().SampleDesc.Count != 1) { half_hold[hused].Reset(); continue; }
                cp.extra[cp.extra_count++] = {kHalfNames[hused], r, static_cast<D3D12_RESOURCE_STATES>(st)};
                ++hused;
                ++g.stats.velocity_captured;
            }
            pending.capture = na::capture::j2::RecordEvaluation(l, cp, ci);
        }
    }
    if (shifted) { add(b, g.jshift.Get(), NPSR, UAV); flush(l, b); }
    // Release the folded inputs after the evaluator and any capture have finished reading them.
    if (fold_shown != na::fold::Mode::Off) fold_done(l, fold_shown);
    ID3D12Resource* result = g.output.Get();
    if (evaluated) {
        if (debug_shown) {
            b.push_back(uav_barrier(g.output.Get()));
            flush(l, b);
            debug_record(l, debug_view, g.output.Get(), of, g.ow, g.oh, g.rw, g.rh, g.slot); // replaces the DLAA result with the debug picture
        } else if (sharpen_strength) {
            b.push_back(uav_barrier(g.output.Get()));
            add(b, g.output.Get(), UAV, NPSR);
            if (sharpen_keeps_alpha) add(b, g.color_in.Get(), NPSR, UAV);
            flush(l, b);
            ID3D12Resource* const sharpened = sharpen_keeps_alpha ? g.color_in.Get() : g.sharp.Get();
            if (sharpen_record(l, sharpen_strength, of, sharpened, sharpen_keeps_alpha)) {
                recorded(Tool::Sharpen);
                result = sharpened;
                ++g.stats.sharpened_frames;
            }
            add(b, g.output.Get(), NPSR, UAV);
            flush(l, b);
        }
    }
    // 5. result -> scene colour (DLAA) or the upscale destination, everything back to the game's states
    if (evaluated && upscaling) {
        b.push_back(uav_barrier(result));
        add(b, result, UAV, SRC);
        if(!late_input)addsub(b, color.Get(), csub, color_source, sc); // the game's scene colour is left as drawn
        addsub(b, dest.Get(), dsub_out, sdest, DST);
        flush(l, b);
        D3D12_TEXTURE_COPY_LOCATION cs{}, cdst{};
        cs.Type = cdst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        cs.pResource = result;
        cdst.pResource = dest.Get();
        cdst.SubresourceIndex = dsub_out;
        const D3D12_BOX box{0, 0, 0, ow, oh, 1};
        l->CopyTextureRegion(&cdst, 0, 0, 0, &cs, &box);
        add(b, result, SRC, UAV);
        addsub(b, dest.Get(), dsub_out, DST, sdest);
    } else if (evaluated && place) {
        // DLAA's picture into the output of the game's temporal pass; the scene picture is left as drawn.
        b.push_back(uav_barrier(result));
        if(!late_input)addsub(b, color.Get(), csub, color_source, sc);
        taa12_deliver(l, b, *place, result, UAV);
    } else if (evaluated) {
        b.push_back(uav_barrier(result));
        const UINT output_read = color_msaa ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : SRC;
        const UINT color_write = color_msaa ? D3D12_RESOURCE_STATE_RENDER_TARGET : DST;
        add(b, result, UAV, output_read);
        addsub(b, color.Get(), csub, color_source, color_write);
        flush(l, b);
        if (color_msaa) {
            g.msaa.WriteColor(l, result, color.Get(), csub / g.stats.color_mips, w, h, g.slot);
        } else {
            D3D12_TEXTURE_COPY_LOCATION cs{}, cdst{};
            cs.Type = cdst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            cs.pResource = result;
            cdst.pResource = color.Get(); // back into the scene's subresource
            cdst.SubresourceIndex = csub;
            l->CopyTextureRegion(&cdst, 0, 0, 0, &cs, nullptr);
        }
        add(b, result, output_read, UAV);
        addsub(b, color.Get(), csub, color_write, sc);
    } else {
        if(!late_input)addsub(b, color.Get(), csub, color_source, sc);
    }
    // Repeat reads the texture that this recording actually delivered, after submission.
    pending.sets_j2_output = evaluated && !place; // that leaves no DLAA picture in the scene to repeat
    pending.output_from_sharp = result == g.sharp.Get();
    pending.output_kept = result != g.color_in.Get(); // the next frame's copy of the scene goes over that one
    if (sharpen_keeps_alpha && evaluated) { flush(l, b); add(b, g.color_in.Get(), UAV, NPSR); }
    add(b, g.motion.Get(), NPSR, UAV);
    flush(l, b);
    const bool closed = inl ? true : SUCCEEDED(l->Close()); // the game closes its own list
    if (!closed) {
        // A rejected list repeats every frame and may cost the device: stop for this
        // session and say exactly what was being processed. Never retried.
        char why[160];
        std::snprintf(why, sizeof why, "Stopped: the DLAA list was rejected (colour fmt %u mips %u slices %u state 0x%X, depth fmt %u state 0x%X). %s",
                      static_cast<unsigned>(cd.Format), static_cast<unsigned>(cd.MipLevels), static_cast<unsigned>(cd.DepthOrArraySize), sc, static_cast<unsigned>(dd.Format), sd,
                      na::dlss::GetStats().reason);
        reason(why);
        g.latched = true;
        note_retryable_latch("the DLAA list was rejected");
        return false;
    }
    taa12_ran(taa, place, evaluated);
    if (!evaluated) {
        char why[160];
        std::snprintf(why, sizeof why, "DLSS refused the frame: %s", na::dlss::GetStats().reason[0] ? na::dlss::GetStats().reason : "no reason given.");
        reason(why);
        return false; // nothing useful to submit; retried next frame
    }
    if (inl && !place && vpj_mode() && !upscaling && !windowed && !phys && !deferred && !skip_color &&
        rw == ow && rh == oh && viewport_sample_known) {
        // Snapshot the game's actual consumer binding. Host commands do not alter its shadow.
        const auto& entry = g.capture_entry;
        const bool full_reader = entry.op == na::j2::Op::GraphicsEntry &&
            entry.resource == color_id && entry.dst_w == ow && entry.dst_h == oh;
        pending.resolved_raster = na::observe::FinishSceneRaster(inl, color_id, csub, depth_id, dsub,
            full_reader ? entry.destination : 0);
    }
    g.stats.width = w;
    g.stats.height = h;
    g.stats.color_format = static_cast<uint32_t>(cd.Format);
    g.stats.render_w = rw;
    g.stats.render_h = rh;
    g.stats.out_w = ow;
    g.stats.out_h = oh;
    g.stats.jitter_phases = jitter_phases();
    if (upscaling || taa_scales) { ++g.stats.upscaled_frames; g.stats.upscale_note[0] = 0; }
    if (windowed) { ++g.stats.window_frames; g.win.last_eval = g.frame; }
    if (phys) phys_report.result = PhysicalOutcome::Evaluated;
    pending.folded = fold_shown != na::fold::Mode::Off;
    *out_list = l;
    return true;
}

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

// The team audit (SE5-STABILITY-REVIEW-20261107, item 1): the producer for a consumer is
// the newest retained scene recording of the same colour/depth that is unused and ALREADY
// ordered before the consumer on the GPU: submitted (Ready), or earlier in the batch being
// submitted, or the consumer's own list. CPU Close order alone qualifies nothing. g.m held.
// allow_unsubmitted: the pre-existing scene-pass route (no stretch input) also accepts a closed,
// not yet submitted producer of this frame; its order is then only CHECKED at submission
// (producer_order/order_refused), which cannot cancel the recorded work. The Quality step
// route does not use that allowance.
const SceneInput* pick_producer_locked(uint64_t color,uint64_t depth,ID3D12CommandQueue* queue,
                                       ID3D12CommandList* const* lists,UINT count,UINT at,bool allow_unsubmitted=false)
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

// The scene colour in this recording: written, and not read since its last write (barriers are not reads).
bool scene_unread_since_write(ID3D12GraphicsCommandList* l, uint64_t color)
{
    std::vector<na::j2::ColorEvent> events;
    if (!na::observe::ListColorEvents(l, color, events)) return false;
    bool written = false, read_after = false;
    for (const auto& e : events) {
        if (e.write) { written = true; read_after = false; }
        else if (e.op != na::j2::Op::Barrier) read_after = true;
    }
    return written && !read_after;
}

// DLAA is handed the scene at the game's temporal pass (`place`: in or over its place; nullptr: right before it, as the
// ordinary hand-over would have done). When the pass is in a list that does not draw the scene (the scene in one list, its
// post-processing in another), DLAA works from the scene's own recording (its camera, states and sample, kept at its
// Close). The game's pass reads that same picture, so the game itself orders the scene's work before this point: a closed
// recording not yet submitted is as good as a submitted one here. True: DLAA was recorded.
bool taa12_fire(ID3D12GraphicsCommandList* l, const TaaPlace12* place, const std::shared_ptr<na::observe::NativeOperation>& op) noexcept
{
    try {
        uint64_t depth = 0, color = 0;
        bool requires_screen = false;
        na::observe::GetLiveSelection(&depth, &color, &requires_screen);
        if (requires_screen || !color || !depth) return false;
        if (!na::settings::EffectsReady() || !g.enabled.load(std::memory_order_relaxed) || Paused()) return false;
        const bool local = na::observe::ListRendersTo(l, color, depth);
        const na::observe::HostWorkScope host; // our commands in the game's list are not the game's
        std::lock_guard<std::mutex> lock(g.m);
        if (g.latched || !g.device || !g.dlss_ready || g.inl_frame == g.frame || g.submitted_frame == g.frame || (local && g.depth_samples > 1)) return false;
        const auto refuse = [&](const char* why) {
            if (!place) return false;
            { std::lock_guard<std::mutex> tl(g_taa12.m); taa12_refused(why); }
            char text[220];
            std::snprintf(text, sizeof text, "The game's own TAA runs this frame: %s.", why);
            reason(text);
            return false;
        };
        if (g.inl.valid) return refuse("the previous frame's DLAA recording was never submitted");
        if (l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return refuse("the temporal pass runs on the game's compute queue: DLAA works before it there");
        const uint64_t rec = na::observe::ListRecording(l);
        if (!rec) return refuse("the recording that holds the game's temporal pass is not known");
        SceneInput saved;
        if (!local) {
            const SceneInput* p = pick_producer_locked(color, depth, g.queue.Get(), nullptr, 0, 0, /*allow_unsubmitted=*/true);
            if (!p) return refuse("the scene's own recording was not kept at its close, so DLAA has no camera or states for it");
            if (p->frame != g.frame) return refuse("the scene's recording kept at its close belongs to another frame");
            saved = *p;
        }
        if (!na::observe::ListStateRestorable(l))
            return refuse("the list that holds the temporal pass cannot have its state restored after DLAA (a bundle ran, or inside a render pass)");
        ID3D12CommandList* one[1] = {l};
        if (local && ((g.jit.valid && g.jit.applied) || !g.inline_camera_submitted)) jitter_batch(one, 1);
        g.inline_sample_locked = true;
        const auto current = na::observe::ListInsertionDecision(l, color);
        PendingHistory pending;
        pending.referee_boundary = na::j2::BoundarySignature(current);
        ID3D12GraphicsCommandList* out = nullptr;
        bool touched = false;
        const uint32_t slot = g.slot;
        t_taa12_place = place;
        const bool ok = record(one, 0, depth, color, &out, pending, l, &touched, local ? nullptr : &saved);
        t_taa12_place = nullptr;
        if (touched && !na::observe::RestoreListState(l)) {
            g.latched = true; // checked as restorable above; this cannot normally happen
            na::capture::j2::Discard(pending.capture, true);
            reason("Stopped: the game's list state could not be restored after DLAA at its temporal pass.");
            return false;
        }
        if (!ok) { ++g.stats.inline_record_failed; na::capture::j2::Discard(pending.capture, true); return false; } // record() counted why
        if (!local) {
            pending.native_source = saved.native_origin; // this scene recording is used: never handed to DLAA a second time
            pending.native_source_serial = saved.native_serial;
        }
        g.slot = (g.slot + 1) % kRing;
        g.inl.list = l;
        g.inl.rec = rec;
        g.inl.frame = g.frame;
        g.inl.slot = slot;
        g.inl.writes = current.writes;
        g.inl.color = color;
        g.inl.history = pending;
        g.inl.boundary = {color, depth, current};
        g.inl.producer = {};
        g.inl.producer_list = g.inl.producer_rec = 0;
        g.inl.dest = 0;
        g.inl.dest_writes = 0;
        g.inl.valid = true;
        g.inl_frame = g.frame;
        g.inl_redirected = false;
        ++g.stats.inline_recorded;
        g_taa12_commit = {};
        if (place && op) {
            for (uint32_t i = 0; i < place->outs; ++i)
                if (place->out[i].descriptor != UINT32_MAX) g_taa12_commit.outs.push_back({place->out[i].descriptor, place->out[i].id});
            if (!g_taa12_commit.outs.empty()) {
                g_taa12_commit.op = op;
                g_taa12_commit.list = uint64_t(na::observe::IdOf(l));
                g_taa12_commit.recording = rec;
                g_taa12_commit.frame = g.frame;
            }
        }
        return true;
    } catch (...) {
        t_taa12_place = nullptr;
        return false;
    }
}

// A render pass is about to begin in a list that drew the scene, and the scene has not been read since: the last point
// where DLAA can be recorded before a reader inside that pass (nothing but draws may run in a pass). Taken when a
// pass with this first attachment held the scene's first reader before (pass_readers), or, with DLAA in the place of the
// game's temporal pass, when the render pass writes one of its proven pictures alone: DLAA's picture then goes into that
// attachment, which keeps its contents through the start, and the render pass's first draw (the temporal pass) is left
// out. Any other shape of it gets DLAA's picture after the render pass has ended (taa12_before_pass).
void handover_before_pass(ID3D12GraphicsCommandList* l, na::observe::ShaderOperationHook::RenderPassStart& p) noexcept
{
    try {
        if (!p.n || !p.rt[0] || p.continues) return;
        if (!na::settings::EffectsReady() || !g.enabled.load(std::memory_order_relaxed) || Paused()) return;
        uint64_t depth = 0, color = 0;
        bool requires_screen = false;
        na::observe::GetLiveSelection(&depth, &color, &requires_screen);
        if (requires_screen || !color || !depth || p.ds == depth) return; // a pass on the scene depth still draws the scene
        for (uint32_t i = 0; i < p.n; ++i) if (p.rt[i] == color) return; // a pass that draws into the scene picture
        if (taa12_holds()) {
            if (p.n != 1 || g_taa12_compute.load(std::memory_order_relaxed)) return;
            na::taa::RouteOne r;
            {
                std::lock_guard<std::mutex> rl(g_taa12_route_m);
                if (g_taa12_route.way != na::taa::Way::StandIn) return;
                r = g_taa12_route.route;
            }
            // More pictures in turn than were seen, several parts, another input than the scene, or a cleared start: after
            // the pass.
            if (r.any_output || r.parts != 1 || !r.Writes(p.rt[0]) || !r.input_is_scene || !(r.slots & 1) || na::observe::ListPredication(l, nullptr, nullptr, nullptr) ||
                (p.access[0] != uint32_t(D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE) &&
                 p.access[0] != uint32_t(D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_DISCARD))) return;
            na::observe::DrawInfo d;
            if (na::observe::ListDrawState(l, d) && d.pixel_count_active) return; // the game counts the pixels drawn: the pass has to run
            TaaPlace12 place;
            place.out[0].resource.Attach(na::observe::AcquireResource(na_object_id(p.rt[0])));
            place.out[0].id = p.rt[0];
            if (!place.out[0].resource || place.out[0].resource->GetDesc().DepthOrArraySize != 1) return;
            place.outs = 1;
            place.w = r.w;
            place.h = r.h;
            place.format = r.format;
            const auto known = na::observe::ListStateSub(l, na_object_id(p.rt[0]), 0, &place.out[0].state);
            if (known == na::observe::StateLookup::Unavailable ||
                (known == na::observe::StateLookup::Known && place.out[0].state != uint32_t(D3D12_RESOURCE_STATE_RENDER_TARGET))) return;
            place.out[0].state = uint32_t(D3D12_RESOURCE_STATE_RENDER_TARGET);
            if (!taa12_fire(l, &place, nullptr)) return;
            p.preserve[0] = true; // DLAA's picture is in the attachment: the pass begins on it
            t_taa12_pending = {uint64_t(na::observe::IdOf(l)), na::observe::ListRecording(l), p.rt[0], g_taa12_frame.load(std::memory_order_relaxed)};
            return;
        }
        if (!na::observe::ListRendersTo(l, color, depth)) return; // another list's scene: the list-boundary hand-over serves it
        if (!scene_unread_since_write(l, color)) return;
        const na::observe::HostWorkScope host; // our commands in the game's list are not the game's
        std::lock_guard<std::mutex> lock(g.m);
        if (g.latched || !g.device || !g.dlss_ready || g.inl_frame == g.frame || g.submitted_frame == g.frame || g.depth_samples > 1) return;
        const auto& pr = g.pass_readers;
        bool match = false;
        for (uint32_t i = 0; pr.color == color && pr.depth == depth && i < pr.n; ++i) match = match || pr.rt[i] == p.rt[0];
        if (!match || !g.inline_mode || verified_native_reader() || g.inl.valid) return;
        const uint64_t rec = na::observe::ListRecording(l);
        if (!rec) { reason("the recording that holds the render pass is not known"); return; }
        if (!na::observe::ListStateRestorable(l)) { reason("the list's state cannot be restored after DLAA here (a bundle ran)"); return; }
        ID3D12CommandList* one[1] = {l};
        if ((g.jit.valid && g.jit.applied) || !g.inline_camera_submitted) jitter_batch(one, 1);
        g.inline_sample_locked = true;
        const auto current = na::observe::ListInsertionDecision(l, color);
        PendingHistory pending;
        pending.referee_boundary = na::j2::BoundarySignature(current);
        ID3D12GraphicsCommandList* out = nullptr;
        bool touched = false;
        const uint32_t slot = g.slot;
        const bool ok = record(one, 0, depth, color, &out, pending, l, &touched);
        if (touched && !na::observe::RestoreListState(l)) {
            g.latched = true; // checked as restorable above; this cannot normally happen
            na::capture::j2::Discard(pending.capture, true);
            reason("Stopped: the game's list state could not be restored after DLAA before its render pass.");
            return;
        }
        if (!ok) { ++g.stats.inline_record_failed; na::capture::j2::Discard(pending.capture, true); return; } // record() counted why
        g.slot = (g.slot + 1) % kRing;
        g.inl.list = l;
        g.inl.rec = rec;
        g.inl.frame = g.frame;
        g.inl.slot = slot;
        g.inl.writes = current.writes;
        g.inl.color = color;
        g.inl.history = pending;
        g.inl.boundary = {color, depth, current};
        g.inl.producer = {};
        g.inl.producer_list = g.inl.producer_rec = 0;
        g.inl.dest = 0;
        g.inl.dest_writes = 0;
        g.inl.valid = true;
        g.inl_frame = g.frame;
        g.inl_redirected = false;
        ++g.stats.inline_recorded;
        static uint64_t before_pass = 0; // g.m held
        if (++before_pass <= 2 || (before_pass & (before_pass - 1)) == 0)
            na::eventlog::Emit("j2_pass_handover", "frame=%llu handovers=%llu pass_rt=%llu access=%u",
                               static_cast<unsigned long long>(g.frame), static_cast<unsigned long long>(before_pass),
                               static_cast<unsigned long long>(p.rt[0]), p.access[0]);
    } catch (...) {
    }
}

// The operation hook, after everything else it does for this operation: the game's temporal pass on its way to being
// recorded (only an operation with its pipeline gets past the first lines). True: DLAA's picture stands in for it, leave
// it out. What is to be done after it is left in t_taa12_now (taa12_after_pass).
bool taa12_before_pass(ID3D12GraphicsCommandList* l, const na::observe::ShaderCall& call) noexcept
{
    using na::taa::Way;
    const uint64_t pipeline = g_taa12_pass.load(std::memory_order_relaxed);
    const TaaPending12 pending = t_taa12_pending;
    if (!pipeline && !pending.list) return false;
    try {
        const bool compute = call.kind == na::observe::ShaderKind::Dispatch;
        const uint32_t vertices = g_taa12_vertices.load(std::memory_order_relaxed);
        const bool is_pass = pipeline && compute == g_taa12_compute.load(std::memory_order_relaxed) &&
                             (compute || call.indirect || !vertices || uint64_t(call.args[0]) * uint64_t(call.args[1]) == vertices) &&
                             uint64_t(na::observe::ListPipelineId(l)) == pipeline;
        const uint64_t frame = g_taa12_frame.load(std::memory_order_relaxed);
        if (pending.list && pending.list == uint64_t(na::observe::IdOf(l))) { // another list: the delivery belongs to its own
            t_taa12_pending = {};
            if (pending.recording == na::observe::ListRecording(l) && pending.frame == frame) {
                na_object_id rt = 0, ds = 0;
                if (is_pass && !call.indirect && na::observe::ListCurrentTargets(l, &rt, &ds) && uint64_t(rt) == pending.target) {
                    std::lock_guard<std::mutex> rl(g_taa12_route_m);
                    g_taa12_route.scene_frame = g_taa12_route.parts_frame = frame;
                    ++g_taa12_route.parts;
                    g_taa12_replaced_frame.store(frame, std::memory_order_relaxed);
                    return true;
                }
                g_taa12_hook_why.store("another operation came between DLAA and the game's temporal pass: the pass wrote its own result", std::memory_order_relaxed);
                g_taa12_hook_refused.fetch_add(1, std::memory_order_relaxed);
            }
        }
        TaaPassNow12& now = t_taa12_now;
        if (now.cover && now.list == uint64_t(na::observe::IdOf(l))) {
            // The render pass that holds the temporal pass goes on: DLAA's picture, put over it at the end, would wipe out
            // what the game draws now.
            now = {};
            taa12_refuse("the game draws on after its temporal pass in the same render pass");
        }
        if (!is_pass) return false;
        now = {};
        // With nothing left to do after the pass, none of the game's pictures stay referenced: a resolution change
        // fails while anything still holds the screen's.
        struct Release { ~Release() { if (!t_taa12_now.list) t_taa12_now = {}; } } release;
        na::taa::RouteOne r;
        Way way;
        bool under_at_pass;
        {
            std::lock_guard<std::mutex> rl(g_taa12_route_m);
            r = g_taa12_route.route;
            way = g_taa12_route.way;
            under_at_pass = g_taa12_route.under_at_pass;
        }
        uint64_t depth = 0, color = 0;
        bool requires_screen = false;
        na::observe::GetLiveSelection(&depth, &color, &requires_screen);
        if (requires_screen || !color || !depth || r.shader != pipeline) return false;
        const bool holds = way >= Way::Cover;
        auto op = std::make_shared<na::observe::NativeOperation>();
        const char* why = nullptr;
        if (!na::observe::ListNativeOperation(l, compute, *op, &why, true))
            return holds && taa12_refuse("the temporal pass's bindings could not be read at its operation");
        if (op->heap_indexing) return holds && taa12_refuse("the temporal pass reaches its pictures through the whole descriptor heap: which one it writes is not known");
        taa12_writes(*op, now.writes);
        const bool its = std::any_of(now.writes.begin(), now.writes.end(),
                                     [&](const TaaWrite12& w) { return r.Writes(w.id, w.w, w.h, w.format); });
        if (!its) return false; // the same pipeline in another pass
        // The picture it blends: the scene picture, or one the game made from it.
        TaaPlace12& place = now.place;
        for (const auto& d : op->descriptors) {
            if (!d.used || !d.resource || d.view.kind != NA_DESC_SRV) continue;
            const auto desc = d.resource->GetDesc();
            const auto& v = d.view.srv;
            if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
                (d.view.explicit_view && v.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D && v.Texture2D.MostDetailedMip)) continue;
            const uint64_t id = d.view.resource;
            const uint32_t format = d.view.explicit_view ? uint32_t(v.Format) : uint32_t(desc.Format);
            const bool is_scene = id == color && !r.Writes(color);
            if (is_scene) { now.scene = d.resource; now.scene_id = id; now.scene_format = format; }
            if ((is_scene && r.input_is_scene) || (r.Blends(id) && !now.input)) {
                now.input = d.resource;
                now.input_id = id;
                now.input_format = format;
                place.input_is_scene = is_scene;
            }
        }
        if (!now.input && now.scene) { now.input = now.scene; now.input_id = now.scene_id; now.input_format = now.scene_format; place.input_is_scene = true; }
        uint32_t part = 0;
        {
            std::lock_guard<std::mutex> rl(g_taa12_route_m);
            if (g_taa12_route.parts_frame != frame) { g_taa12_route.parts_frame = frame; g_taa12_route.parts = 0; }
            part = ++g_taa12_route.parts;
            // The game may fill the pass's reads in later (its writes are known): then it reads what it always does.
            if (!now.input && !r.input_is_scene) return false;
            g_taa12_route.scene_frame = frame;
        }
        if (now.input) place.input_is_scene = now.input_id == color && !r.Writes(color);
        if (place.input_is_scene) now.scene.Reset();
        else { place.input = now.input; place.input_id = now.input_id; }
        const bool last_part = part == r.parts;
        const auto remember = [&] {
            now.list = uint64_t(na::observe::IdOf(l));
            now.recording = na::observe::ListRecording(l);
        };
        if ((r.check || r.confirm) && last_part && now.input) {
            std::lock_guard<std::mutex> tl(g_taa12.m);
            if (now.input->GetDesc().SampleDesc.Count != 1)
                taa12_settle_pictures(r.picture_key, {na::taa::PictureAnswer::Kind::Different, 0, "it blends a multisampled picture"});
            else now.compare = g_taa12.check.Wants(r.picture_key, frame);
            if (now.compare) remember();
        }
        if (way == Way::Under) {
            // The ordinary hand-over never comes in this game: now is the last moment before the pass reads the scene.
            if (under_at_pass && place.input_is_scene && !na::observe::ListInRenderPass(l)) taa12_fire(l, nullptr, nullptr);
            return false;
        }
        if (!holds || !last_part) return false;
        const uint32_t kTarget = uint32_t(D3D12_RESOURCE_STATE_RENDER_TARGET), kUnordered = uint32_t(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        for (uint32_t k = 0; k < now.writes.size() && k < 32; ++k) {
            if (!(r.slots >> k & 1)) continue;
            const auto& w = now.writes[k];
            if (!w.id || !w.plain) return taa12_refuse("the temporal pass writes a part of a larger resource");
            if (place.outs && (w.w != place.w || w.h != place.h || w.resource->GetDesc().Format != place.out[0].resource->GetDesc().Format)) continue;
            if (place.outs >= na::taa::PictureCheck::kMaxSlots) break;
            auto& o = place.out[place.outs];
            const uint32_t want = w.descriptor == UINT32_MAX ? kTarget : kUnordered;
            // No transition of it in this recording: it can only be in the state the pass writes it in.
            const auto known = na::observe::ListStateSub(l, na_object_id(w.id), 0, &o.state);
            if (known == na::observe::StateLookup::Unavailable || (known == na::observe::StateLookup::Known && o.state != want))
                return taa12_refuse("the state of the temporal pass's picture is not known in its recording");
            if (!place.outs) { place.w = w.w; place.h = w.h; place.format = w.format; }
            o.state = want;
            o.id = w.id;
            o.descriptor = w.descriptor;
            o.resource = w.resource;
            ++place.outs;
        }
        if (!place.outs) return taa12_refuse("the picture the temporal pass writes is not bound where it was");
        if (na::observe::ListPredication(l, nullptr, nullptr, nullptr)) return taa12_refuse("the game has its own predication set at the temporal pass");
        if (!compute && op->viewports.size() == 1 && place.w != 0) {
            const auto& v = op->viewports[0];
            uint32_t scene_w = 0, scene_h = 0;
            if (now.input) { const auto d = now.input->GetDesc(); scene_w = uint32_t(d.Width); scene_h = d.Height; }
            const bool whole = v.TopLeftX < 1.f && v.TopLeftY < 1.f && v.Width + 1.f > float(place.w) && v.Height + 1.f > float(place.h);
            if (!whole && (scene_w != place.w || scene_h != place.h))
                return taa12_refuse("the temporal pass writes a part of a picture of another size than the one it blends");
        }
        now.op = std::move(op);
        // The game counts the pixels this pass draws, it writes more than one picture, its pictures are looked at on this
        // frame, or it is inside a render pass, where nothing of ours may run: it runs, and DLAA's picture goes over its own.
        na::observe::DrawInfo d;
        const bool counted = !compute && na::observe::ListDrawState(l, d) && d.pixel_count_active;
        if (way == Way::StandIn && now.writes.size() == 1 && !counted && !now.compare && !call.indirect && !na::observe::ListInRenderPass(l)) {
            if (!taa12_fire(l, &place, now.op)) return false;
            now = {}; // it is left out: there is nothing of its own to compare
            g_taa12_replaced_frame.store(frame, std::memory_order_relaxed);
            return true;
        }
        now.cover = place.cover = true;
        remember();
        return false;
    } catch (...) {
        t_taa12_now = {};
        return false;
    }
}
// After the pass was recorded, or after the render pass that holds it has ended.
void taa12_after_pass(ID3D12GraphicsCommandList* l) noexcept
{
    if (!t_taa12_now.list) return;
    try {
        if (t_taa12_now.list != uint64_t(na::observe::IdOf(l))) return;
        if (t_taa12_now.recording != na::observe::ListRecording(l)) { t_taa12_now = {}; return; }
        if (na::observe::ListInRenderPass(l)) return;
        TaaPassNow12 now = std::move(t_taa12_now);
        t_taa12_now = {};
        if (now.compare) taa12_compare(l, now); // before DLAA's picture goes over what it wrote
        if (now.cover && taa12_fire(l, &now.place, now.op)) g_taa12_covered_frame.store(g_taa12_frame.load(std::memory_order_relaxed), std::memory_order_relaxed);
    } catch (...) {
        t_taa12_now = {};
    }
}
// Native engine control owns sizing; J2 only supplies reconstruction at the
// observed source->native-destination pass. Reuse record(), its state restore,
// history commit, capture and per-recording lifetime machinery in both engines.
class NativeScaleHook final:public na::observe::ShaderOperationHook {
    struct DepthSnapshot {
        ComPtr<ID3D12Resource> texture;
        na::nr::native::RecordingLease writer, reader;
        std::shared_ptr<uint64_t> owned_reader_fence;
    };
    // p34296: SE5 closes three scene-rendering lists per frame (70, 74, 76 all draw the scene
    // colour with depth), each taking a slot, and the game keeps its lists for several frames:
    // kRing+2 slots ran out on ~78% of frames ("no depth snapshot"). Sized for 3 closes x 8 frames.
    DepthSnapshot snapshots_[24];

    void snapshot_depth(ID3D12GraphicsCommandList* list, ID3D12Resource* depth,
                        SceneInput& saved, uint32_t state,
                        std::vector<ComPtr<ID3D12Resource>>& owned)
    {
        if (!g_trace.learned_pso.load(std::memory_order_acquire) || list->GetType()!=D3D12_COMMAND_LIST_TYPE_DIRECT) return;
        const auto desc=depth->GetDesc();
        if (desc.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count!=1 ||
            !na::depth::PlaneZeroCopiesToR32F(desc.Format)) { g_nb.snap_format.fetch_add(1,std::memory_order_relaxed); return; }
        const uint32_t mip=saved.depth_sub%(std::max)(1u,uint32_t(desc.MipLevels));
        const auto w=uint32_t((std::max)(uint64_t{1},desc.Width>>mip));
        const auto h=(std::max)(1u,desc.Height>>mip);
        const uint64_t done=g.fence->GetCompletedValue();
        if (done==UINT64_MAX) return;
        // A retained SceneInput/Candidate reserves these pixels even after its
        // writer retires. Completion alone would allow a later Close to replace
        // the selected depth between the consumer's Before/After callbacks.
        auto* slot=std::find_if(std::begin(snapshots_),std::end(snapshots_),[done](const auto& s){
            return (!s.writer || s.writer.Retired()) && (!s.reader || s.reader.Retired()) &&
                (!s.owned_reader_fence || (s.owned_reader_fence.use_count()==1 && *s.owned_reader_fence<=done));
        });
        if (slot==std::end(snapshots_)) { g_nb.snap_no_slot.fetch_add(1,std::memory_order_relaxed); return; }
        if (!slot->texture || slot->texture->GetDesc().Width!=w || slot->texture->GetDesc().Height!=h) {
            slot->texture.Reset();
            if (!texture(w,h,DXGI_FORMAT_R32_FLOAT,false,D3D12_RESOURCE_STATE_COPY_DEST,slot->texture)) return;
        }
        g_nb.snap_taken.fetch_add(1,std::memory_order_relaxed);
        if (!slot->owned_reader_fence) slot->owned_reader_fence=std::make_shared<uint64_t>(0);
        // Same depth-plane copy J2 already performs. This version runs inside
        // the owner list, where the game's exact state is established.
        std::vector<D3D12_RESOURCE_BARRIER> barriers;
        addsub(barriers,depth,saved.depth_sub,state,D3D12_RESOURCE_STATE_COPY_SOURCE);
        flush(list,barriers);
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        src.Type=dst.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource=depth;src.SubresourceIndex=saved.depth_sub;
        dst.pResource=slot->texture.Get();
        list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
        addsub(barriers,depth,saved.depth_sub,D3D12_RESOURCE_STATE_COPY_SOURCE,state);
        flush(list,barriers);
        saved.native_depth_snapshot=slot->texture;
        saved.native_depth_reader_fence=slot->owned_reader_fence;
        owned.push_back(slot->texture);
        slot->writer=saved.native_origin;
        slot->reader={};
    }
    struct Candidate {
        uint64_t color=0,depth=0,dest=0,recording=0;uint32_t sub=0;
        ComPtr<ID3D12Resource> source,guide,target;
        // The producer qualified BEFORE the dispatch belongs to this operation.
        // Another recording can Close while the original dispatch is forwarded;
        // it must not replace this dependency in After().
        SceneInput producer;
        // Audit F10 (f905099 run: src fmt 10, full_target fmt 27): the pass that
        // reads the small HDR scene ALSO tone-maps into a full-size target of
        // another format. DLSS then runs BEFORE that draw into a private
        // full-size HDR texture, and the draw reads it instead of the scene.
        uint64_t other=0;ComPtr<ID3D12Resource> other_target;
        bool rebound=false;
        uint64_t input=0; // stretch finder: DLSS reads this render-size image (0 = the scene colour)
        bool native_dlaa=false;
        bool verify=false, verify_rt=false; NativeCrossing crossing; // provisional: mark the game's own image, no DLSS
        std::shared_ptr<na::observe::NativeOperation> lighting_reader;
        bool separate_reader=false;
        std::shared_ptr<LateInputBinding> late_input;
        bool late=false; // staged for submission-time resolution (stage_late); After() arms the boundary watch
    };
    // Private full-size HDR image for the F10 route (recreated on size/format change).
    struct Full { ComPtr<ID3D12Resource> tex; uint32_t w=0,h=0; DXGI_FORMAT f=DXGI_FORMAT_UNKNOWN; };
    Full full_;
    // Shader-visible ring for the rebound draw's resource tables; a range is
    // reused only once the recording that bound it has completed.
    struct Ring {
        ComPtr<ID3D12DescriptorHeap> heap; UINT size=0,next=0,inc=0;
        struct Use { na::nr::native::RecordingLease lease; UINT start=0,count=0; };
        std::deque<Use> uses;
    };
    Ring ring_;
    std::mutex ring_m_;
    bool alloc_ring(UINT n, UINT& start) {
        auto& r=ring_;
        if(!r.heap){
            D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1u<<16,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
            if(FAILED(g.device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&r.heap))))return false;
            r.size=hd.NumDescriptors;r.inc=g.device->GetDescriptorHandleIncrementSize(hd.Type);
        }
        // The team 697b223: a range is reusable only once its recording can never execute
        // again (Reset or released), not merely when its last submission completed.
        while(!r.uses.empty()&&r.uses.front().lease.Retired())r.uses.pop_front();
        if(n==0||n>r.size/2)return false;
        if(r.uses.empty()){start=r.next+n<=r.size?r.next:0;r.next=start+n;return true;}
        const UINT tail=r.uses.front().start;
        if(r.next>=tail){
            if(r.next+n<=r.size)start=r.next;else if(n<tail)start=0;else return false;
        }else if(r.next+n<tail)start=r.next;else return false;
        r.next=start+n;return true;
    }
    bool ensure_full(uint32_t w,uint32_t h,DXGI_FORMAT f){
        if(full_.tex&&full_.w==w&&full_.h==h&&full_.f==f)return true;
        full_={};
        D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};rd.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;rd.Width=w;rd.Height=h;rd.DepthOrArraySize=1;rd.MipLevels=1;
        rd.Format=f;rd.SampleDesc.Count=1;rd.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if(FAILED(g.device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&rd,D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,nullptr,IID_PPV_ARGS(&full_.tex))))return false;
        full_.w=w;full_.h=h;full_.f=f;return true;
    }
    // Copy the draw's resource tables into the ring with the scene colour's SRV
    // pointing at the DLSS image, and bind them (sampler heap/tables kept).
    // Prepared before DLSS is recorded (the team 697b223: no DLSS without a valid redirect).
    struct Prepared{bool ok=false,compute=false;D3D12_GPU_DESCRIPTOR_HANDLE gpu{};na::observe::ShaderState st;};
    bool prepare(ID3D12GraphicsCommandList* l,const na::observe::NativeOperation& op,uint64_t scene_color,ID3D12Resource* replacement,DXGI_FORMAT format,
                const std::shared_ptr<std::vector<ComPtr<ID3D12Resource>>>& owned,Prepared& out,const char** why){
        const bool compute=op.compute;
        auto& st=out.st;
        if(!na::observe::ListShaderState(l,compute,st)||!st.root){*why="The pass's binding state could not be read.";return false;}
        UINT total=0;for(const auto& t:op.tables)total+=t.count;
        std::lock_guard<std::mutex> lock(ring_m_);
        UINT start=0;if(!alloc_ring(total,start)){*why="No free descriptor range for the redirected pass.";return false;}
        auto lease=na::nr::native::RetainRecording(l,owned);if(!lease){*why="The recording could not be retained.";return false;}
        D3D12_CPU_DESCRIPTOR_HANDLE cpu=ring_.heap->GetCPUDescriptorHandleForHeapStart();cpu.ptr+=SIZE_T(start)*ring_.inc;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu=ring_.heap->GetGPUDescriptorHandleForHeapStart();gpu.ptr+=UINT64(start)*ring_.inc;
        bool replaced=false;UINT at=0;
        for(const auto& t:op.tables)for(uint32_t i=0;i<t.count;++i,++at){
            const auto& d=op.descriptors[t.first+i];
            D3D12_CPU_DESCRIPTOR_HANDLE h{cpu.ptr+SIZE_T(at)*ring_.inc};
            const auto& v=d.view;
            if(v.kind==NA_DESC_SRV&&v.resource==scene_color){
                D3D12_SHADER_RESOURCE_VIEW_DESC sd{};sd.Format=format;sd.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
                sd.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;sd.Texture2D.MipLevels=1;
                g.device->CreateShaderResourceView(replacement,&sd,h);replaced=true;
            }else if(v.kind==NA_DESC_CBV)g.device->CreateConstantBufferView(&v.cbv,h);
            else if(v.kind==NA_DESC_SRV&&(d.resource||v.explicit_view))g.device->CreateShaderResourceView(d.resource.Get(),v.explicit_view?&v.srv:nullptr,h);
            else if(v.kind==NA_DESC_UAV&&(d.resource||v.explicit_view))g.device->CreateUnorderedAccessView(d.resource.Get(),d.counter.Get(),v.explicit_view?&v.uav:nullptr,h);
            else{ // unused/empty slot: a null 2D SRV
                D3D12_SHADER_RESOURCE_VIEW_DESC sd{};sd.Format=DXGI_FORMAT_R8G8B8A8_UNORM;sd.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
                sd.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;sd.Texture2D.MipLevels=1;
                g.device->CreateShaderResourceView(nullptr,&sd,h);
            }
            if(d.resource)owned->push_back(d.resource);
        }
        if(!replaced){*why="The scene colour is not in the pass's descriptor tables.";return false;}
        ring_.uses.push_back({lease,start,total});
        out.ok=true;out.compute=compute;out.gpu=gpu;
        return true;
    }
    // After DLSS is recorded: bind the prepared tables. Cannot fail.
    void apply(ID3D12GraphicsCommandList* l,const na::observe::NativeOperation& op,const Prepared& p){
        const auto& st=p.st;const bool compute=p.compute;
        ID3D12DescriptorHeap* heaps[2]{ring_.heap.Get(),st.samplers};
        const na::observe::HostWorkScope own;
        l->SetDescriptorHeaps(st.samplers?2:1,heaps);
        // Changing the heap invalidates every table: rebind resource tables into
        // the ring, sampler tables to their own (unchanged) handles.
        const auto bind=[&](uint32_t param,UINT64 h){if(compute)l->SetComputeRootDescriptorTable(param,{h});else l->SetGraphicsRootDescriptorTable(param,{h});};
        for(uint32_t k=0;k<st.count;++k)if(st.tables[k].sampler)bind(st.tables[k].param,st.tables[k].handle);
        UINT at=0;for(const auto& t:op.tables){bind(t.param,p.gpu.ptr+UINT64(at)*ring_.inc);at+=t.count;}
    }
    // Late-bound learned dispatch: nothing is recorded into the game's list. The scene
    // producer (g.native_scene, published at its Close with a depth snapshot) and the
    // dispatch's table snapshot are staged; record_deferred_native resolves the table at
    // ExecuteCommandLists and records DLSS into our own list spliced right after this one.
    na::observe::ShaderScope stage_late(ID3D12GraphicsCommandList* l,na::observe::NativeOperation&& snapshot,
                                        const NativeCrossing& learned,uint64_t scene,uint64_t depth,bool aux_counted=false)
    {
        (void)scene; // the scene producer is matched at submission (record_deferred_native)
        if (snapshot.tables.empty()) { native_reject(g_nb.st_no_input,"The learned upscale step binds no descriptor table."); return {}; }
        std::lock_guard<std::mutex> lock(g.m);
        const auto refuse=[&](const char* why){ native_reject(g_nb.after_skipped,why); return na::observe::ShaderScope{}; };
        if (g.latched || Paused() || !g.device || !g.dlss_ready) return refuse("DLSS is not ready (paused, stopped or still starting).");
        if (g.inl.valid || g.submitted_frame==g.frame) return refuse("This frame already has its DLSS.");
        if (g.native_deferred.list) return refuse("Another upscale step of this frame is already staged.");
        // The scene producer is taken from g.native_scene at submission: when the scene is
        // drawn in this same list (SE5 p44372: list 78 draws the scene colour and runs pso
        // 556), it is published only at this list's Close, after this call.
        const auto writer=na::observe::IdOf(l);
        if (!writer) return refuse("The upscale step's recording is unknown.");
        DeferredNativeScale staged;
        staged.list=writer;staged.recording=na::observe::ListRecording(l);staged.frame=g.frame;staged.pso=learned.pso;
        staged.depth.Attach(na::observe::AcquireResource(depth));
        staged.op=std::make_shared<na::observe::NativeOperation>(std::move(snapshot));staged.late=true;staged.aux_counted=aux_counted;
        if (!staged.depth) return refuse("The scene depth has retired.");
        g.native_deferred=std::move(staged);
        g_nb.st_candidates.fetch_add(1,std::memory_order_relaxed);
        g_nb.st_late_staged.fetch_add(1,std::memory_order_relaxed);
        // After() arms the list-boundary watch once the dispatch itself is recorded.
        auto c=std::make_shared<Candidate>();c->late=true;c->recording=staged_recording(l);
        return {na::observe::ShaderAction::Forward,c};
    }
    static uint64_t staged_recording(ID3D12GraphicsCommandList* l){ return na::observe::ListRecording(l); }
    na::observe::ShaderScope stretch(ID3D12GraphicsCommandList* l, const na::observe::ShaderCall& call)
    {
        // A learned dispatch (groups recorded) or a learned draw (gx==0, f1d0594 run: SE5's
        // canvas base is a draw writing an output-size UAV).
        const bool dispatch=call.kind==na::observe::ShaderKind::Dispatch;
        if (call.indirect || l->GetType()!=D3D12_COMMAND_LIST_TYPE_DIRECT) return {};
        const uint64_t pso=g_trace.learned_pso.load(std::memory_order_acquire);
        if (!pso || na::observe::ListPipelineId(l)!=pso) return {};
        NativeCrossing learned;
        {
            std::lock_guard<std::mutex> lock(g_trace.m);
            learned=g_trace.learned;
        }
        NativeExtent extent;
        { std::lock_guard<std::mutex> lock(g_up_m); extent=g_native_extent; }
        uint64_t depth=0,scene=0;
        na::observe::GetLiveSelection(&depth,&scene);
        if (!depth || scene!=learned.scene || extent.rw!=learned.rw || extent.rh!=learned.rh ||
            extent.ow!=learned.ow || extent.oh!=learned.oh || dispatch!=(learned.gx!=0) ||
            (dispatch && (call.args[0]!=learned.gx || call.args[1]!=learned.gy || call.args[2]!=learned.gz))) {
            native_reject(g_nb.st_gated,"The learned upscale step ran with another scene, size or dispatch than learned.");
            return {};
        }
        g.q_attempt_frame.store(g.frame,std::memory_order_relaxed); // the learned step ran this frame
        na::observe::NativeOperation op;
        const char* why=nullptr;
        // Only read the bindings. Use the same reflection-bounded view as the
        // learner, including a statically used register in an unbounded table.
        if (!na::observe::ListNativeOperation(l,dispatch,op,&why,true) || !op.reflection_complete ||
            op.pipeline_id!=learned.pso) {
            native_reject(g_nb.snapshot,why?why:"The learned upscale step's bindings could not be read.");
            return {};
        }
        // A dispatch in a list other than the scene's (SE5: the upscale list follows the scene
        // list): its table descriptors are not trusted now. p11148 frame dumps show the game
        // fills pso 556's table after the Dispatch is recorded (stale ring content at record
        // time: 1x1 dummies, another frame's images), so an inline rebind here would copy
        // stale descriptors. The step is staged and resolved at submission; DLSS then goes
        // into the list boundary after this list (record_deferred_native).
        // p44372 (11e3365 run): every tabled op of the frame had its descriptors rewritten
        // between recording and submission (late=4516/4516), and the upscale list also draws
        // the scene, so the route must not depend on the list being separate. Once a trace
        // has seen late-bound tables in this process, every learned dispatch goes through
        // the submission-time route; otherwise the inline route stays (fresh tables), with
        // the late route as the fallback when the record-time table does not match.
        const bool late_eligible=dispatch;
        if (late_eligible && g_trace.late_total.load(std::memory_order_relaxed)) {
            // p27252: the game's list layout moves (pso 556 ends list 76 in some frames, sits
            // before the HUD blends inside list 78 in others), so a list boundary is not always
            // there. Inline DLSS after the dispatch needs its images at record time without the
            // table: the output is the learned one (constant), the input is the learned
            // render-size image written in THIS recording (render-target writes are recorded
            // correctly; the step alternates between two inputs, both drawn in its own list).
            std::vector<uint64_t> inputs;
            { std::lock_guard<std::mutex> lock(g_trace.m); inputs=g_trace.learned_inputs; }
            if (std::find(inputs.begin(),inputs.end(),learned.input)==inputs.end()) inputs.push_back(learned.input);
            // A learned descriptor coordinate is stable even when the image is
            // not the last RTV, or the game fills its table after recording.
            std::shared_ptr<LateInputBinding> binding;
            if(learned.input_param!=UINT_MAX &&
               (learned.in_view==DXGI_FORMAT_R8G8B8A8_UNORM || learned.in_view==DXGI_FORMAT_R16G16B16A16_FLOAT)){
                na::observe::ShaderState state;
                if(na::observe::ListShaderState(l,true,state) && state.resources){
                    for(const auto& table:op.tables) if(table.param==learned.input_param && learned.input_offset<table.count){
                        for(uint32_t i=0;i<state.count;++i)if(!state.tables[i].sampler && state.tables[i].param==table.param){
                            UINT increment=0;
                            {std::lock_guard<std::mutex> lock(g.m);if(g.device)increment=g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);}
                            if(increment){
                                binding=std::make_shared<LateInputBinding>();binding->heap=state.resources;
                                binding->srv.ptr=state.tables[i].handle+UINT64(learned.input_offset)*increment;
                            }
                        }
                    }
                }
            }
            uint64_t chosen=binding?learned.input:0; unsigned written=0;
            if(!binding){
                for (const auto id:inputs) if (na::observe::ListInsertionDecision(l,id).writes>0) { chosen=id; ++written; }
                if (written!=1) chosen=inputs.size()==1?inputs[0]:0;
            }
            // Two execution-resolved traces established that this consumer reads
            // the last drawn target. Sniper unbinds its RTV before dispatching;
            // retain the actual draw evidence rather than its current OM state.
            // Extent, format, state and producer checks below still apply.
            if(!binding && learned.input_is_last_draw){
                const auto drawn=na::observe::ListLastDrawTarget(l);
                if(drawn && na::observe::ListInsertionDecision(l,drawn).writes>0)chosen=drawn;
            }
            // With binding, chosen is only a size/format template; never sampled.
            // Inline only when its dependencies are established BEFORE the dispatch is appended
            // (the team audit items 1, 4, 5): the scene producer is this list or an already
            // submitted recording, and the input's state is known here or on the queue. Else
            // the list-boundary route, decided before the operation so After() arms the watch.
            bool inline_ok=false;
            SceneInput producer;
            if (chosen) {
                const bool local=na::observe::ListRendersTo(l,scene,depth);
                bool producer_ok=local;
                if (!producer_ok) {
                    std::lock_guard<std::mutex> lock(g.m);
                    if (const auto* p=pick_producer_locked(scene,depth,g.queue.Get(),nullptr,0,0)) {
                        producer=*p;producer_ok=true;
                    }
                }
                uint32_t st=0;
                const auto evidence=binding?na::observe::StateLookup::Known:na::observe::ListStateSub(l,chosen,0,&st);
                const bool state_ok=bool(binding) || evidence==na::observe::StateLookup::Known ||
                    (evidence==na::observe::StateLookup::Absent && g.queue && na::observe::KnownSubStateOnQueueNow(g.queue.Get(),chosen,0,&st));
                if (!producer_ok) g_nb.st_late_no_producer.fetch_add(1,std::memory_order_relaxed);
                if (!state_ok) g_nb.st_late_no_state.fetch_add(1,std::memory_order_relaxed);
                inline_ok=producer_ok&&state_ok;
            }
            if (inline_ok) {
                auto c=std::make_shared<Candidate>();
                c->color=scene;c->depth=depth;c->recording=op.recording;
                c->producer=std::move(producer);c->late_input=std::move(binding);
                c->source.Attach(na::observe::AcquireResource(chosen));
                c->guide.Attach(na::observe::AcquireResource(depth));
                c->target.Attach(na::observe::AcquireResource(learned.output));
                if (c->source && c->guide && c->target) {
                    const auto sd=c->source->GetDesc(), od=c->target->GetDesc();
                    if (sd.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D && od.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                        sd.Width==extent.rw && sd.Height==extent.rh && od.Width==extent.ow && od.Height==extent.oh &&
                        typed(sd.Format)==typed(od.Format)) {
                        if(learned.input_is_last_draw){
                            std::lock_guard<std::mutex> lock(g_trace.m);
                            if(g_trace.learned.same_step(learned))g_trace.note_input(chosen);
                        }
                        c->input=chosen;c->dest=learned.output;c->separate_reader=learned.separate_reader;
                        g_nb.st_candidates.fetch_add(1,std::memory_order_relaxed);
                        g_nb.st_late_inline.fetch_add(1,std::memory_order_relaxed);
                        return {na::observe::ShaderAction::Forward,c};
                    }
                }
            }
            return stage_late(l,std::move(op),learned,scene,depth);
        }

        const na::observe::OperationDescriptor* input=nullptr;
        const na::observe::OperationDescriptor* output=nullptr;
        // Same rule as trace_analyze (pick_scene_input): the unique render-size
        // input through one view, any other 2D input smaller (auxiliary).
        std::vector<TraceIo> srvs; std::vector<const na::observe::OperationDescriptor*> srv_of;
        for (const auto& d:op.descriptors) {
            if (!d.used || !d.resource) continue;
            const auto desc=d.resource->GetDesc();
            if (d.view.kind==NA_DESC_SRV && desc.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
                const auto& s=d.view.srv;
                srvs.push_back(trace_view(d.resource.Get(),d.view.resource,d.view.explicit_view?uint32_t(s.Format):uint32_t(desc.Format),
                    !d.view.explicit_view || (s.ViewDimension==D3D12_SRV_DIMENSION_TEXTURE2D && !s.Texture2D.MostDetailedMip &&
                        !s.Texture2D.PlaneSlice && s.Shader4ComponentMapping==D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING),'s'));
                srv_of.push_back(&d);
            } else if (d.view.kind==NA_DESC_UAV) {
                if (output) return {};
                output=&d;
            }
        }
        const auto pick=pick_scene_input(srvs,extent.rw,extent.rh,extent.ow,extent.oh);
        if (!pick.ok) {
            if (late_eligible) return stage_late(l,std::move(op),learned,scene,depth);
            native_reject(g_nb.st_ambiguous,pick.why); return {};
        }
        input=srv_of[pick.at];
        if (pick.aux) g_nb.st_aux.fetch_add(1,std::memory_order_relaxed); // observed at record time, whichever route delivers
        if (!input || !output || input->view.resource!=learned.input || output->view.resource!=learned.output) {
            if (late_eligible) return stage_late(l,std::move(op),learned,scene,depth,pick.aux!=0);
            native_reject(g_nb.st_no_input,"The learned upscale step reads or writes other images than learned.");
            return {};
        }
        const auto& srv=input->view.srv;
        const auto& uav=output->view.uav;
        const auto in_desc=input->resource->GetDesc(), out_desc=output->resource->GetDesc();
        const auto in=trace_view(input->resource.Get(),learned.input,
            input->view.explicit_view?uint32_t(srv.Format):uint32_t(in_desc.Format),
            !input->view.explicit_view || (srv.ViewDimension==D3D12_SRV_DIMENSION_TEXTURE2D &&
                !srv.Texture2D.MostDetailedMip && !srv.Texture2D.PlaneSlice &&
                srv.Shader4ComponentMapping==D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING));
        const auto out=trace_view(output->resource.Get(),learned.output,
            output->view.explicit_view?uint32_t(uav.Format):uint32_t(out_desc.Format),
            !output->view.explicit_view || (uav.ViewDimension==D3D12_UAV_DIMENSION_TEXTURE2D &&
                !uav.Texture2D.MipSlice && !uav.Texture2D.PlaneSlice));
        if (!in.whole || !out.whole || in.vfmt!=learned.in_view || out.vfmt!=learned.out_view ||
            in.w!=extent.rw || in.h!=extent.rh || out.w!=extent.ow || out.h!=extent.oh ||
            typed(in_desc.Format)!=typed(out_desc.Format)) {
            native_reject(g_nb.st_no_input,"The learned upscale step's views changed size or format.");
            return {};
        }
        // Inline needs an established producer (this list, or a submitted recording) before the
        // dispatch is appended; otherwise the list-boundary route, decided here before the
        // operation (the team audit items 1, 5).
        SceneInput producer;
        if (!na::observe::ListRendersTo(l,scene,depth)) {
            bool producer_ok=false;
            {
                std::lock_guard<std::mutex> lock(g.m);
                if (const auto* p=pick_producer_locked(scene,depth,g.queue.Get(),nullptr,0,0)) {
                    producer=*p;producer_ok=true;
                }
            }
            if (!producer_ok) { g_nb.st_late_no_producer.fetch_add(1,std::memory_order_relaxed); return stage_late(l,std::move(op),learned,scene,depth,pick.aux!=0); }
        }
        auto c=std::make_shared<Candidate>();
        c->producer=std::move(producer);
        c->color=scene;
        c->depth=depth;
        c->recording=op.recording;
        c->source=input->resource;
        c->guide.Attach(na::observe::AcquireResource(depth));
        c->input=in.id;
        c->separate_reader=learned.separate_reader;
        c->dest=out.id;
        c->target=output->resource;
        if (!c->guide) return {};
        g_nb.st_candidates.fetch_add(1,std::memory_order_relaxed);
        return {na::observe::ShaderAction::Forward,c};
    }
    // The copy points of the HUD-free picture (Frame Generation, Neural Rendering). They belong to the game's interface draws,
    // so they are the same whether or not the screen discovery is reading the frame.
    static void live_hud_draw(ID3D12GraphicsCommandList* l,const na::observe::ShaderCall& call) noexcept {
        if(const int64_t k=g_live_snapshot_k.load(std::memory_order_relaxed);k>=0 && call.kind!=na::observe::ShaderKind::Dispatch && live_fg_on()){
            na_object_id rt=0,ds=0; // hudfree/snapshot-before-interface: the first interface draw on the shown picture takes the HUD-free copy
            if(na::observe::ListCurrentTargets(l,&rt,&ds)&&rt)live_hud_count_draw(l,uint64_t(rt),k);
        }
        if(const uint64_t sheet=g_hud_sheet_id.load(std::memory_order_relaxed);sheet && call.kind!=na::observe::ShaderKind::Dispatch){
            // The sheet's first HUD draw in a recording takes the pre-HUD copy; with live Frame
            // Generation, the draw into a shown picture is the final draw, run once more per recording.
            na_object_id rt=0,ds=0;
            if(na::observe::ListCurrentTargets(l,&rt,&ds)&&rt){
                if(uint64_t(rt)==sheet)hud_sheet_grab(l,sheet);
                else if(live_fg_on()){
                    bool shown=false;
                    {std::lock_guard<std::mutex> hud_lock(g_live_hud.m);shown=g_live_hud.learned&&live_hud_is_shown(uint64_t(rt));}
                    if(shown)live_hud_redraw(l,call,sheet,uint64_t(rt));
                }
            }
        }
    }
public:
    na::observe::ShaderScope Before(ID3D12GraphicsCommandList* l,na::observe::ShaderCall& call) noexcept override {
        auto scope = before_native(l, call);
        // After everything above (an inline DLAA for this operation is recorded first): the game's temporal pass, left
        // out when DLAA's picture stands in for it.
        if (scope.action == na::observe::ShaderAction::Forward && !scope.state && taa12_before_pass(l, call))
            scope.action = na::observe::ShaderAction::Replaced;
        return scope;
    }
    na::observe::ShaderScope before_native(ID3D12GraphicsCommandList* l,na::observe::ShaderCall& call) noexcept {
        const bool reduced = g_native_reduced.load(std::memory_order_relaxed);
        const bool discover = g_native_discovery.load(std::memory_order_relaxed) && native_discovery_enabled();
        if(!reduced && !discover){
            if(g_capture_frame_record.load(std::memory_order_relaxed) && g_trace.armed.load(std::memory_order_relaxed)){try{trace_op(l,call);}catch(...){}}
            live_hud_draw(l,call);
            t_native_hint=nullptr;return {};}
        try{
            if (discover && !reduced) {
                auto scope = discovered(l, call); // DLAA first: the HUD-free picture must carry it
                live_hud_draw(l, call);
                return scope;
            }
            if(g_trace.armed.load(std::memory_order_relaxed))trace_op(l,call);
            else if(!g_trace.learned_pso.load(std::memory_order_relaxed))trace_present_writer(l,call);
            if (g_trace.learned_pso.load(std::memory_order_acquire)) return stretch(l,call);
            if (g_trace.provisional_pso.load(std::memory_order_acquire)) { auto v=verify_step(l,call); if (v.state) return v; }
            auto r=hinted(l,call);
            return r;
        }catch(...){return {};}
    }
    na::observe::ShaderScope discovered(ID3D12GraphicsCommandList* l,na::observe::ShaderCall& call){
        if (g_trace.armed.load(std::memory_order_relaxed)) trace_op(l, call);
        if (g_trace.active_lighting.load(std::memory_order_acquire)) {
            auto match = verify_step(l, call, true, true);
            auto c = std::static_pointer_cast<Candidate>(match.state);
            if (c) {
                c->native_dlaa = true;
                c->source.Attach(na::observe::AcquireResource(c->crossing.input));
                c->guide.Attach(na::observe::AcquireResource(c->depth));
                if (c->source && c->guide) reconstruct(l, c, nullptr, nullptr);
            }
            return {};
        }
        if (g_trace.provisional_pso.load(std::memory_order_acquire)) {
            auto match = verify_step(l, call);
            if (match.state) return match;
        }
        if (g_trace.learned_pso.load(std::memory_order_acquire)) {
            auto match = verify_step(l, call, true);
            auto c = std::static_pointer_cast<Candidate>(match.state);
            if (c) {
                c->native_dlaa = true;
                c->source.Attach(na::observe::AcquireResource(c->color));
                c->guide.Attach(na::observe::AcquireResource(c->depth));
                if (c->source && c->guide) reconstruct(l, c, nullptr, nullptr);
            }
            return {};
        }
        return {};
    }
    na::observe::ShaderScope hinted(ID3D12GraphicsCommandList* l,na::observe::ShaderCall& call){
        if(t_native_hint!=l||!t_native_budget)return {};
        try {
            if(na::observe::ListRecording(l)!=t_native_recording){t_native_hint=nullptr;return {};} // a reused list: stale hint
            --t_native_budget;g_nb.examined.fetch_add(1,std::memory_order_relaxed);
            const bool compute=call.kind==na::observe::ShaderKind::Dispatch;
            na::observe::NativeOperation op;const char* why=nullptr;
            if(!na::observe::ListNativeOperation(l,compute,op,&why)){native_reject(g_nb.snapshot,why?why:"The operation's bindings could not be read.");return {};}
            // This exact operation must read the scene colour (a later draw
            // that merely inherits the bind but samples something else is not
            // the upscale pass, and must not consume the hint either).
            bool reads=false;
            for(const auto& d:op.descriptors)reads|=d.used&&d.view.kind==NA_DESC_SRV&&d.view.resource==t_native_color;
            if(!reads){native_reject(g_nb.not_reading,"An operation after the scene bind does not read the scene colour.");return {};}
            NativeExtent extent;{std::lock_guard<std::mutex> lock(g_up_m);extent=g_native_extent;}
            auto c=std::make_shared<Candidate>();c->color=t_native_color;c->depth=t_native_depth;c->recording=op.recording;
            c->source.Attach(na::observe::AcquireResource(c->color));c->guide.Attach(na::observe::AcquireResource(c->depth));
            if(!c->source||!c->guide){native_reject(g_nb.snapshot,"The scene colour or depth has retired.");return {};}
            const auto source=c->source->GetDesc();
            {std::lock_guard<std::mutex> lock(g_nb.m);g_nb.src_w=uint32_t(source.Width);g_nb.src_h=source.Height;g_nb.src_fmt=uint32_t(source.Format);}
            if(source.Width!=extent.rw||source.Height!=extent.rh||source.DepthOrArraySize!=1||source.MipLevels!=1||source.SampleDesc.Count!=1){
                // Logged with the sizes: an engine that renders a sub-rectangle
                // of a full allocation shows up here (see the audit document).
                native_reject(g_nb.source_size,"The scene colour is not exactly the game's reported scene size.");return {};
            }
            uint32_t full_seen=0;
            const auto match=[&](const na::observe::OperationDescriptor& d){
                if(!d.resource||d.view.resource==c->color||!d.used)return;
                const auto target=d.resource->GetDesc();
                if(target.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D||target.Width!=extent.ow||target.Height!=extent.oh)return;
                ++full_seen;{std::lock_guard<std::mutex> lock(g_nb.m);g_nb.seen_w=uint32_t(target.Width);g_nb.seen_h=target.Height;g_nb.seen_fmt=uint32_t(target.Format);}
                if(target.SampleDesc.Count!=1||target.DepthOrArraySize!=1||target.MipLevels!=1)return;
                if(typed(target.Format)!=typed(source.Format)){
                    if(c->other&&c->other!=d.view.resource)c->other=~0ull;else{c->other=d.view.resource;c->other_target=d.resource;}
                    return;
                }
                if(c->dest&&c->dest!=d.view.resource){c->dest=~0ull;return;}
                c->dest=d.view.resource;c->target=d.resource;
            };
            if(compute){for(const auto& d:op.descriptors)if(d.view.kind==NA_DESC_UAV)match(d);}
            else {
                na::observe::DrawInfo draw;
                // Several render targets are allowed (an upscale pass that also
                // writes history/luminance): exactly one full-output target of
                // the scene's format must exist, and nothing may be blended.
                if(!na::observe::ListDrawState(l,draw)||!draw.pipeline_known||draw.depth_enable!=0||draw.rt_count<1||draw.blend_mask!=0){
                    native_reject(g_nb.draw_state,"The pass reading the scene uses depth, blending or unknown pipeline state.");return {};}
                if(op.viewports.empty()||op.viewports[0].TopLeftX!=0||op.viewports[0].TopLeftY!=0||
                   op.viewports[0].Width!=float(extent.ow)||op.viewports[0].Height!=float(extent.oh)){
                    native_reject(g_nb.viewport,"The pass reading the scene does not cover the full output.");return {};}
                for(const auto& sc:op.scissors)if(sc.left>0||sc.top>0||sc.right<LONG(extent.ow)||sc.bottom<LONG(extent.oh)){
                    native_reject(g_nb.viewport,"The pass reading the scene is clipped to part of the output.");return {};}
                for(const auto& d:op.colors)match(d);
            }
            if(c->dest==~0ull){native_reject(g_nb.ambiguous,"The pass writes several full-size targets of the scene format.");return {};}
            if(!c->dest&&!compute&&c->other&&c->other!=~0ull){
                // F10: DLSS first, into a private full-size HDR image; the game's
                // own tone-map/upscale draw then reads that image (normalized UVs).
                const char* redirect_why=nullptr;
                if(reconstruct(l,c,&op,&redirect_why)){
                    t_native_hint=nullptr;g_nb.candidates.fetch_add(1,std::memory_order_relaxed);g_nb.redirected.fetch_add(1,std::memory_order_relaxed);
                    c->rebound=true;return {na::observe::ShaderAction::Forward,c};
                }
                native_reject(g_nb.redirect_failed,redirect_why?redirect_why:"The tone-mapping upscale pass could not be redirected to the DLSS image.");return {};
            }
            if(!c->dest){native_reject(g_nb.no_destination,full_seen?"The full-size output of the pass has another format than the scene (for example after tone mapping).":
                "The pass reading the scene writes nothing at full output size.");return {};}
            t_native_hint=nullptr;g_nb.candidates.fetch_add(1,std::memory_order_relaxed);
            return {na::observe::ShaderAction::Forward,c};
        }catch(...){return {};}
    }
    // The provisional crossing's dispatch (exact pipeline, groups, input and output):
    // after it runs, the screen probe marks the game's own image (no DLSS).
    na::observe::ShaderScope verify_step(ID3D12GraphicsCommandList* l,const na::observe::ShaderCall& call,
                                        bool learned=false, bool rotating=false){
        const bool dispatch=call.kind==na::observe::ShaderKind::Dispatch;
        if (call.indirect || l->GetType()!=D3D12_COMMAND_LIST_TYPE_DIRECT) return {};
        const uint64_t pso = (rotating ? g_trace.active_lighting :
            learned ? g_trace.learned_pso : g_trace.provisional_pso).load(std::memory_order_acquire);
        if (!pso || na::observe::ListPipelineId(l)!=pso) return {};
        NativeCrossing p, peer;
        {
            std::lock_guard<std::mutex> lock(g_trace.m);
            p = rotating ? g_trace.lighting[0] : learned ? g_trace.learned : g_trace.provisional;
            if (rotating) peer = g_trace.lighting[1];
        }
        if (rotating && !p.lighting_pair(peer)) return {};
        if (p.native_depth) {
            uint64_t color = 0, depth = 0;
            if (learned) na::observe::GetLiveSelection(&depth, &color);
            else na::observe::GetScreenSelection(&depth, &color);
            if (p.scene != color || p.native_depth != depth || !na::observe::ListStateRestorable(l) ||
                na::observe::ListPredication(l, nullptr, nullptr, nullptr)) return {};
        }
        const auto refuse=[&](const char* why){native_reject(g_nb.st_gated,why);return na::observe::ShaderScope{};};
        if (p.pso!=pso || dispatch!=(p.gx!=0) || (dispatch && (call.args[0]!=p.gx || call.args[1]!=p.gy || call.args[2]!=p.gz))) return refuse("Screen check: the provisional step ran with other groups than traced.");
        na::observe::NativeOperation op;const char* why=nullptr;
        if (!na::observe::ListNativeOperation(l,dispatch,op,&why,true) || !op.reflection_complete) return refuse(why?why:"Screen check: the provisional step's bindings could not be read.");
        std::vector<TraceIo> srvs;const na::observe::OperationDescriptor* output=nullptr;
        for (const auto& d:op.descriptors) {
            if (!d.used || !d.resource) continue;
            const auto desc=d.resource->GetDesc();
            if (d.view.kind==NA_DESC_SRV && desc.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D)
                srvs.push_back(trace_view(d.resource.Get(),d.view.resource,d.view.explicit_view?uint32_t(d.view.srv.Format):uint32_t(desc.Format),true,'s'));
            else if (d.view.kind==NA_DESC_UAV) { if (output) return refuse("Screen check: the provisional step writes two images."); output=&d; }
        }
        const auto pick=pick_scene_input(srvs,p.rw,p.rh,p.ow,p.oh);
        if (!pick.ok) return refuse(pick.why);
        if (rotating && srvs[pick.at].id == peer.input) p = peer;
        // A draw may write the full-size image as its render target instead of a UAV.
        bool rt=false;
        if (!output && !dispatch && op.colors.size()==1 && op.colors[0].resource && op.colors[0].view.resource==p.output) { output=&op.colors[0]; rt=true; }
        if (srvs[pick.at].id!=p.input || !output || output->view.resource!=p.output) return refuse("Screen check: the provisional step reads or writes other images than traced.");
        auto c=std::make_shared<Candidate>();
        if (p.native_depth) {
            TraceOp actual;
            trace_fill_io(op, actual);
            const auto input = pick_scene_input(actual.in, p.rw, p.rh, p.ow, p.oh);
            if (!input.ok || actual.in[input.at].vfmt != p.in_view || op.heap_indexing ||
                actual.out.size() != 1 || !actual.out.front().whole ||
                actual.out.front().vfmt != p.out_view ||
                (rt && (op.depth.resource || op.viewports.size() != 1 || op.scissors.size() != 1))) return {};
            const auto expected = rt ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            uint32_t state = 0;
            if (na::observe::ListStateSub(l, p.output, 0, &state) != na::observe::StateLookup::Known ||
                !(state & expected)) return {};
            c->color = p.scene;
            c->depth = p.native_depth;
            c->recording = op.recording;
        }
        c->verify=!learned;c->verify_rt=rt;c->crossing=p;c->target=output->resource;c->dest=p.output;
        if (rotating) c->lighting_reader = std::make_shared<na::observe::NativeOperation>(std::move(op));
        return {na::observe::ShaderAction::Forward,c};
    }    void After(ID3D12GraphicsCommandList* l,const na::observe::ShaderCall&,na::observe::ShaderScope& scope) noexcept override {
        taa12_after_pass(l);
        auto c=std::static_pointer_cast<Candidate>(scope.state);if(!c)return;
        if(c->late){
            // The dispatch is recorded now: from here on any further work in this recording
            // removes the list boundary DLSS needs (checked again at submission).
            try{
                std::lock_guard<std::mutex> lock(g.m);
                auto& w=g.native_deferred;
                if(w.late&&w.list==na::observe::IdOf(l)&&w.recording==c->recording&&w.frame==g.frame&&!na::observe::ListWorkTailUnchanged(l,true)){
                    native_reject(g_nb.after_skipped,"The upscale step's recording cannot be watched for a list boundary.");
                    w={};
                }
            }catch(...){}
            return;
        }
        if(c->verify){
            if (c->crossing.native_depth && (!g_native_discovery.load(std::memory_order_relaxed) || !native_discovery_enabled())) return;
            try{
                uint64_t frame;
                { std::lock_guard<std::mutex> lock(g.m); frame = g.frame; }
                if(probe_verify_mark(l,c->target.Get(),c->crossing.out_view,frame,c->crossing,c->verify_rt)&&!na::observe::RestoreListState(l)){
                    std::lock_guard<std::mutex> lock(g.m);g.latched=true;reason("Stopped: the screen probe could not restore game state.");
                }
            }catch(...){}
            return;
        }
        if(c->rebound){ // the redirected draw ran: give the game its own heaps and tables back
            if(!na::observe::RestoreListState(l)){std::lock_guard<std::mutex> lock(g.m);g.latched=true;reason("Stopped: the redirected upscale pass could not restore game state.");}
            return;
        }
        g.q_dry_hit.store(false,std::memory_order_relaxed);
        const bool delivered=reconstruct(l,c,nullptr,nullptr);
        if(c->input) {
            if(delivered) g_nb.st_recorded.fetch_add(1,std::memory_order_relaxed);
            else if(g.q_dry_hit.load(std::memory_order_relaxed)) g_nb.q_warmup.fetch_add(1,std::memory_order_relaxed);
            else g_nb.st_failed.fetch_add(1,std::memory_order_relaxed);
        }
    }
    // Records DLSS for this frame at the native upscale pass. op==nullptr: into
    // the pass's own same-format destination, after it. op!=nullptr (F10): into
    // the private full-size image, before the pass, which is then rebound.
    bool reconstruct(ID3D12GraphicsCommandList* l,const std::shared_ptr<Candidate>& c,const na::observe::NativeOperation* op,const char** out_why) noexcept {
        try {
            std::lock_guard<std::mutex> lock(g.m);
            const auto skip=[&](const char* why){native_reject(g_nb.after_skipped,why);if(out_why)*out_why=why;};
            if(c->input&&!op)g_nb.q_entered.fetch_add(1,std::memory_order_relaxed);
            if(g.latched||Paused()||!g.device||!g.dlss_ready){skip("DLSS is not ready (paused, stopped or still starting).");return false;}
            if(g.inl.valid||g.submitted_frame==g.frame){if(out_why)*out_why="This frame already has its DLSS.";return false;}
            if(na::observe::ListRecording(l)!=c->recording||!na::observe::ListStateRestorable(l)){skip("The game's state at the upscale pass cannot be restored.");return false;}
            uint64_t depth=0,color=0;na::observe::GetLiveSelection(&depth,&color);
            if(color!=c->color||depth!=c->depth){skip("The scene selection changed during the frame.");return false;}
            const bool rotating = c->native_dlaa && c->crossing.light_peer;
            if (rotating && (!g.placement_trial.UsesCandidate() || g.placement_lighting != c->crossing.pso ||
                !g.placement_trial.Matches({color, depth, g.router.Current().history_generation,
                                            na::observe::LiveSelectionVersion(), g.placement_lighting})))
                return false;
            const uint64_t render_color = rotating ? c->crossing.input : color;
            ID3D12CommandList* one[]{l};SceneInput saved;
            const bool local=na::observe::ListRendersTo(l,render_color,depth);
            if(!local){
                // Inline work depends on the producer's GPU work, so the producer must already
                // be ordered before this list: submitted. A closed, unsubmitted one is not
                // accepted here (recorded commands cannot be cancelled by a later order check);
                // such a frame goes to the list-boundary route from stretch() instead.
                const auto* p=c->input ? &c->producer :
                    pick_producer_locked(render_color,depth,g.queue.Get(),nullptr,0,0,/*allow_unsubmitted=*/!c->native_dlaa);
                if (c->native_dlaa && p && (p->frame != g.frame || !p->native_origin.SubmissionOrder(g.queue.Get()))) p = nullptr;
                if(c->input) {
                    const auto order=p->native_origin.SubmissionOrder(g.queue.Get());
                    if(!p->native_origin || p->color!=color || p->depth!=depth || !p->native_origin.Ready(g.queue.Get()) ||
                       (order?order<=g.consumed_native_order:p->native_serial<=g.consumed_foreign_native_source))p=nullptr;
                }
                if(!p){skip(c->input?"No submitted scene producer matches this upscale step.":"No unused executable or submitted scene producer matches this upscale pass.");return false;}
                saved=*p;
            }
            // Stretch finder: DLSS reads the step's own render-size input (already
            // post-processed); camera, depth and producer stay the scene's.
            SceneInput staged;
            const uint64_t in_id=c->input?c->input:render_color;
            if(c->input){
                if(local){
                    staged.frame=g.frame;staged.depth=depth;
                    staged.native_viewport = na::observe::ListSceneViewportJitter(l, depth);
                    uint32_t cs=0;
                    if(!na::observe::ListSceneSubresource(l,color,depth,&cs,&staged.depth_sub)){skip("The scene's depth view in this recording cannot be placed.");return false;}
                    staged.has_camera=find_camera(one,0,depth,&staged.vp,&staged.reversed,&staged.interlopers);staged.judged=staged.has_camera;
                    staged.injected=g_injected;staged.jitter[0]=g_injected?g.jit.px[0]:0;staged.jitter[1]=g_injected?g.jit.px[1]:0;
                }else staged=saved; // an established (submitted) producer, see pick_producer_locked
                staged.color=c->input;staged.color_sub=0;staged.late_input=c->late_input;
                if (staged.native_depth_snapshot) staged.depth_sub=0;
                staged.require_current_states=true;
                if(!uav_store(typed(c->source->GetDesc().Format))){skip("The upscale step's input format cannot be written by DLSS.");return false;}
                // Every check before GPU work passed: this frame could deliver. Written only
                // once that has held for g_quality_warmup consecutive frames.
                g.q_ok_frame.store(g.frame,std::memory_order_relaxed);
                if(g.q_run<g_quality_warmup){g.q_dry_hit.store(true,std::memory_order_relaxed);if(out_why)*out_why="Quality is warming up: waiting for consecutive frames that can deliver.";return false;}
            }
            if(local&&(!g.inline_camera_submitted||(g.jit.valid&&g.jit.applied)))jitter_batch(one,1);
            g.inline_sample_locked=true;
            const uint32_t slot=g.slot;PendingHistory pending;ID3D12GraphicsCommandList* out=nullptr;bool touched=false;
            if (c->native_dlaa) pending.referee_boundary = c->crossing.pso;
            pending.screen_region = c->native_dlaa && c->crossing.screen_region();
            if (rotating) {
                pending.referee_handoff = true;
                pending.referee_logical_color = color;
                pending.referee_lighting_reader = c->lighting_reader;
            }
            auto owned=std::make_shared<std::vector<ComPtr<ID3D12Resource>>>();owned->reserve(16);
            *owned={c->source,c->guide,c->target};
            auto lease=na::nr::native::RetainRecording(l,owned);if(!lease)return false;
            if(c->late_input && !na::nr::native::RetainRecording(l,c->late_input))return false;
            if (staged.native_depth_snapshot) {
                owned->push_back(staged.native_depth_snapshot);
                for (auto& snapshot:snapshots_) if (snapshot.texture.Get()==staged.native_depth_snapshot.Get()) snapshot.reader=lease;
            }
            UpscaleTarget previous;
            UpscaleTarget target{c->dest,c->sub,0,0};
            target.require_delivery=true;
            if (c->native_dlaa) target = {}; // write native-size DLAA back before the game's real reader
            if(op){
                const auto sd=c->source->GetDesc();const auto od=c->other_target->GetDesc();
                const DXGI_FORMAT f=typed(sd.Format);
                if(!ensure_full(uint32_t(od.Width),od.Height,f)){skip("The private full-size DLSS image could not be created.");return false;}
                owned->push_back(full_.tex);
                target={0,0,0,0,full_.tex.Get(),uint32_t(D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE),true};
            }
            // The team 697b223: the redirect is prepared (and can fail) BEFORE DLSS is
            // recorded, so a failure leaves the game's pass and history untouched.
            Prepared prepared;
            if(op){
                const char* why=nullptr;
                if(!prepare(l,*op,in_id,full_.tex.Get(),full_.f,owned,prepared,&why)){
                    native_reject(g_nb.redirect_failed,why?why:"The upscale pass could not be prepared for the DLSS image.");
                    if(out_why)*out_why=why?why:"The upscale pass could not be prepared for the DLSS image.";
                    return false;
                }
            }
            {std::lock_guard<std::mutex> up(g_up_m);previous=g_up;g_up=target;}
            struct RestoreTarget{UpscaleTarget old;~RestoreTarget(){std::lock_guard<std::mutex> up(g_up_m);g_up=old;}} restore_target{previous};
            const bool ok=record(one,0,depth,in_id,&out,pending,l,&touched,c->input?&staged:local?nullptr:&saved);
            if(!local){pending.native_source=saved.native_origin;pending.native_source_serial=saved.native_serial;}
            pending.native_delivery=ok;
            // The same existing recording lease handles submit, Reset/discard,
            // pooled-list reuse and completion. Include resources allocated by
            // record() even when it only recorded a partial failed attempt.
            if(touched){
                // Appended, never replaced: the prepared tables' resources stay owned too.
                for(const auto& r:{c->source,c->guide,c->target,g.color_in,g.depth32,g.motion,g.output,g.sharp,g.provenance,g.jshift})if(r)owned->push_back(r);
                g_fold.pass.ForEachResource([&](const ComPtr<ID3D12Resource>& r){owned->push_back(r);});
                if(op)owned->push_back(full_.tex); // The team 697b223: the private image lives as long as the recording
                if(c->late_input && g.slots[slot].late_input_buffer.resource)owned->push_back(g.slots[slot].late_input_buffer.resource);
                g.slots[slot].native_scale_use=lease;
            }
            // Delivery probe (diagnostic sessions only): after the write-back into the
            // game's target, before its own later work; game state restored below.
            if(ok&&c->input&&!op&&c->target){
                uint32_t view=0;{std::lock_guard<std::mutex> t(g_trace.m);view=g_trace.learned.out_view;}
                if(probe_mark(l,c->target.Get(),view,g.frame))touched=true;
            }
            if(touched&&!na::observe::RestoreListState(l)){g.latched=true;reason("Stopped: native-scale pass could not restore game state.");return false;}
            if(!ok){na::capture::j2::Discard(pending.capture,true);++g.stats.inline_record_failed;
                if(c->input&&!op){g_nb.q_failed.fetch_add(1,std::memory_order_relaxed);std::lock_guard<std::mutex> nb(g_nb.m);native_refusal_locked(g.stats.reason);}
                g_nb.record_failed.fetch_add(1,std::memory_order_relaxed);
                {std::lock_guard<std::mutex> nb(g_nb.m);std::snprintf(g_nb.reason,sizeof g_nb.reason,"DLSS recording at the upscale pass failed: %s",g.stats.reason);}
                if(out_why)*out_why="DLSS recording at the upscale pass failed.";
                return false;}
            g.inl_redirected=false;
            if(op){
                // DLSS wrote the private image (left in ALL_SHADER_RESOURCE); the
                // game's own pass now reads it through the prepared tables.
                {std::lock_guard<std::mutex> ring_lock(ring_m_);apply(l,*op,prepared);}
                g.inl_redirected=true;
            }
            g_nb.recorded.fetch_add(1,std::memory_order_relaxed);

            {std::lock_guard<std::mutex> nb(g_nb.m);std::snprintf(g_nb.reason,sizeof g_nb.reason,"%s",c->input?"DLSS reconstructs at the game's own upscale step (its render-size input).":"DLSS reconstructs at the game's own upscale pass.");}
            g.slot=(slot+1)%kRing;g.inl.list=l;g.inl.rec=c->recording;g.inl.frame=g.frame;g.inl.slot=slot;
            g.inl.writes=na::observe::ListInsertionDecision(l,render_color).writes;g.inl.color=render_color;g.inl.history=pending;g.inl.boundary={};g.inl.valid=true;g.inl_frame=g.frame;
            g.inl.producer={};g.inl.producer_list=0;g.inl.producer_rec=0;
            if(!local){g.inl.producer=saved.native_origin;g.inl.producer_list=saved.native_list;g.inl.producer_rec=saved.native_recording;}
            g.inl.dest=c->dest;g.inl.dest_writes=c->dest?na::observe::ListInsertionDecision(l,c->dest).writes:0;
            ++g.stats.inline_recorded;g.inline_mode=true;
            return true;
        }catch(...){na::observe::RestoreListState(l);std::lock_guard<std::mutex> lock(g.m);g.latched=true;reason("Stopped: native-scale recording failed.");}
        return false;
    }
    void BeforeRenderPass(ID3D12GraphicsCommandList* l, RenderPassStart& p) noexcept override { handover_before_pass(l, p); }
    void AfterRenderPass(ID3D12GraphicsCommandList* l) noexcept override { taa12_after_pass(l); }
    void Closing(ID3D12GraphicsCommandList* l) noexcept override {
        // What was still to be done after the game's temporal pass cannot be done any more: none of its pictures stay held
        // (a resolution change fails while anything holds the screen's).
        if (t_taa12_now.list || t_taa12_pending.list) {
            const uint64_t id = uint64_t(na::observe::IdOf(l));
            if (t_taa12_now.list == id) t_taa12_now = {};
            if (t_taa12_pending.list == id) t_taa12_pending = {};
        }
        // DLAA at the game's temporal pass keeps the scene's recording too: the pass may be in a later list (taa12_fire).
        const bool taa_route = g_taa12_early.load(std::memory_order_relaxed);
        if ((!taa_route && !g_native_reduced.load(std::memory_order_relaxed) &&
             !(g_native_discovery.load(std::memory_order_relaxed) &&
               (g_trace.learned_pso.load(std::memory_order_relaxed) || g_trace.active_lighting.load(std::memory_order_relaxed)))) ||
            Paused()) return;
        try{
            uint64_t depth=0,color=0;na::observe::GetLiveSelection(&depth,&color);
            if(!color||!depth)return;
            uint64_t peer = 0;
            if (g_trace.active_lighting.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> trace_lock(g_trace.m);
                const auto& first = g_trace.lighting[0];
                if (first.scene == color && first.native_depth == depth && first.lighting_pair(g_trace.lighting[1]))
                    peer = first.input == color ? first.light_peer : first.input;
            }
            const bool selected_written = na::observe::ListRendersTo(l,color,depth);
            const bool peer_written = peer && na::observe::ListRendersTo(l,peer,depth);
            if (!selected_written && !peer_written) return;
            std::lock_guard<std::mutex> lock(g.m);ID3D12CommandList* one[]{l};
            if(g.latched||!g.device)return;
            // A merged recording already owns its reconstruction/history and
            // inputs. Publishing it again as an unused producer would permit
            // an unrelated later list to consume the same scene a second time.
            if(g.inl.valid&&g.inl.list==l&&g.inl.rec==na::observe::ListRecording(l))return;
            // No rendering or GPU readback at Close. Preserve the actual scene
            // camera/sample for a separate post-processing recording, using J1.
            if(!g.inline_camera_submitted||(g.jit.valid&&g.jit.applied))jitter_batch(one,1);
            // The game's shift is read from the scene's own list as it closes, so a pass recorded in a later list (before
            // any submission) has this frame's.
            if (taa_route && selected_written) {
                taa12_camera(one, 0, color);
                std::lock_guard<std::mutex> tl(g_taa12.m);
                g_taa12.ready_frame = g.frame;
            }
            if (peer_written) save_producer(l, peer, depth, false);
            if (selected_written) save_producer(l, color, depth, true);
        }catch(...){}
    }
    void save_producer(ID3D12GraphicsCommandList* l, uint64_t color, uint64_t depth, bool incumbent) {
            ID3D12CommandList* one[]{l};
            SceneInput saved;saved.frame=g.frame;saved.color=color;saved.depth=depth;
            saved.native_recording=na::observe::ListRecording(l);
            saved.native_list=na::observe::IdOf(l);
            saved.native_viewport = na::observe::ListSceneViewportJitter(l, depth);
            if(!saved.native_recording)return;
            if(!na::observe::ListSceneSubresource(l,color,depth,&saved.color_sub,&saved.depth_sub))return;
            const bool depth_known=na::observe::ListStateSub(l,depth,saved.depth_sub,&saved.depth_state)==na::observe::StateLookup::Known;
            saved.native_states=depth_known &&
                na::observe::ListStateSub(l,color,saved.color_sub,&saved.color_state)==na::observe::StateLookup::Known;
            saved.has_camera=find_camera(one,0,depth,&saved.vp,&saved.reversed,&saved.interlopers);
            saved.judged=saved.has_camera;
            saved.injected=g_injected;saved.jitter[0]=g_injected?g.jit.px[0]:0;saved.jitter[1]=g_injected?g.jit.px[1]:0;
            auto owner=std::make_shared<std::vector<ComPtr<ID3D12Resource>>>();
            ComPtr<ID3D12Resource> image,guide;image.Attach(na::observe::AcquireResource(color));guide.Attach(na::observe::AcquireResource(depth));
            if(!image||!guide)return;*owner={image,guide};
            saved.native_origin=na::nr::native::RetainRecording(l,owner);if(!saved.native_origin)return;
            g_nb.snap_closes.fetch_add(1,std::memory_order_relaxed);
            if (depth_known) snapshot_depth(l,guide.Get(),saved,saved.depth_state,*owner);
            else g_nb.snap_depth_unknown.fetch_add(1,std::memory_order_relaxed);
            saved.native_serial=++g.next_native_source;

            if (incumbent) g.native_scene=saved;
            g.native_producers.push_back(std::move(saved));
            while(g.native_producers.size()>8)g.native_producers.pop_front();
    }
};

// An upscale recorded ahead of the scene submission can be repaired only at
// an actual list boundary. The game's lists are never modified by this path.
int record_deferred_native(ID3D12CommandQueue* queue, ID3D12CommandList* const* lists, UINT count,
                           ID3D12GraphicsCommandList** ours, PendingHistory& pending)
{
    auto& waiting=g.native_deferred;
    if (!waiting.list) return -1;
    for (UINT i=0; i<count; ++i) {
        if (!lists[i] || na::observe::IdOf(lists[i])!=waiting.list ||
            na::observe::ListRecording(lists[i])!=waiting.recording) continue;
        auto work=std::exchange(waiting,{});
        const auto skip=[](const char* why) {
            native_reject(g_nb.after_skipped,why);
            return -1;
        };
        if (work.frame!=g.frame || g.inl.valid || g.submitted_frame==g.frame ||
            !g_native_reduced.load(std::memory_order_relaxed) || queue!=g.queue.Get() || !g.dlss_ready)
            return skip("Quality's deferred upscale no longer owns this frame or queue.");
        if (!na::observe::ListWorkTailUnchanged(lists[i])) {
            // A formerly separate upscale can move ahead of HUD work, with a
            // different post-process input. Refresh the existing observation
            // now; waiting 900 presents leaves the old input list unusable.
            g_trace.refresh_requested.store(true,std::memory_order_relaxed);
            return skip("Game work follows the upscale inside its recording; there is no list boundary for Quality.");
        }
        uint64_t depth=0,color=0;
        na::observe::GetLiveSelection(&depth,&color);
        // The producer is chosen now, by actual order: a retained scene recording for this
        // selection that is submitted, earlier in this batch, or this very list (scene drawn
        // before the upscale in one recording). Newest Close is not a qualification.
        {
            const auto* p=pick_producer_locked(color,depth,queue,lists,count,i);
            if (!p) return skip("The scene producer was not submitted before the upscale recording.");
            work.source=*p;
        }
        // At a real submission boundary record() can acquire the original
        // depth's exact state from the executed prefix. A private Close-time
        // copy is useful when present, but lack of one is not missing depth.
        // Never import a guessed state: record() still refuses unavailable
        // prefix/queue provenance and restores the state it actually acquired.
        const auto& source=work.source;
        NativeCrossing learned;
        std::vector<uint64_t> learned_inputs;
        {
            std::lock_guard<std::mutex> lock(g_trace.m);
            learned=g_trace.learned;
            learned_inputs=g_trace.learned_inputs;
        }
        // p27252/p34296: the step alternates between two render-size inputs; any input the
        // trace has seen it read is the learned step (301 "not the learned ones" refusals).
        const auto learned_input=[&](uint64_t id){ return id==learned.input || std::find(learned_inputs.begin(),learned_inputs.end(),id)!=learned_inputs.end(); };
        if (work.late) {
            // The dispatch's table, as the GPU will read it: re-read from the heap mirror now.
            if (!work.op) return skip("The late-bound upscale step has no table snapshot.");
            const uint32_t changed=na::observe::RefreshNativeOperation(*work.op);
            (changed?g_nb.st_late_changed:g_nb.st_late_same).fetch_add(1,std::memory_order_relaxed);
            NativeExtent extent;
            { std::lock_guard<std::mutex> lock(g_up_m); extent=g_native_extent; }
            const na::observe::OperationDescriptor* input=nullptr;
            const na::observe::OperationDescriptor* output=nullptr;
            std::vector<TraceIo> srvs; std::vector<const na::observe::OperationDescriptor*> srv_of;
            for (const auto& d:work.op->descriptors) {
                if (!d.used || !d.resource) continue;
                const auto desc=d.resource->GetDesc();
                if (d.view.kind==NA_DESC_SRV && desc.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
                    const auto& s=d.view.srv;
                    srvs.push_back(trace_view(d.resource.Get(),d.view.resource,d.view.explicit_view?uint32_t(s.Format):uint32_t(desc.Format),
                        !d.view.explicit_view || (s.ViewDimension==D3D12_SRV_DIMENSION_TEXTURE2D && !s.Texture2D.MostDetailedMip &&
                            !s.Texture2D.PlaneSlice && s.Shader4ComponentMapping==D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING),'s'));
                    srv_of.push_back(&d);
                } else if (d.view.kind==NA_DESC_UAV) {
                    if (output) return skip("The late-bound upscale step writes two images at submission.");
                    output=&d;
                }
            }
            const auto pick=pick_scene_input(srvs,extent.rw,extent.rh,extent.ow,extent.oh);
            if (!pick.ok) { g_nb.st_no_input.fetch_add(1,std::memory_order_relaxed); return skip(pick.why); }
            if (pick.aux && !work.aux_counted) g_nb.st_aux.fetch_add(1,std::memory_order_relaxed);
            input=srv_of[pick.at];
            if (!output || !output->resource) return skip("The late-bound upscale step writes no image at submission.");
            const auto& uav=output->view.uav;
            const auto out_desc=output->resource->GetDesc();
            const TraceIo in=srvs[pick.at];
            const TraceIo out=trace_view(output->resource.Get(),output->view.resource,
                output->view.explicit_view?uint32_t(uav.Format):uint32_t(out_desc.Format),
                !output->view.explicit_view || (uav.ViewDimension==D3D12_UAV_DIMENSION_TEXTURE2D &&
                    !uav.Texture2D.MipSlice && !uav.Texture2D.PlaneSlice));
            if (!in.whole || !out.whole || in.w!=extent.rw || in.h!=extent.rh || out.w!=extent.ow || out.h!=extent.oh)
                return skip("The late-bound upscale step's images at submission have other sizes than learned.");
            if (in.vfmt!=learned.in_view || out.vfmt!=learned.out_view || typed(DXGI_FORMAT(in.fmt))!=typed(DXGI_FORMAT(out.fmt)))
                return skip("The late-bound upscale step's images at submission have other formats than learned.");
            if (out.id!=learned.output)
                return skip("The late-bound upscale step's output at submission is not the learned one.");
            // This is the already identified shader/dispatch/output boundary.
            // Its unique, correctly sized SRV at submission is authoritative;
            // alternating post-process inputs need not appear in a periodic
            // trace first. Retain the variant for the existing inline path.
            if (!learned_input(in.id)) {
                learned_inputs.push_back(in.id);
                std::lock_guard<std::mutex> lock(g_trace.m);
                if (g_trace.learned.same_step(learned)) g_trace.note_input(in.id);
            }
            work.input=input->resource;work.output=output->resource;work.input_id=in.id;work.output_id=out.id;
            work.op.reset();
            g_nb.st_late_resolved.fetch_add(1,std::memory_order_relaxed);
        }
        // A prior trace's list partition is not an input dependency. The current
        // recording has already passed ListWorkTailUnchanged above, so a splice
        // here cannot cross its later HUD/reader work.
        if (learned.pso!=work.pso || !learned_input(work.input_id) ||
            learned.output!=work.output_id || learned.scene!=source.color)
            return skip("The screen handoff changed before the upscale recording was submitted.");
        // Stability gate (see State::q_run): this frame could deliver; write only when warmed up.
        g.q_ok_frame.store(g.frame,std::memory_order_relaxed);
        if (g.q_run<g_quality_warmup) { g_nb.q_warmup.fetch_add(1,std::memory_order_relaxed); return -1; }
        SceneInput staged=source;
        staged.color=work.input_id;
        staged.color_sub=0;
        if (source.native_depth_snapshot) staged.depth_sub=0;
        UpscaleTarget previous;
        {
            std::lock_guard<std::mutex> lock(g_up_m);
            previous=g_up;
            g_up={work.output_id,0,0,0};
            g_up.require_delivery=true;
        }
        struct RestoreTarget {
            UpscaleTarget previous;
            ~RestoreTarget(){std::lock_guard<std::mutex> lock(g_up_m);g_up=previous;}
        } restore{previous};
        if (!record(lists,i,source.depth,work.input_id,ours,pending,nullptr,nullptr,&staged,i+1)) {
            na::capture::j2::Discard(pending.capture,false);
            return skip(g.stats.reason);
        }
        auto& slot=g.slots[g.slot];
        slot.native_scale_resources={work.input,work.depth,work.output,source.native_depth_snapshot};
        // The caller signals this fence after submitting our owned list.
        if (source.native_depth_reader_fence) *source.native_depth_reader_fence=g.fence_next;
        pending.native_source=source.native_origin;
        pending.native_source_serial=source.native_serial;
        pending.native_delivery=true;
        g_nb.st_recorded.fetch_add(1,std::memory_order_relaxed);
        return static_cast<int>(i+1);
    }
    return -1;
}

// Inline and between-list are complementary opportunities in the SAME frame.
// Only an actual, learned post-entry consumer can trigger this fallback. No
// previous-frame batch ordinal and no guess about the final drawing PSO is used.
// Why a frame's separate-list hand-off did or did not place DLSS (logging only).
enum HandoffBit : uint32_t {
    kHoUntraced       = 1u << 0,  // a submitted list had no complete colour trace: the saved hand-off was dropped
    kHoSaved          = 1u << 1,  // a list ended with the finished scene still unread: hand-off saved
    kHoReaderInWriter = 1u << 2,  // an accepted reader followed the scene writes inside the same list (inline's case)
    kHoUnlearnedRead  = 1u << 3,  // an entry that is not accepted read the finished scene first
    kHoReaderNoScene  = 1u << 4,  // an accepted reader arrived with no saved hand-off for this frame
    kHoRecordFailed   = 1u << 5,  // an accepted reader had the hand-off, but recording DLSS failed
    kHoRecorded       = 1u << 6,  // DLSS recorded before the reader's list
    kHoReaderUnjudged = 1u << 7,  // a non-entry reader had the hand-off but its class is not accepted
    kHoStaleScene     = 1u << 8,  // a hand-off saved under another frame number was discarded
    kHoBlockedInline  = 1u << 9,  // not tried: an inline recording was still pending
    kHoBlockedOwned   = 1u << 10, // not tried: this frame number already had its DLSS
    kHoBlockedOther   = 1u << 11, // not tried: other queue, DLSS not ready, no selection, or route not automatic
    kHoTailUnlearned  = 1u << 12, // a list's last read after its final scene write is an entry that is not accepted
    kHoEarlyVsSubmit  = 1u << 13, // a submitted recording's reader was refused inline under an EARLIER frame number that already had DLSS
    kHoEarlyVsInline  = 1u << 14, // the same, refused because an inline recording was pending under that earlier frame number
};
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
// Name the entry that stood between the finished scene and an accepted reader (first one per frame).
void note_handoff_reader(const na::j2::InsertionEvent& e, UINT list, bool after_write)
{
    if (g.handoff_reader[0]) return;
    using V = na::j2::PostEntryProfile::Verdict;
    const auto verdict = g.entries.Judge(e);
    std::snprintf(g.handoff_reader, sizeof g.handoff_reader,
                  "%s pso=%llu root=%llu dst=%llu context=%u producer=%llu list=%u after_write=%u",
                  verdict == V::Unknown ? "new_or_unidentified" : verdict == V::Learning ? "learning"
                      : verdict == V::Middle ? "seen_mid_scene" : "accepted",
                  (unsigned long long)e.pipeline, (unsigned long long)e.root, (unsigned long long)e.destination,
                  unsigned(e.context), (unsigned long long)e.producer, unsigned(list), after_write ? 1u : 0u);
}

int record_between_consumer(ID3D12CommandList* const* lists, UINT count,
                            uint64_t color, uint64_t depth,
                            ID3D12GraphicsCommandList** ours, PendingHistory& pending,
                            bool trial, UINT after_last_write)
{
    auto& saved = g.waiting_scene;
    if (saved.frame != g.frame || saved.color != color || saved.depth != depth) {
        if (saved.color && saved.frame != g.frame) { g.frame_handoff |= kHoStaleScene; ft("T"); }
        saved = {};
    }
    // The first list of this submission that reads the finished image (any entry after the
    // final write, accepted or still learning). When a later accepted consumer confirms the
    // image was final, DLSS goes before THAT list: SE5's menu bursts (every 40 s) hand the
    // scene to a not-yet-learned entry one list earlier, and DLSS placed at the learned one
    // came after the picture had already been taken to the screen (watermark missing).
    int first_read = -1;
    for (UINT i = 0; i < count; ++i) {
        if (!lists[i]) continue;
        std::vector<na::j2::ColorEvent> events;
        ft(" L%llu:", (unsigned long long)na::observe::IdOf(lists[i]));
        if (!na::observe::ListColorEvents(lists[i], color, events)) {
            ft("X");
            if (saved.frame == g.frame) g.frame_handoff |= kHoUntraced;
            saved = {}; first_read = -1; continue;
        }
        bool writes = false, consumed = false;
        const na::j2::InsertionEvent* tail_unlearned = nullptr; // diagnostic: last unaccepted entry since the final write
        uint64_t producer = 0;
        bool traced_write = false;
        for (const auto& e : events) {
            if (e.write) { if (!traced_write) ft("W"); traced_write = true; writes = true; consumed = false; producer = e.producer; tail_unlearned = nullptr; continue; }
            traced_write = false;
            const bool entry = na::j2::IsEntry(e.op);
            if (entry) ft("%s", g.entries.Accepts(e.raw) ? "E" : "e");
            else if (!na::j2::IsConsumer(e.op)) ft("b");
            if (entry && !writes && !consumed && saved.frame == g.frame && first_read < 0) first_read = static_cast<int>(i);
            if (entry && !consumed && !g.entries.Accepts(e.raw)) {
                if (writes) { if (!tail_unlearned) tail_unlearned = &e.raw; }
                else if (saved.frame == g.frame) { g.frame_handoff |= kHoUnlearnedRead; note_handoff_reader(e.raw, i, false); }
            }
            // Inline needs a scene draw in its own recording. A learned entry
            // in a pure post list instead uses this submitted-scene handoff.
            // Unqualified entries are not evidence of the final handoff by themselves.
            if (entry ? trial || !g.entries.Accepts(e.raw) : !na::j2::IsConsumer(e.op)) continue;
            if (!writes && !consumed && saved.frame == g.frame) {
                const auto cls = na::j2::MakeClass(e.raw, g.scene_w, g.scene_h);
                const auto verdict = g.profile.Judge(cls, saved.producer);
                using V = na::j2::ConsumerProfile::Verdict;
                bool recorded = false;
                const bool earlier = first_read >= 0 && static_cast<UINT>(first_read) < i;
                const UINT at = earlier ? static_cast<UINT>(first_read) : i;
                const bool qualified = entry || verdict == V::Accepted || verdict == V::AcceptedWithProducer;
                // A trial takes only an actual, qualified read. Don't place before an
                // earlier unresolved entry, or after a reader in a previous submission.
                if (qualified && (!trial || (i >= after_last_write && !earlier && !saved.read_before && g.frame_seq_complete &&
                    na::j2::SeparateSceneReader(g.frame_seq)))) {
                    g.capture_entry=entry?e.raw:na::j2::InsertionEvent{};
                    pending.referee_handoff = trial;
                    recorded=record(lists, 0, depth, color, ours, pending, nullptr, nullptr, &saved, at);
                    if (!recorded) pending.referee_handoff = false;
                    g.capture_entry={};
                }
                g.frame_handoff |= recorded ? kHoRecorded : qualified ? kHoRecordFailed : kHoReaderUnjudged;
                if (!entry) ft("c%u", unsigned(verdict));
                ft("%s", recorded ? "R" : qualified ? "F" : "");
                if (!recorded && !entry && verdict != V::Accepted && verdict != V::AcceptedWithProducer) {
                    // The reader that had the finished scene and was turned down: its class verdict and the tallies behind it.
                    uint32_t t[4];
                    const bool stored = g.profile.Tallies(cls, saved.producer, t);
                    std::snprintf(g.handoff_reader, sizeof g.handoff_reader,
                                  "class_verdict=%s stored=%u class{post=%u temp=%u} pair{post=%u temp=%u} op=%u root=%llu size=%u/%u fmt=%u srvs=%u/%u producer=%llu list=%u",
                                  verdict == V::Unknown ? (stored ? "learning" : "not_in_table") : verdict == V::Rejected ? "rejected"
                                      : verdict == V::Ambiguous ? "ambiguous" : "qualified_only",
                                  stored ? 1u : 0u, t[0], t[1], t[2], t[3], unsigned(cls.op), (unsigned long long)cls.root,
                                  unsigned(cls.w_class), unsigned(cls.h_class), unsigned(cls.fmt), unsigned(cls.color_srvs),
                                  unsigned(cls.view_srvs), (unsigned long long)saved.producer, unsigned(i));
                }
                if (recorded) {
                    if (at < i) ++g.stats.between_earlier;
                    if (saved.read_before) ++g.stats.between_late;
                    g.class_fired = !entry;
                    g.fired_mode = entry ? 6 : 5;
                    if(entry){++g.stats.entry_matched;if(g.entries.AcceptedByContext(e.raw))++g.stats.entry_ctx_matched;}
                    g.fired_barrier_event = false;
                    g.fired_class = cls;
                    g.fired_producer = saved.producer;
                    g.fired_context = 0;
                    saved = {};
                    return static_cast<int>(at);
                }
            }
            else {
                if (!entry) ft("%s", writes ? "cw" : consumed ? "cc" : "cn");
                if (!consumed) g.frame_handoff |= writes ? kHoReaderInWriter : kHoReaderNoScene;
            }
            consumed = true;
            saved = {}; // never insert later after a consumer already carried the image onward
            first_read = -1;
        }
        if (writes && tail_unlearned) { g.frame_handoff |= kHoTailUnlearned; note_handoff_reader(*tail_unlearned, i, true); }
        if (writes) {
            saved = {};
            first_read = -1;
            // End-of-list metadata is useful only if its final image has not
            // already been consumed within that recording.
            if (!consumed && na::observe::ListRendersTo(lists[i], color, depth) &&
                na::observe::ListSceneSubresource(lists[i], color, depth, &saved.color_sub, &saved.depth_sub)) {
                // Keep the actual scene handoff even if this list has no readable
                // camera. record() already recovers the current J1 camera or a
                // bounded recent camera; rejecting here bypassed that path and
                // made a one-frame read gap flash the unprocessed picture.
                saved.has_camera=find_camera(lists,i,depth,&saved.vp,&saved.reversed,&saved.interlopers);
                saved.judged = saved.has_camera;
                saved.frame = g.frame; saved.color = color; saved.depth = depth; saved.producer = producer;
                saved.jitter[0] = g_injected ? g.jit.px[0] : 0;
                saved.jitter[1] = g_injected ? g.jit.px[1] : 0;
                saved.injected = g_injected;
                g.frame_handoff |= kHoSaved;
                ft("S");
                if (trial) continue; // the experiment waits for a qualified read in this frame
                // The list that ended the scene in delivered frames (same boundary writer and
                // occurrence) has just ended with the picture handed off and unread. Its reader may
                // sit in a later list without a traceable read of the colour: Sniper Elite 5's menu
                // merges its last two scene lists for 5 s every 40 s, and on every second such frame
                // no list after it shows a read, so waiting for a reader left the frame without DLSS
                // (run p5820: every missed trace ends "L74:WbeWbS L76: L78:", every delivered one
                // "...S L76:c1R" or "...S L78:c1R"). DLSS goes directly after this list, the same
                // point a traced reader in the next list gets.
                const auto ending = na::observe::ListInsertionDecision(lists[i], color);
                // Grounded in a delivery: an ending remembered from a delivered frame that no later
                // scene write contradicted ("H"), or the previous frame's ending when that frame was
                // itself delivered ("Hp"). The previous frame's ending alone is noted on every frame
                // with a scene, delivered or not, and is not enough.
                const bool remembered = na::j2::FindBoundary({}, g.delivered_shapes, g.delivered_shape_count, color, depth, ending) != nullptr;
                const bool previous = !remembered && g.learned_delivered &&
                                      na::j2::MatchesBoundary(g.insertion_learned, color, depth, ending);
                // The lists already in this submission are facts, not a prediction: when one of them
                // draws into the scene again before the picture is copied onward (LabelFrame's meaning
                // of "the scene continues"), this list is not the ending and the search goes on there.
                bool continues = false;
                if (remembered || previous) {
                    std::vector<na::j2::ColorEvent> later;
                    for (UINT j = i + 1; j < count && !continues; ++j) {
                        if (!lists[j]) continue;
                        later.clear();
                        if (!na::observe::ListColorEvents(lists[j], color, later)) { continues = true; break; } // unknown is not "ends here"
                        const int verdict = na::j2::SceneTailVerdict(later);
                        if (verdict > 0) continues = true;
                        if (verdict) break;
                    }
                    if (continues) ft("d");
                }
                if ((remembered || previous) && !continues) {
                    const bool placed = record(lists, 0, depth, color, ours, pending, nullptr, nullptr, &saved, i + 1);
                    ft("%s", placed ? (remembered ? "H" : "Hp") : "h");
                    if (placed) {
                        ++g.stats.between_predicted;
                        g.frame_handoff |= kHoRecorded;
                        g.class_fired = false;
                        g.fired_mode = 7;
                        g.fired_barrier_event = false;
                        g.fired_producer = saved.producer;
                        g.fired_context = 0;
                        g.submitted_boundary = {color, depth, ending}; // a scene write in a later submission withdraws this remembered ending
                        saved = {};
                        return static_cast<int>(i + 1);
                    }
                }
            }
        }
    }
    if (first_read >= 0 && saved.frame == g.frame) saved.read_before = true;
    return -1;
}

// ---- Render-small: PresentUpscale's own ring and the bilinear stretch ---------------------
// Its own allocators and fence (on the present queue), separate from J2's scene ring, so a
// present never waits on, or reuses, a scene slot. The stretch is the picture for frames
// without this frame's depth + motion: never a blank or render-size corner.
struct SmallRing {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc[kRing];
    UINT64 value[kRing] = {};
    ComPtr<ID3D12GraphicsCommandList> list;
    std::shared_ptr<na::gpu::Recording> owned;
    bool owned_recording = false;
    ComPtr<ID3D12Fence> fence;
    UINT64 next = 1;
    uint32_t slot = 0;
    std::shared_ptr<void> hud_owner[kRing];
    std::shared_ptr<na::j2::native_hud::Picture> hud_picture[kRing];
    struct HudAssociation{uint64_t source=0,generation=0;} hud_association[kRing];
    bool native_hud_result[kRing]{};
    hud_routes::Ticket hud_ticket[kRing];
    struct CanvasProbe {
        std::shared_ptr<na::j2::native_hud::Picture> picture;
        std::shared_ptr<void> owner;
        uint64_t source=0,generation=0;
    } canvas_probe[kRing];
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> heap; // kRing x (SRV, UAV)
    UINT inc = 0;
    bool tried = false, ok = false;
    ComPtr<ID3D12Resource> sharp; // sharpening target at output size (UNORDERED_ACCESS between uses)
    uint32_t sharp_w = 0, sharp_h = 0;
    DXGI_FORMAT sharp_f = DXGI_FORMAT_UNKNOWN;
    // HUD separation (render-small): which pixels are the game's HUD, kept out of DLSS and
    // upscaled by NIS instead. prev = last presented small frame (NON_PIXEL_SHADER_RESOURCE),
    // hud = per-pixel evidence 0..1 (R32F, UAV), mask = its 3x3 dilation (R16F, UAV between
    // uses), hudup = NIS-upscaled frame at output size (RGBA16F, UAV between uses).
    bool hud_tried = false, hud_ok = false;
    ComPtr<ID3D12RootSignature> hud_root;
    ComPtr<ID3D12PipelineState> hud_pso[9]; // classify, dilate, composite, clear, layer (native HUD), witness, wclear, unblend, uclear
    // Jitter witness: the last DLSS frame (render size), its declared jitter and J2 frame, and
    // a readback of the counts per ring slot (read when the slot comes round again).
    ComPtr<ID3D12Resource> wprev, wread[kRing];
    bool wread_valid[kRing] = {};
    na::jitter::Source wread_source[kRing]{};
    uint64_t wread_frame[kRing]{};
    na::jitter::ColourDomain final_jitter{na::jitter::kStageFinal};
    uint64_t applied_jitter_epoch = 0;
    uint32_t wprev_w = 0, wprev_h = 0;
    DXGI_FORMAT wprev_f = DXGI_FORMAT_UNKNOWN;
    bool wprev_valid = false;
    uint64_t wprev_frame = 0;
    float wjx = 0.f, wjy = 0.f, last_jx = 0.f, last_jy = 0.f; // raster sample; independent of final colour's calibrated declaration
    uint64_t w_frames = 0, w_tested = 0, w_unshifted = 0, w_shifted = 0; // the current window
    uint64_t w_opposite = 0;
    uint32_t w_unseen_windows = 0;
    ComPtr<ID3D12DescriptorHeap> hud_heap;  // kRing x 5 passes x (3 SRV, 4 UAV)
    ComPtr<ID3D12Resource> prev, hud, mask, hudup;
    ComPtr<ID3D12Resource> jshift; // jitter-shifted colour at render size (UNORDERED_ACCESS between uses)
    ComPtr<ID3D12Resource> hud_stats; // 4 uints: per frame parity, detailed pixels and still ones
    uint32_t hud_parity = 0;
    uint32_t hud_w = 0, hud_h = 0, up_w = 0, up_h = 0;
    DXGI_FORMAT prev_f = DXGI_FORMAT_UNKNOWN;
    bool prev_valid = false;
    bool hud_fresh = true; // a new picture size: start the evidence over at the next classify
    ComPtr<ID3D12Resource> hread[kRing]; // HUD fallback counts per ring slot (read when the slot comes round)
    bool hread_valid[kRing] = {};
    // hud_unblend: the scene with the UI's contribution removed (render size, UNORDERED_ACCESS
    // between uses) and the self-check counts per ring slot.
    ComPtr<ID3D12Resource> ublend, uread[kRing];
    bool uread_valid[kRing] = {};
    uint32_t ublend_w = 0, ublend_h = 0;
    DXGI_FORMAT ublend_f = DXGI_FORMAT_UNKNOWN;
    bool hud_protect_off = false;        // last completed mask covered too much: learn, do not apply
    // Frame Generation on top of render-small with no native HUD layers: DLSS is given the game's own picture without its
    // interface (the live HUD-free copy point, render size), and the interface is laid back over the full-size result
    // (fg/hud_paste RecordScaled), as on the DX11 route. The picture is kept alive until its ring slot's work completed.
    na::fg::HudPaste paste;
    bool paste_failed = false;
    na::fg::SmallHud split; // measures the split and asks the shared search about it
    ComPtr<ID3D12Resource> keep_hudfree[kRing];
} g_small;
na::j2::NisScaler g_hud_nis;
std::atomic<bool> g_hud_view{false}; // tint HUD pixels (menu: Show HUD mask)
std::atomic<bool> g_hud_mask_on{false}; // [present] hud_mask=1: the pixel-guessing HUD mask (off: it misread scenery in Anno)
constexpr char kHudHlsl[] = R"(
Texture2D<float4> t0 : register(t0);
Texture2D<float4> t1 : register(t1);
Texture2D<float4> t2 : register(t2);
RWTexture2D<float4> u0 : register(u0);
RWTexture2D<float> u1 : register(u1);
RWTexture2D<float> u2 : register(u2);
RWByteAddressBuffer stats : register(u3);
SamplerState s_lin : register(s0);
// flags: 1 = tint the HUD (composite), 2 = the camera is jittered this frame, 4 = forget old evidence. cur = parity.
cbuffer C : register(b0) { uint w; uint h; uint ow; uint oh; uint flags; uint cur; uint p1; uint p2; };
groupshared uint gs_detail, gs_still;
float luma(float3 c) { return dot(min(c, 1.0), float3(0.299, 0.587, 0.114)); }
int2 at(int2 p, int2 d) { return clamp(p + d, int2(0, 0), int2(int(w) - 1, int(h) - 1)); }
// HUD protection fallback (2026-11-04, the tester: two independent HUD methods; the team 20cddb8/3dd71ab:
// motion contradiction, not plain stillness; learned over seconds; protection, not separation).
// A HUD pixel is anchored to the screen; the world under it moves with our motion vectors. Only
// pixels where the camera vector says the world moves (>= 1.5 render px) and the picture has
// detail teach anything, so a still camera, the sky and flat areas learn nothing:
//   * screen-fixed (same as last frame at the same place) AND not where the motion says the world
//     came from: HUD evidence, +1/48 per frame (about a second of real movement at 50 fps);
//   * follows the motion and not screen-fixed: world evidence, -1/12 per frame; a large change at
//     the same place (any motion): -0.5;
//   * anything else (a changing counter, a mover, a disocclusion): no change.
// The evidence persists across camera cuts (a HUD survives them); only a new picture size clears it.
// t0 this frame, t1 the previous frame, t2 motion (current -> previous, render pixels); u1 evidence;
// stats: byte 52 + 8*cur = detailed moving pixels tested this frame.
float maxdiff(float3 a, float3 b) { const float3 d = abs(min(a, 1.0) - min(b, 1.0)); return max(d.r, max(d.g, d.b)); }
[numthreads(8, 8, 1)]
void classify(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    if (gi == 0) { gs_detail = 0; gs_still = 0; }
    GroupMemoryBarrierWithGroupSync();
    if (id.x < w && id.y < h) {
        const int2 p = int2(id.xy);
        float lo = 2.0, hi = -1.0;
        [unroll] for (int y = -1; y <= 1; ++y)
            [unroll] for (int x = -1; x <= 1; ++x) { const float l = luma(t0[at(p, int2(x, y))].rgb); lo = min(lo, l); hi = max(hi, l); }
        const float2 m = t2[p].xy;
        float e = (flags & 4u) != 0u ? 0.0 : u1[p];
        const float3 c = t0[p].rgb;
        const float still = maxdiff(c, t1[p].rgb);
        // A large change at a fixed place, moving camera or not: not a still overlay now (the team HUD-R2:
        // a HUD element that disappears over a flat background must not stay HUD).
        if (still > 0.15) e -= 0.5;
        else if (all(abs(m) < 512.0) && dot(m, m) >= 2.25) {
            const float2 uv = (float2(p) + 0.5 + m) / float2(w, h);
            const bool inside = all(uv > 0.0) && all(uv < 1.0);
            const float follow = inside ? maxdiff(c, t1.SampleLevel(s_lin, uv, 0).rgb) : 1.0;
            if (hi - lo > 0.06) {
                uint dummy;
                InterlockedAdd(gs_detail, 1u, dummy);
                if (still < 0.02 && inside && follow > max(0.06, 3.0 * still)) e += 1.0 / 48.0;
                else if (inside && follow < 0.03 && still > 0.06) e -= 1.0 / 12.0;
            }
        }
        u1[p] = saturate(e);
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0) stats.InterlockedAdd(52u + cur * 8u, gs_detail);
}
// Zeroes this frame's counts before classify.
[numthreads(1, 1, 1)]
void clear(uint3 id : SV_DispatchThreadID) { stats.Store2(cur * 8u, uint2(0, 0)); stats.Store2(48u + cur * 8u, uint2(0, 0)); }
// Jitter witness (render size): t0 this frame, t1 the previous DLSS frame, t2 motion. On still,
// detailed pixels, does this frame match the previous one unshifted, or shifted by the declared
// jitter difference (asfloat(p1), asfloat(p2) render pixels; both signs tried)? Counts at byte 32:
// tested, unshifted wins, shifted wins.
float diff3(float3 a, float3 b) { const float3 d = abs(min(a, 1.0) - min(b, 1.0)); return d.r + d.g + d.b; }
[numthreads(8, 8, 1)]
void witness(uint3 id : SV_DispatchThreadID) {
    if (id.x + 2 >= w || id.y + 2 >= h || id.x < 2 || id.y < 2) return;
    const int2 p = int2(id.xy);
    const float2 m = t2[p].xy;
    float lo = 2.0, hi = -1.0;
    [unroll] for (int y = -1; y <= 1; ++y)
        [unroll] for (int x = -1; x <= 1; ++x) { const float l = luma(t0[p + int2(x, y)].rgb); lo = min(lo, l); hi = max(hi, l); }
    if (hi - lo < 0.1) return;   // flat: says nothing about sub-pixel shifts
    const float2 dj = float2(asfloat(p1), asfloat(p2));
    const float2 uv = (float2(p) + 0.5) / float2(w, h), du = dj / float2(w, h);
    const float3 c = t0[p].rgb;
    uint dummy;
    stats.InterlockedAdd(32u, 1u, dummy);
    if (dot(m, m) > 1.0) return; // ambiguous world counts; it must not leave only HUD votes
    const float e0 = diff3(c, t1[p].rgb);
    // dj = current raster sample - previous. Separate the two signs: a
    // shifted match alone must not qualify an arbitrary jitter convention.
    const float ej = diff3(c, t1.SampleLevel(s_lin, uv - du, 0).rgb);
    const float eo = diff3(c, t1.SampleLevel(s_lin, uv + du, 0).rgb);
    if (min(e0, min(ej, eo)) > 0.06) return; // moving/unexplained colour is not calibration evidence
    if (e0 * 2.0 < min(ej, eo)) stats.InterlockedAdd(36u, 1u, dummy);
    else if (ej * 2.0 < min(e0, eo)) stats.InterlockedAdd(40u, 1u, dummy);
    else if (eo * 2.0 < min(e0, ej)) stats.InterlockedAdd(44u, 1u, dummy);
}
[numthreads(1, 1, 1)]
void wclear(uint3 id : SV_DispatchThreadID) { stats.Store4(32u, uint4(0, 0, 0, 0)); }
// u1 evidence -> u2 mask (3x3 max, so text edges blended with the scene count too), with
// hysteresis on last frame's mask (on above 0.65, off below 0.3), so a pixel near the threshold
// never flickers. Inside the mask the motion DLSS reads is zero (u0) unless flags 8 (protection
// off this frame: the mask is learned but not applied). stats: byte 48 + 8*cur = mask pixels.
[numthreads(8, 8, 1)]
void dilate(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    if (gi == 0) gs_still = 0;
    GroupMemoryBarrierWithGroupSync();
    if (id.x < w && id.y < h) {
        const int2 p = int2(id.xy);
        float m = 0.0;
        [unroll] for (int y = -1; y <= 1; ++y)
            [unroll] for (int x = -1; x <= 1; ++x) m = max(m, u1[at(p, int2(x, y))]);
        const float was = (flags & 4u) != 0u ? 0.0 : u2[p];
        const bool on = was > 0.5 ? m > 0.3 : m > 0.65;
        u2[p] = on ? 1.0 : 0.0;
        if (on && (flags & 8u) == 0u) u0[p] = float4(0, 0, 0, 0);
        if (on) { uint dummy; InterlockedAdd(gs_still, 1u, dummy); }
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0) stats.InterlockedAdd(48u + cur * 8u, gs_still);
}
// Output size: t0 the DLSS (+sharpening) picture, t1 the NIS-upscaled frame, t2 the mask; u0 result.
[numthreads(8, 8, 1)]
void composite(uint3 id : SV_DispatchThreadID) {
    if (id.x >= ow || id.y >= oh) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(ow, oh);
    const float m = smoothstep(0.35, 0.65, t2.SampleLevel(s_lin, uv, 0).r);
    const float4 s = t0[id.xy];
    float3 o = lerp(s.rgb, t1[id.xy].rgb, m);
    if (flags & 1u) o = lerp(o, float3(1, 0, 1), 0.5 * m);
    u0[id.xy] = float4(o, s.a);
}
// Native HUD (native_hud.hpp): t0 the DLSS (+sharpening) picture, t1 the HUD drawn over black, t2 the
// HUD drawn over grey (asfloat(p1), as read through t1/t2), all output size; u0 result.
// Per channel the game's blending is out = a + dst * b: a = t1, b = (t2 - t1) / grey.
// flags: 1 = tint where there is HUD, 4 = the HUD was drawn through an sRGB view (blend in
// linear; the picture is stored encoded).
float3 srgb_to_linear(float3 c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
float3 linear_to_srgb(float3 c) { c = saturate(c); return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055; }
[numthreads(8, 8, 1)]
void layer(uint3 id : SV_DispatchThreadID) {
    if (id.x >= ow || id.y >= oh) return;
    const float4 s = t0[id.xy];
    const float3 d = (flags & 4u) ? srgb_to_linear(s.rgb) : s.rgb;
    const float3 a = t1[id.xy].rgb;
    const float3 b = saturate((t2[id.xy].rgb - a) / asfloat(p1));
    float3 o = a + d * b;
    if (flags & 1u) {
        const float hud = saturate(max(1.0 - min(b.r, min(b.g, b.b)), max(a.r, max(a.g, a.b)) * 8.0));
        o = lerp(o, float3(1, 0, 1), 0.5 * hud);
    }
    if (flags & 4u) o = linear_to_srgb(o);
    u0[id.xy] = float4(o, s.a);
}
// HUD by un-blending (hud_unblend.hpp): t0 the game's final picture, t1 the UI replayed over
// black and t2 over grey, all at the game's own size; u0 the scene with the UI removed:
// P = L0 + m * S, m = (L1 - L0) / grey, so S = (P - L0) / m where the UI left anything of the
// destination (m > 0.04); a fully covered pixel keeps P (the native layer covers it anyway).
// flags 4 = the UI was drawn through an sRGB view (blend in linear; the picture is encoded).
// Self-check (stats bytes 64..): UI pixels, fully covered pixels, and of those how many equal
// L0 as stored / sRGB-decoded / sRGB-encoded within 2.5/255 (which transform the game's final
// pass applied, if any). Group-summed, one atomic per counter per group.
groupshared uint gs_ub[5];
float maxdiff3(float3 a, float3 b) { const float3 d = abs(a - b); return max(d.r, max(d.g, d.b)); }
[numthreads(8, 8, 1)]
void unblend(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    if (gi < 5) gs_ub[gi] = 0;
    GroupMemoryBarrierWithGroupSync();
    if (id.x < w && id.y < h) {
        const float4 s = t0[id.xy];
        const bool lin = (flags & 4u) != 0;
        const float3 p = lin ? srgb_to_linear(s.rgb) : s.rgb;
        const float3 a = t1[id.xy].rgb;
        const float3 m = saturate((t2[id.xy].rgb - a) / asfloat(p1));
        const float3 rec = saturate((p - a) / max(m, 0.04));
        const float3 o = (m > 0.04) ? rec : p;
        u0[id.xy] = float4(lin ? linear_to_srgb(o) : o, s.a);
        const float mmax = max(m.r, max(m.g, m.b));
        uint dummy;
        if (mmax < 0.996) InterlockedAdd(gs_ub[0], 1u, dummy);
        if (mmax < 0.008) {
            InterlockedAdd(gs_ub[1], 1u, dummy);
            const float tol = 2.5 / 255.0;
            if (maxdiff3(p, a) <= tol) InterlockedAdd(gs_ub[2], 1u, dummy);
            if (maxdiff3(srgb_to_linear(p), a) <= tol) InterlockedAdd(gs_ub[3], 1u, dummy);
            if (maxdiff3(linear_to_srgb(p), a) <= tol) InterlockedAdd(gs_ub[4], 1u, dummy);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi < 5 && gs_ub[gi]) { uint dummy; stats.InterlockedAdd(64u + gi * 4u, gs_ub[gi], dummy); }
}
[numthreads(1, 1, 1)]
void uclear(uint3 id : SV_DispatchThreadID) { stats.Store4(64u, uint4(0, 0, 0, 0)); stats.Store(80u, 0u); }
)";
bool hud_init()
{
    if (g_small.hud_tried) return g_small.hud_ok;
    g_small.hud_tried = true;
    ID3D12Device* dev = g_small.device.Get();
    D3D12_DESCRIPTOR_RANGE r[2]{};
    r[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    r[0].NumDescriptors = 3;
    r[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    r[1].NumDescriptors = 4;
    r[1].OffsetInDescriptorsFromTableStart = 3;
    D3D12_ROOT_PARAMETER p[2]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[0].DescriptorTable.NumDescriptorRanges = 2;
    p[0].DescriptorTable.pDescriptorRanges = r;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants.Num32BitValues = 8;
    D3D12_STATIC_SAMPLER_DESC ss{};
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.MaxLOD = D3D12_FLOAT32_MAX;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rd{2, p, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> sig, err;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
        FAILED(dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_small.hud_root))))
        return false;
    const char* entries[9] = {"classify", "dilate", "composite", "clear", "layer", "witness", "wclear", "unblend", "uclear"};
    for (int i = 0; i < 9; ++i) {
        ComPtr<ID3DBlob> code, cerr;
        if (FAILED(::na::shader_cache::Compile(kHudHlsl, sizeof(kHudHlsl) - 1, "j2_small_hud.hlsl", nullptr, nullptr, entries[i], "cs_5_0",
                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &cerr)))
            return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = g_small.hud_root.Get();
        pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        if (FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_small.hud_pso[i])))) return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kRing * 63, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_small.hud_heap)))) return false;
    D3D12_HEAP_PROPERTIES bhp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 256;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(dev->CreateCommittedResource(&bhp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                            IID_PPV_ARGS(&g_small.hud_stats))))
        return false;
    g_small.hud_ok = true;
    return true;
}
// Render-size and output-size targets for the HUD passes; false = no HUD pass this frame.
bool hud_targets(ID3D12Resource* frame, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh)
{
    ID3D12Device* dev = g_small.device.Get();
    D3D12_RESOURCE_DESC fd = frame->GetDesc();
    if (!g_small.prev || g_small.hud_w != rw || g_small.hud_h != rh || g_small.prev_f != fd.Format) {
        g_small.prev.Reset(); g_small.hud.Reset(); g_small.mask.Reset();
        g_small.prev_valid = false; g_small.hud_fresh = true;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC pd = fd;
        pd.Flags = D3D12_RESOURCE_FLAG_NONE;
        pd.MipLevels = 1;
        pd.DepthOrArraySize = 1;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &pd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                                                IID_PPV_ARGS(&g_small.prev))) ||
            !texture(rw, rh, DXGI_FORMAT_R32_FLOAT, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, g_small.hud) ||
            !texture(rw, rh, DXGI_FORMAT_R16_FLOAT, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, g_small.mask)) {
            g_small.prev.Reset(); g_small.hud.Reset(); g_small.mask.Reset();
            return false;
        }
        g_small.hud_w = rw; g_small.hud_h = rh; g_small.prev_f = fd.Format;
    }
    if (!g_small.hread[0]) {
        D3D12_HEAP_PROPERTIES rp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = 256; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        for (uint32_t i = 0; i < kRing; ++i)
            if (FAILED(dev->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_small.hread[i])))) {
                for (auto& r : g_small.hread) r.Reset();
                return false;
            }
    }
    if (!g_small.hudup || g_small.up_w != ow || g_small.up_h != oh) {
        if (!texture(ow, oh, DXGI_FORMAT_R16G16B16A16_FLOAT, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, g_small.hudup)) return false;
        g_small.up_w = ow; g_small.up_h = oh;
    }
    return true;
}
// One HUD pass: SRVs t0..t2 and UAVs u0..u2 (nullptr = a null view), 8 constants.
void hud_pass(ID3D12GraphicsCommandList* l, int pass, uint32_t slot, ID3D12Resource* const srv[3], const DXGI_FORMAT sf[3],
              ID3D12Resource* const uav[3], const DXGI_FORMAT uf[3], const uint32_t k[8], uint32_t gx, uint32_t gy)
{
    const na::diag::crumbs::Scope crumb(l, "NeuralAlias HUD pass");
    ID3D12Device* dev = g_small.device.Get();
    const UINT base = (slot * 9 + static_cast<UINT>(pass)) * 7;
    D3D12_CPU_DESCRIPTOR_HANDLE c = g_small.hud_heap->GetCPUDescriptorHandleForHeapStart();
    c.ptr += static_cast<SIZE_T>(base) * g_small.inc;
    for (int i = 0; i < 3; ++i, c.ptr += g_small.inc) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = srv[i] ? sf[i] : DXGI_FORMAT_R8G8B8A8_UNORM;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(srv[i], &sv, c);
    }
    for (int i = 0; i < 3; ++i, c.ptr += g_small.inc) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = uav[i] ? uf[i] : (i == 0 ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R32_FLOAT);
        uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        dev->CreateUnorderedAccessView(uav[i], nullptr, &uv, c);
    }
    {   // u3: the counts buffer (raw)
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = DXGI_FORMAT_R32_TYPELESS;
        uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uv.Buffer.NumElements = 64; // 256 bytes: HUD counts at 0, jitter witness at 32
        uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        dev->CreateUnorderedAccessView(g_small.hud_stats.Get(), nullptr, &uv, c);
    }
    D3D12_GPU_DESCRIPTOR_HANDLE gh = g_small.hud_heap->GetGPUDescriptorHandleForHeapStart();
    gh.ptr += static_cast<UINT64>(base) * g_small.inc;
    ID3D12DescriptorHeap* heaps[] = {g_small.hud_heap.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(g_small.hud_root.Get());
    l->SetPipelineState(g_small.hud_pso[pass].Get());
    l->SetComputeRootDescriptorTable(0, gh);
    l->SetComputeRoot32BitConstants(1, 8, k, 0);
    l->Dispatch(gx, gy, 1);
}
// The sharpening target for the upscaled picture, (re)made when the output size or format changes.
bool small_sharp_target(uint32_t w, uint32_t h, DXGI_FORMAT f)
{
    if (g_small.sharp && g_small.sharp_w == w && g_small.sharp_h == h && g_small.sharp_f == f) return true;
    g_small.sharp.Reset();
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = f;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(g_small.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                       IID_PPV_ARGS(&g_small.sharp))))
        return false;
    g_small.sharp->SetName(L"NeuralAlias render-small sharpening");
    g_small.sharp_w = w; g_small.sharp_h = h; g_small.sharp_f = f;
    return true;
}
constexpr char kStretchHlsl[] = R"(
Texture2D<float4> t_in : register(t0);
RWTexture2D<float4> u_out : register(u0);
SamplerState s_lin : register(s0);
cbuffer C : register(b0) { uint ow; uint oh; float rx; float ry; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= ow || id.y >= oh) return;
    u_out[id.xy] = t_in.SampleLevel(s_lin, (float2(id.xy) + 0.5) * float2(rx, ry), 0);
})";
bool small_init(ID3D12CommandQueue* q)
{
    if (g_small.tried) return g_small.ok && g_small.queue.Get() == q;
    g_small.tried = true;
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&g_small.device)))) return false;
    ID3D12Device* dev = g_small.device.Get();
    g_small.queue = q;
    const D3D12_COMMAND_LIST_TYPE type = q->GetDesc().Type;
    for (auto& a : g_small.alloc)
        if (FAILED(dev->CreateCommandAllocator(type, IID_PPV_ARGS(&a)))) return false;
    if (FAILED(dev->CreateCommandList(0, type, g_small.alloc[0].Get(), nullptr, IID_PPV_ARGS(&g_small.list)))) return false;
    g_small.list->Close();
    g_small.list->SetName(L"NeuralAlias render-small upscale");
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_small.fence)))) return false;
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
        FAILED(dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_small.root))))
        return false;
    if (FAILED(::na::shader_cache::Compile(kStretchHlsl, sizeof(kStretchHlsl) - 1, "j2_small_stretch.hlsl", nullptr, nullptr, "main", "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err)))
        return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g_small.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_small.pso)))) return false;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kRing * 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_small.heap)))) return false;
    g_small.inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g_small.ok = true;
    return true;
}
// `in` readable (NON_PIXEL_SHADER_RESOURCE), `out` in UNORDERED_ACCESS.
void small_stretch(ID3D12GraphicsCommandList* l, ID3D12Resource* in, ID3D12Resource* out, uint32_t ow, uint32_t oh, uint32_t slot)
{
    ID3D12Device* dev = g_small.device.Get();
    D3D12_CPU_DESCRIPTOR_HANDLE c = g_small.heap->GetCPUDescriptorHandleForHeapStart();
    c.ptr += static_cast<SIZE_T>(slot) * 2 * g_small.inc;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = typed(in->GetDesc().Format);
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    dev->CreateShaderResourceView(in, &sv, c);
    c.ptr += g_small.inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = typed(out->GetDesc().Format);
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    dev->CreateUnorderedAccessView(out, nullptr, &uv, c);
    D3D12_GPU_DESCRIPTOR_HANDLE gh = g_small.heap->GetGPUDescriptorHandleForHeapStart();
    gh.ptr += static_cast<UINT64>(slot) * 2 * g_small.inc;
    ID3D12DescriptorHeap* heaps[] = {g_small.heap.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(g_small.root.Get());
    l->SetPipelineState(g_small.pso.Get());
    l->SetComputeRootDescriptorTable(0, gh);
    const float rx = 1.0f / static_cast<float>(ow), ry = 1.0f / static_cast<float>(oh);
    uint32_t k[4] = {ow, oh, 0, 0};
    std::memcpy(&k[2], &rx, 4);
    std::memcpy(&k[3], &ry, 4);
    l->SetComputeRoot32BitConstants(1, 4, k, 0);
    l->Dispatch((ow + 7) / 8, (oh + 7) / 8, 1);
}
void small_note(const char* t) { std::snprintf(g.stats.small_note, sizeof g.stats.small_note, "%s", t); }
// Native HUD: lays this frame's HUD layers onto the upscaled picture. `cur` holds the picture
// (UNORDERED_ACCESS, or NON_PIXEL_SHADER_RESOURCE when *cur_state says so) and is either `out`
// or g_small.sharp; the result lands in the other one, which is returned (UNORDERED_ACCESS).
// The layers go RENDER_TARGET -> NON_PIXEL_SHADER_RESOURCE -> RENDER_TARGET.
ID3D12Resource* layer_composite(ID3D12GraphicsCommandList* l, uint32_t si, ID3D12Resource* cur, ID3D12Resource* out, UINT* out_state,
                                DXGI_FORMAT of, uint32_t ow, uint32_t oh, const na::j2::native_hud::Layer& layer,
                                std::vector<D3D12_RESOURCE_BARRIER>& b)
{
    constexpr UINT RT = D3D12_RESOURCE_STATE_RENDER_TARGET, NPSR = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   UAV = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    ID3D12Resource* sharp = g_small.sharp.Get();
    ID3D12Resource* dst = cur == out ? sharp : out;
    if (cur == out) { b.push_back(uav_barrier(out)); add(b, out, *out_state, NPSR); *out_state = NPSR; }
    else { b.push_back(uav_barrier(sharp)); add(b, sharp, UAV, NPSR); add(b, out, *out_state, UAV); *out_state = UAV; }
    add(b, layer.n0, RT, NPSR);
    add(b, layer.n1, RT, NPSR);
    flush(l, b);
    uint32_t grey_bits = 0;
    std::memcpy(&grey_bits, &layer.grey, 4);
    const uint32_t k[8] = {ow, oh, ow, oh, (g_hud_view.load(std::memory_order_relaxed) ? 1u : 0u) | (layer.srgb ? 4u : 0u), 0, grey_bits, 0};
    ID3D12Resource* const srv[3] = {cur, layer.n0, layer.n1};
    const DXGI_FORMAT sf[3] = {of, layer.view, layer.view};
    ID3D12Resource* const uav[3] = {dst, nullptr, nullptr};
    const DXGI_FORMAT uf[3] = {of, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
    hud_pass(l, 4, si, srv, sf, uav, uf, k, (ow + 7) / 8, (oh + 7) / 8);
    b.push_back(uav_barrier(dst));
    add(b, layer.n0, NPSR, RT);
    add(b, layer.n1, NPSR, RT);
    if (cur == sharp) add(b, sharp, NPSR, UAV);
    return dst;
}

} // namespace

void SetRenderSmall(bool on)
{
    g_render_small.store(on);
    na::observe::SetDepthClearListener(on ? &on_depth_clear : nullptr);
}
bool RenderSmall() { return g_render_small.load(); }
uint32_t SmallWindowLevel()
{
    return g_render_small.load(std::memory_order_relaxed) && na::present::Scaling() ? SmallLevelFor(na::present::RenderScale()) : 0u;
}
uint32_t ModelShown()
{
    const na::settings::Settings& st = na::settings::Get();
    const uint32_t fold = st.j2_fold_mode.load();
    const uint32_t level = st.small_window.load() || st.level_window_test.load() ? st.level_window_asked.load() : fold;
    return PresetFor(st.j2_preset.load(), WorldQuality(level), fold && !SmallWindowLevel() ? PresetRoute::Fold : PresetRoute::SmallWindow);
}
bool LodSelectable()
{
    const na::settings::Settings& st = na::settings::Get();
    if (RenderSmall()) return st.small_window.load() != 0;
    return !na::settings::AddedUpscalingAllowed() || st.j2_scale_mode.load() == 0;
}
void SetHudMaskView(bool on) { g_hud_view.store(on); }
void SetHudMaskEnabled(bool on) { g_hud_mask_on.store(on); }
bool HudMaskEnabled() { return g_hud_mask_on.load(); }
bool HudMaskView() { return g_hud_view.load(); }

bool CameraBinding(uint64_t resource, uint64_t offset, uint32_t param, bool table)
{
    int64_t co = -1;
    na::camera::VpGeometry main{};
    {
        std::lock_guard<std::mutex> lock(g_cam_pub_m);
        if (g_cam_pub_param < 0 || param != static_cast<uint32_t>(g_cam_pub_param) || table != g_cam_pub_table || !g_cam_pub_geo_valid) return false;
        bool known = false;
        for (size_t i = 0; i < g_cam_pub_n && !known; ++i) known = g_cam_pub[i] == resource;
        if (!known) return false;
        co = g_cam_pub_offset;
        main = g_cam_pub_geo;
    }
    // The same buffer and slot also carry other constants (Anno: the UI's own blocks in the same
    // ring buffer, 0ff948f lost most UI text). Only a block that holds the main camera itself, at
    // the camera's offset, makes the draw a world draw.
    if (co < 0) return false;
    std::vector<uint8_t> bytes(64);
    if (na::observe::ReadBuffer(resource, offset + static_cast<uint64_t>(co), bytes.data(), 64) != 64) return false;
    for (auto layout : {na::camera::Layout::RowMajor, na::camera::Layout::ColumnMajor}) {
        const auto m = na::camera::LoadMatrix(bytes, 0, layout);
        na::camera::Candidate c{};
        na::camera::VpGeometry v{};
        if (!na::camera::ViewProjection(m, c) || !na::camera::DecomposeViewProjection(m, v)) continue;
        double dot = 0, d2 = 0, len2 = 0;
        for (int j = 0; j < 3; ++j) {
            dot += v.forward[j] * main.forward[j];
            d2 += (v.position[j] - main.position[j]) * (v.position[j] - main.position[j]);
            len2 += main.position[j] * main.position[j];
        }
        if (dot > 0.98 && std::abs(v.sy - main.sy) <= 0.05 * std::abs(main.sy) && d2 <= 0.01 * len2 + 100.0) return true;
    }
    return false;
}
// I1.4: the frame that just closed reached Present without a deferred
// record (the in-frame detector missed it). Its depth and motion come from here instead: the
// selected scene depth as all submitted work left it, and that frame's own applied camera and
// jitter (else record()'s usual short prediction). Exactly one source per frame: only when no
// deferred record exists for it, and the result is used by this same Present. A depth cleared
// again after its first clear may no longer hold the scene: refused (counted) until a
// record-time snapshot exists. Called with g.m held, inside PresentUpscale's HostWorkScope.
void present_refuse(const char* why)
{
    ++g.stats.small_present_refused;
    std::snprintf(g.stats.small_present_why, sizeof g.stats.small_present_why, "%s", why);
}
bool present_source(ID3D12CommandQueue* queue, ExecuteFn forward)
{
    if (!g_render_small.load(std::memory_order_relaxed) || !na::present::Scaling() || g.latched || !g.dlss_ready ||
        Paused() || g.queue.Get() != queue || !forward || g.frame == 0)
        return false;
    const uint64_t closed = g.frame - 1;
    if (g.def.valid && g.def.frame == closed) return false; // the in-frame source already ran
    if (g.submitted_frame == closed) return false;           // J2 ran for this frame some other way
    uint64_t depth = 0, color = 0;
    na::observe::GetLiveSelection(&depth, &color);
    if (!depth || !color) { present_refuse("no selected scene depth and colour"); return false; }
    if (g.depth_clears_closed > 1) { present_refuse("the scene depth was cleared again after the scene"); return false; }
    SceneInput si;
    si.frame = closed; si.color = color; si.depth = depth;
    if (color == g.small_color && depth == g.small_depth) { si.color_sub = g.small_csub; si.depth_sub = g.small_dsub; }
    else {
        ComPtr<ID3D12Resource> c, d;
        c.Attach(na::observe::AcquireResource(color));
        d.Attach(na::observe::AcquireResource(depth));
        if (!c || !d) { present_refuse("the scene resources are gone"); return false; }
        const auto cd = c->GetDesc(), dd = d->GetDesc();
        if (cd.MipLevels > 1 || cd.DepthOrArraySize > 1 || dd.MipLevels > 1 || dd.DepthOrArraySize > 1) {
            present_refuse("no learned subresource for a mip/array scene");
            return false;
        }
        si.color_sub = si.depth_sub = 0;
    }
    if (g.pcam.valid && g.pcam.frame == closed) {
        si.has_camera = true; si.vp = g.pcam.vp; si.reversed = g.cam_rev;
        si.jitter[0] = g.pcam.px[0]; si.jitter[1] = g.pcam.px[1]; si.injected = true;
    } else si.has_camera = false;
    si.at_present = true;
    PendingHistory pending;
    ID3D12GraphicsCommandList* ours = nullptr;
    const uint32_t slot = g.slot;
    g.frame = closed; // record() works in the frame the inputs belong to
    const bool ok = record(nullptr, 0, depth, color, &ours, pending, nullptr, nullptr, &si);
    g.frame = closed + 1;
    if (!ok || !ours || !g.def.valid || g.def.frame != closed) {
        na::capture::j2::Discard(pending.capture, true);
        present_refuse(g.stats.reason[0] ? g.stats.reason : "record refused");
        return false;
    }
    ID3D12CommandList* one[1] = {ours};
    forward(queue, 1, one);
    g.slot = (g.slot + 1) % kRing;
    g.slots[slot].fence_value = g.fence_next++;
    queue->Signal(g.fence.Get(), g.slots[slot].fence_value);
    g.tracker = pending.tracker;
    if (pending.has_interlopers) g.interlopers = pending.interlopers;
    g.eval_selection_version = pending.selection_version;
    committed_sources(pending);
    picture_submitted(closed);
    g.no_camera_last = pending.no_camera;
    if (pending.reset) g.last_reset_frame = closed;
    if (!pending.keep_reset) g.resume_reset = false;
    if (pending.cut) ++g.stats.cuts;
    na::capture::j2::Discard(pending.capture, false);
    return true;
}
// ---- Render-small jitter witness (generic: compares the game's own consecutive pictures) ----
bool witness_targets(ID3D12Resource* frame, uint32_t rw, uint32_t rh)
{
    ID3D12Device* dev = g_small.device.Get();
    const D3D12_RESOURCE_DESC fd = frame->GetDesc();
    if (!g_small.wread[0]) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 256; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        for (uint32_t i = 0; i < kRing; ++i)
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_small.wread[i])))) {
                for (auto& r : g_small.wread) r.Reset();
                return false;
            }
    }
    if (!g_small.wprev || g_small.wprev_w != rw || g_small.wprev_h != rh || g_small.wprev_f != fd.Format) {
        g_small.wprev.Reset();
        g_small.wprev_valid = false;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC pd = fd;
        pd.Flags = D3D12_RESOURCE_FLAG_NONE; pd.MipLevels = 1; pd.DepthOrArraySize = 1;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &pd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                                                IID_PPV_ARGS(&g_small.wprev))))
            return false;
        g_small.wprev_w = rw; g_small.wprev_h = rh; g_small.wprev_f = fd.Format;
    }
    return true;
}
// Completed counts qualify the same colour source for FUTURE frames. Raster
// injection stays on, and evidence continues after a convention is learned.
// hud_unblend: the un-blended scene at render size (the picture's format) and the readbacks.
bool unblend_target(uint32_t w, uint32_t h, DXGI_FORMAT f)
{
    if (!g_small.ublend || g_small.ublend_w != w || g_small.ublend_h != h || g_small.ublend_f != f) {
        g_small.ublend.Reset();
        if (!texture(w, h, f, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, g_small.ublend)) return false;
        g_small.ublend->SetName(L"NeuralAlias HUD un-blended scene");
        g_small.ublend_w = w; g_small.ublend_h = h; g_small.ublend_f = f;
    }
    if (!g_small.uread[0]) {
        D3D12_HEAP_PROPERTIES rp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = 256; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        for (uint32_t i = 0; i < kRing; ++i)
            if (FAILED(g_small.device->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_small.uread[i])))) {
                for (auto& r : g_small.uread) r.Reset();
                return false;
            }
    }
    return true;
}
void unblend_read(uint32_t si)
{
    if (!g_small.uread_valid[si]) return;
    g_small.uread_valid[si] = false;
    uint32_t v[5] = {};
    void* ptr = nullptr;
    const D3D12_RANGE r{0, 20};
    if (FAILED(g_small.uread[si]->Map(0, &r, &ptr)) || !ptr) return;
    std::memcpy(v, ptr, sizeof v);
    const D3D12_RANGE none{0, 0};
    g_small.uread[si]->Unmap(0, &none);
    na::j2::hud_unblend::ReportCheck(v[0], v[1], v[2], v[3], v[4]);
}
// Records the un-blend pass (L0/L1 RENDER_TARGET -> back to RENDER_TARGET; `frame` NON_PIXEL_SHADER_RESOURCE):
// g_small.ublend ends NON_PIXEL_SHADER_RESOURCE, the counts copied to uread[si].
bool unblend_record(ID3D12GraphicsCommandList* l, uint32_t si, ID3D12Resource* frame, DXGI_FORMAT ff, uint32_t rw, uint32_t rh,
                    const na::j2::native_hud::Layer& layer, std::vector<D3D12_RESOURCE_BARRIER>& b)
{
    constexpr UINT RT = D3D12_RESOURCE_STATE_RENDER_TARGET, NPSR = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   UAV = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (!hud_init() || !unblend_target(rw, rh, ff)) return false;
    add(b, layer.l0, RT, NPSR);
    add(b, layer.l1, RT, NPSR);
    flush(l, b);
    uint32_t grey_bits = 0;
    std::memcpy(&grey_bits, &layer.grey, 4);
    const uint32_t k[8] = {rw, rh, rw, rh, layer.srgb ? 4u : 0u, 0, grey_bits, 0};
    {
        ID3D12Resource* const srv[3] = {nullptr, nullptr, nullptr};
        const DXGI_FORMAT sf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
        ID3D12Resource* const uav[3] = {nullptr, nullptr, nullptr};
        const DXGI_FORMAT uf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
        hud_pass(l, 8, si, srv, sf, uav, uf, k, 1, 1);
    }
    b.push_back(uav_barrier(g_small.hud_stats.Get()));
    flush(l, b);
    {
        ID3D12Resource* const srv[3] = {frame, layer.l0, layer.l1};
        const DXGI_FORMAT sf[3] = {ff, layer.view, layer.view};
        ID3D12Resource* const uav[3] = {g_small.ublend.Get(), nullptr, nullptr};
        const DXGI_FORMAT uf[3] = {ff, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
        hud_pass(l, 7, si, srv, sf, uav, uf, k, (rw + 7) / 8, (rh + 7) / 8);
    }
    b.push_back(uav_barrier(g_small.ublend.Get()));
    b.push_back(uav_barrier(g_small.hud_stats.Get()));
    add(b, g_small.ublend.Get(), UAV, NPSR);
    add(b, g_small.hud_stats.Get(), UAV, D3D12_RESOURCE_STATE_COPY_SOURCE);
    add(b, layer.l0, NPSR, RT);
    add(b, layer.l1, NPSR, RT);
    flush(l, b);
    l->CopyBufferRegion(g_small.uread[si].Get(), 0, g_small.hud_stats.Get(), 64, 32);
    add(b, g_small.hud_stats.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, UAV);
    flush(l, b);
    g_small.uread_valid[si] = true;
    return true;
}
void witness_read(uint32_t si)
{
    if (!g_small.wread_valid[si]) return;
    g_small.wread_valid[si] = false;
    uint32_t v[4] = {};
    void* ptr = nullptr;
    const D3D12_RANGE r{0, 16};
    if (FAILED(g_small.wread[si]->Map(0, &r, &ptr)) || !ptr) return;
    std::memcpy(v, ptr, sizeof v);
    const D3D12_RANGE none{0, 0};
    g_small.wread[si]->Unmap(0, &none);
    if (!(g_small.wread_source[si] == g_small.final_jitter.Key())) return;
    g_small.w_tested += v[0]; g_small.w_unshifted += v[1]; g_small.w_shifted += v[2]; g_small.w_opposite += v[3];
    if (++g_small.w_frames < 60) return;
    g.stats.witness_tested = g_small.w_tested; g.stats.witness_unshifted = g_small.w_unshifted; g.stats.witness_shifted = g_small.w_shifted + g_small.w_opposite;
    ++g.stats.witness_windows;
    if (g_small.final_jitter.Observe(g_small.wread_source[si],
        {g_small.wread_frame[si],g_small.w_tested,g_small.w_unshifted,g_small.w_shifted,g_small.w_opposite}))
        ++g.stats.jitter_input_changes;
    g.stats.jitter_input_convention = static_cast<uint32_t>(g_small.final_jitter.Get());
    g.stats.jitter_input_epoch = g_small.final_jitter.Epoch();
    if (g_small.w_tested >= 20000) {
        if (g_small.w_unshifted > 3 * g_small.w_shifted) ++g_small.w_unseen_windows;
        else if (g_small.w_shifted > g_small.w_unshifted) g_small.w_unseen_windows = 0;
        // Measurement only (the team 20cddb8 point 4): the verdict is reported, it never switches
        // jitter off or resets DLSS history (those switches changed the sampled camera and
        // cut history without repairing anything).
        if (g_small.w_unseen_windows >= 2) {
            if (!g.stats.jitter_unseen) ++g.stats.jitter_unseen_count;
            g.stats.jitter_unseen = true;
            g_small.w_unseen_windows = 0;
        } else if (g_small.w_shifted > g_small.w_unshifted) g.stats.jitter_unseen = false;
    }
    g_small.w_frames = g_small.w_tested = g_small.w_unshifted = g_small.w_shifted = g_small.w_opposite = 0;
}
// HUD fallback counts of the frame that last used this ring slot (its GPU work has completed).
void hud_read(uint32_t si)
{
    if (!g_small.hread_valid[si]) return;
    g_small.hread_valid[si] = false;
    uint32_t v[4] = {};
    void* ptr = nullptr;
    const D3D12_RANGE r{0, 16};
    if (FAILED(g_small.hread[si]->Map(0, &r, &ptr)) || !ptr) return;
    std::memcpy(v, ptr, sizeof v);
    const D3D12_RANGE none{0, 0};
    g_small.hread[si]->Unmap(0, &none);
    // v[0] = mask pixels, v[1] = tested pixels (this slot's parity), at bytes 48 / 52 + 8 * parity.
    const uint32_t px = g_small.hud_w * g_small.hud_h;
    g.stats.hud_fb_mask_px = v[0];
    g.stats.hud_fb_tested_px = v[1];
    g.stats.hud_fb_cover_permille = px ? static_cast<uint32_t>(uint64_t(v[0]) * 1000u / px) : 0u;
    // A HUD rarely covers a third of the screen; more is most likely a menu or misread scenery,
    // which keeps learning but is not protected (it would replace DLSS with NIS over that area).
    g_small.hud_protect_off = g.stats.hud_fb_cover_permille > 300;
}
static bool present_upscale(ID3D12CommandQueue* queue, ID3D12Resource* frame, uint32_t rw, uint32_t rh,
                    ID3D12Resource* out, uint32_t ow, uint32_t oh, bool hdr,
                    const native_hud::Layer* supplied,ID3D12CommandList* replay)
{
    if (!queue || !frame || !out || !rw || !rh || !ow || !oh) return false;
    const bool probe_replay=replay&&native_hud::Automatic();
    if(!supplied)native_hud::AutomaticFrame(frame,queue,rw,rh,ow,oh,false);
    // Native HUD: whether this frame's HUD was drawn into the native layers (then the proxy
    // holds the scene only, which is what DLSS gets).
    na::j2::native_hud::Layer layer;
    bool layer_frame = supplied?(layer=*supplied,true):na::j2::native_hud::TakeFrame(frame, rw, rh, ow, oh, &layer,queue);
    const bool separate_scene=replay&&layer.reconstruction;
    // Frame Generation on top of render-small: the presenter asks this upscale for its picture without the interface.
    // Without native HUD layers, the game's own HUD-free picture for this frame (the live copy point, one-shot, taken
    // before this route's lock as everywhere else) goes into DLSS and the interface is laid back on after it.
    ID3D12Resource* const fg_hudfree = !replay ? na::present::UpscaleHudFreeTarget() : nullptr;
    // Require a verdict before trying the native split so failed snapshots
    // and preparation cannot silently fall back to processing the interface.
    auto* const native_proof = fg_hudfree && layer_frame && layer.picture && !(layer.native_picture && layer.native_check)
        ? na::present::UpscaleHudProofTarget() : nullptr;
    ComPtr<ID3D12Resource> live_hf; // render size, RENDER_TARGET at rest
    if (fg_hudfree && !layer_frame) {
        const char* why = nullptr;
        if (ID3D12Resource* hf = LiveHudFree(&why)) {
            const auto hd = hf->GetDesc();
            if (hd.Width == rw && hd.Height == rh && na::color::ViewFormat(hd.Format) == na::color::ViewFormat(frame->GetDesc().Format)) live_hf = hf;
        }
    }
    const uint32_t paste_encoding = na::color::ShaderMode(na::color::ForStoredPicture(out->GetDesc().Format, hdr));
    const uint64_t hud_epoch = na::present::HudEpoch(); // the copy point this frame's picture was taken at; Decide may move it
    bool hud_keep_out = false; // the shared search has settled where the interface starts
    if (live_hf) {
        na::fg::SmallHud::Sample sample;
        {
            std::lock_guard<std::mutex> lock(g.m);
            if (g_small.fence) sample = g_small.split.Collect(g_small.paste, g_small.fence->GetCompletedValue(), live_hf.Get(), paste_encoding);
        }
        const auto use = g_small.split.Decide(sample); // the presenting thread's only; not under this route's lock (see above)
        hud_keep_out = use == na::fg::SmallHud::Use::KeepOut;
        if (use == na::fg::SmallHud::Use::Searching) na::present::UpscaleHudSearching();
        static na::fg::SmallHud::Use said = na::fg::SmallHud::Use::Searching;
        static bool said_any = false;
        if (!said_any || said != use) {
            said_any = true; said = use;
            if (hud_keep_out) na::eventlog::Emit("small_window12", "hud=kept_out_of_dlss (laid over the full-size picture)");
            else na::eventlog::Emit("small_window12", "hud=through_dlss why=\"%s\"", na::fg::SmallHud::Why(use));
        }
    }
    const ExecuteFn forward = g_forward.load(std::memory_order_relaxed);
    const na::observe::HostWorkScope host; // our list is never observed as the game's
    std::lock_guard<std::mutex> lock(g.m);
    if(replay&&!(g.enabled.load()&&g.def.valid&&g.def.frame==g.frame&&g.def.w==rw&&g.def.h==rh&&
        g.queue.Get()==queue&&g.dlss_ready))return false;
    if (!forward) { ++g.stats.small_failed; small_note("Render-small: no game submission seen yet."); return false; }
    if (!small_init(queue)) { ++g.stats.small_failed; small_note("Render-small could not set up its upscale pass on this queue."); return false; }
    g.stats.small_rw = rw; g.stats.small_rh = rh; g.stats.small_ow = ow; g.stats.small_oh = oh;
    const uint32_t si = g_small.slot;
    if (g_small.value[si] && g_small.fence->GetCompletedValue() < g_small.value[si]) {
        // Six presents behind: never wait on the game's thread; the presenter keeps its old picture.
        ++g.stats.small_failed;
        small_note("Render-small: the upscale ring is still busy (GPU six frames behind).");
        return false;
    }
    // The ring fence proves this slot's previous GPU consumption is finished.
    const auto hud_completed=g_small.fence->GetCompletedValue();
    if(hud_completed!=UINT64_MAX)for(uint32_t j=0;j<kRing;++j)if(g_small.value[j]&&hud_completed>=g_small.value[j]){
        bool identity=false,clean=false;na::j2::native_hud::Picture::ProofReceipt receipt;
        if(g_small.hud_picture[j]&&g_small.hud_picture[j]->ProofAfterCompletion(identity,clean,&receipt)){
            na::j2::native_hud::ReportAutomatic(g_small.hud_ticket[j],receipt.hud_pixels,receipt.separated_pixels);
            if(g_small.native_hud_result[j])na::j2::native_hud::ReportNativePictureResult(identity,receipt.tested,receipt.matched,receipt.maximum_error);
            else na::j2::native_hud::ReportPictureResult(identity,clean,receipt.tested,receipt.matched,receipt.maximum_error);
            const auto& association=g_small.hud_association[j];
            if(association.source)na::j2::hud_unblend::ReportProbe(association.source,association.generation,identity,receipt.tested,receipt.picture_matched);
        }
        g_small.native_hud_result[j]=false;
        g_small.hud_ticket[j]={};
        g_small.hud_association[j]={};
        auto& probe=g_small.canvas_probe[j];
        if(probe.picture&&probe.picture->ProofAfterCompletion(identity,clean,&receipt))
            na::j2::native_hud::ReportCanvasProbe(probe.source,probe.generation,identity,receipt.tested,receipt.matched,receipt.maximum_error);
        probe={};
        g_small.hud_owner[j].reset();g_small.hud_picture[j].reset();
    }
    g_small.hud_owner[si]=layer.owner;
    g_small.hud_picture[si]=layer_frame&&!replay?layer.picture:nullptr;
    g_small.hud_association[si]={layer.association_source,layer.association_generation};
    g_small.hud_ticket[si]=layer.route_ticket;
    if (g_small.owned) na::gpu::Collect();
    g_small.owned_recording=false;
    // The native submit path publishes the guide alongside this evaluation.
    const bool record_nr = !probe_replay && na::nr::WantsInputs();
    if (na::gpu::Enabled() && !record_nr) {
        if(!g_small.owned)g_small.owned=std::make_shared<na::gpu::Recording>();
        g_small.owned_recording=g_small.owned->Open(g_small.device.Get(),queue);
    }
    ID3D12GraphicsCommandList* l = g_small.owned_recording ? g_small.owned->Native() : g_small.list.Get();
    const auto close_list=[&]{return g_small.owned_recording ? g_small.owned->Close() : SUCCEEDED(l->Close());};
    if (!g_small.owned_recording && (FAILED(g_small.alloc[si]->Reset()) || FAILED(l->Reset(g_small.alloc[si].Get(), nullptr)))) {
        ++g.stats.small_failed; small_note("Render-small: could not reset its list."); return false;
    }
    hud_read(si);
    unblend_read(si);
    constexpr UINT PRESENT = D3D12_RESOURCE_STATE_PRESENT, NPSR = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   UAV = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    std::vector<D3D12_RESOURCE_BARRIER> b;
    if(layer.picture&&layer.picture->Prepared()&&(layer.unblend||native_hud::Automatic())){
        auto copy=layer.picture->ForkSnapshot(l);
        if(!copy){layer={};layer_frame=false;g_small.hud_picture[si].reset();g_small.hud_owner[si].reset();g_small.hud_ticket[si]={};}
        else {layer.picture=std::move(copy);g_small.hud_picture[si]=layer.picture;}
    }
    add(b, frame, PRESENT, NPSR);
    add(b, out, NPSR, UAV);
    if(layer.probe&&layer.probe->Prepared())layer.probe=layer.probe->ForkSnapshot(l);
    if(layer.probe){
        flush(l,b);
        if(layer.probe->Probe(l,frame,frame->GetDesc().Format))
            g_small.canvas_probe[si]={layer.probe,layer.probe_owner,layer.probe_source,layer.probe_generation};
    }
    if(layer.native_picture&&layer.native_check&&layer.picture){
        flush(l,b);
        const bool native=layer.picture->PresentNative(l,frame,typed(frame->GetDesc().Format),layer.native_picture,layer.native_check,out,g_hud_view.load(std::memory_order_relaxed));
        if(!native){
            g_small.hud_picture[si].reset();small_stretch(l,frame,out,ow,oh,si);
            const auto written=uav_barrier(out);l->ResourceBarrier(1,&written);
            sharpen::RecordPicture(g_small.device.Get(),g_sharpen_stretched,l,out,hdr,si,kRing);
        }
        g_small.native_hud_result[si]=native;
        uint32_t hud_capture=0;
        if(na::capture::j2::Armed()&&layer.recording_identity){
            auto id=*layer.recording_identity;id.presentation_only=true;id.owns_present=true;id.present_ordinal=g.frame;
            na::capture::j2::Planes planes;
            planes.color=layer.reconstruction?layer.reconstruction->Scene():id.evaluation_succeeded?layer.picture->Input():layer.picture->Scene();
            planes.output=out;id.color_format=planes.color->GetDesc().Format;
            planes.extra[planes.extra_count++]={"hud_scene",layer.picture->Scene(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            planes.extra[planes.extra_count++]={"hud_full",layer.picture->Full(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            planes.extra[planes.extra_count++]={"hud_native",layer.native_picture,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            planes.extra[planes.extra_count++]={"hud_replay_check",layer.native_check,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            hud_capture=na::capture::j2::RecordEvaluation(l,planes,id);
        }
        add(b,frame,NPSR,PRESENT);add(b,out,UAV,PRESENT);flush(l,b);
        if(!close_list()){na::capture::j2::Discard(hud_capture,false);return false;}
        ID3D12CommandList* work[]={l};
        if(!na::gpu::SubmitMixed(queue,1,work,g_small.owned_recording?g_small.owned.get():nullptr,forward)){na::capture::j2::Discard(hud_capture,false);return false;}
        if(hud_capture)na::capture::j2::Submitted(hud_capture,queue,g.stats.submissions);
        g_small.value[si]=g_small.next++;queue->Signal(g_small.fence.Get(),g_small.value[si]);g_small.slot=(si+1)%kRing;
        if(native)++g.stats.small_hud_layer;
        return true; // DLSS already ran once, before this native HUD replay
    }
    // DLSS needs this frame's depth + motion, recorded on this same queue (so the GPU runs them
    // first), at the picture's size, and a DLSS instance on this device.
    if (!replay&&!(g.def.valid && g.def.frame + 1 == g.frame)) present_source(queue, forward);
    const auto& d = g.def;
    const bool fresh = d.valid && d.frame + (replay?0u:1u) == g.frame && d.w == rw && d.h == rh;
    const bool can_dlss = !probe_replay && fresh && forward && g.dlss_ready && g.device && g.device.Get() == g_small.device.Get() &&
                          g.queue.Get() == queue && g.depth32 && g.motion && Paused() == false;
    if(!supplied)native_hud::AutomaticFrame(frame,queue,rw,rh,ow,oh,can_dlss);
    if (can_dlss) {
        const na::jitter::Source source{d.selection_version,rw,rh,static_cast<uint32_t>(frame->GetDesc().Format)};
        if (!(source == g_small.final_jitter.Key())) {
            g_small.final_jitter.Bind(source);
            g_small.w_frames = g_small.w_tested = g_small.w_unshifted = g_small.w_shifted = g_small.w_opposite = 0;
            g_small.wprev_valid = false;
        }
    }
    witness_read(si);
    g.stats.jitter_input_convention = static_cast<uint32_t>(g_small.final_jitter.Get());
    g.stats.jitter_input_epoch = g_small.final_jitter.Epoch();
    // Declared jitter = the raster offset, as in 0ce11a8 (the tester 2026-11-04: since the calibration
    // declared 0 from 5d5b0f5 on, jitter stopped improving the picture and it blurred over time;
    // declaring the offset is the behaviour that looked far better). The calibration keeps
    // measuring and logging (j2jitter / jitter_witness) but no longer changes the declaration.
    const na::jitter::Sample colour_jitter{d.jx, d.jy};
    const neural_alias::JitterDiagnostic debug_jitter{na::settings::Get().j2_debug_jitter.load(std::memory_order_relaxed)};
    const auto declared = debug_jitter.Declared(colour_jitter.x, colour_jitter.y);
    const auto jitter_history = neural_alias::JitterHistoryForFrame(g.small_jitter_history, g.jitter_on,
        colour_jitter.x != 0.f || colour_jitter.y != 0.f, debug_jitter);
    bool dlss = false;
    bool evaluation_reset = false;
    bool small_shifted = false; // DLSS got the jitter-shifted colour (g_small.jshift, back to UAV after)
    // HUD separation: on when [j2] hud_nis > 0, for SDR pictures, once the last frame is held.
    const uint32_t hud_nis = na::settings::Get().j2_hud_nis.load(std::memory_order_relaxed);
    const bool hud_want = !native_hud::Automatic()&&!layer_frame && g_hud_mask_on.load(std::memory_order_relaxed) && hud_nis > 0 && !hdr && can_dlss &&
                          hud_init() && hud_targets(frame, rw, rh, ow, oh);
    const DXGI_FORMAT of = typed(out->GetDesc().Format);
    if (live_hf && !g_small.paste_failed && !g_small.paste.Ready() && !g_small.paste.Init(g_small.device.Get(), /*measure_coverage=*/true)) g_small.paste_failed = true;
    // The interface is laid back on only by a pass that is ready for this picture: otherwise DLSS keeps the game's picture.
    // It is measured whatever was decided, so the search goes on while the interface still goes through DLSS.
    const bool read_live_hf = live_hf && can_dlss && !hud_want && !g_small.paste_failed && g_small.paste.ScaledReady(paste_encoding);
    const bool use_live_hf = read_live_hf && hud_keep_out;
    bool hud_measured = false;
    bool fg_written = false; // the presenter's HUD-free picture was recorded
    const auto copy_hudfree = [&](ID3D12Resource* src, UINT src_state) {
        constexpr UINT SRC = D3D12_RESOURCE_STATE_COPY_SOURCE, DST = D3D12_RESOURCE_STATE_COPY_DEST,
                       NPS = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        if (src_state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) b.push_back(uav_barrier(src));
        add(b, src, src_state, SRC);
        add(b, fg_hudfree, NPS, DST);
        flush(l, b);
        l->CopyResource(fg_hudfree, src);
        add(b, src, SRC, src_state);
        add(b, fg_hudfree, DST, NPS);
        flush(l, b);
        fg_written = true;
    };
    // hud_unblend: the UI's effect is removed from DLSS's input first; the layers are laid on only
    // while the self-check agrees (else the picture is exactly the game's).
    ID3D12Resource* unblended = nullptr;
    bool unblend_ran = false;
    if (layer_frame && layer.unblend && layer.l0 && layer.l1 && !layer.picture) {
        unblend_ran = unblend_record(l, si, frame, typed(frame->GetDesc().Format), rw, rh, layer, b);
        if (unblend_ran && layer.compose) unblended = g_small.ublend.Get();
    }
    const bool hud_layer = layer_frame && !layer.picture && (!layer.unblend || (layer.compose && unblended)) && hud_init() && small_sharp_target(ow, oh, of);
    if (layer_frame && !layer.picture && !hud_layer) small_note("Render-small: the native HUD could not be laid on (no composite pass); HUD missing this frame.");
    bool draw_picture=probe_replay; // native/check discovery replay, without a second DLSS evaluation
    const auto small_quality = na::dlss::QualityForScale(rw, rh, ow, oh);
    const auto small_preset = PresetFor(na::settings::Get().j2_preset.load(), small_quality, PresetRoute::SmallWindow);
    bool hud_mask = false; // mask holds this frame's HUD and is applied
    bool hud_ran = false;  // the fallback passes ran (mask in NON_PIXEL_SHADER_RESOURCE until the end)
    const DXGI_FORMAT ff = typed(frame->GetDesc().Format);
    // Jitter witness inputs: this frame against the previous DLSS frame, when consecutive and the
    // declared jitter moved by at least a fifth of a pixel (else no verdict is possible).
    const float wdx = d.jx - g_small.wjx, wdy = d.jy - g_small.wjy;
    const bool witness = can_dlss && g.jitter_on && !g.jitter_unseen && g_small.wprev_valid && g_small.wprev_frame + 1 == d.frame &&
                         g_small.wprev_w == rw && g_small.wprev_h == rh && g_small.wprev_f == frame->GetDesc().Format &&
                         (wdx * wdx + wdy * wdy) >= 0.04f && hud_init();
    if (can_dlss) {
        add(b, g.motion.Get(), UAV, NPSR);
        if (read_live_hf) add(b, live_hf.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, NPSR);
        flush(l, b);
        if(layer_frame&&layer.picture) {
            draw_picture=separate_scene||layer.picture->Prepare(l,frame,ff,g.motion.Get(),layer.n0,layer.n1,layer.view,layer.grey,layer.srgb,layer.clean_allowed,of,g_hud_view.load(std::memory_order_relaxed));
        }
        if(replay&&!draw_picture){
            close_list();g_small.hud_picture[si].reset();g_small.hud_owner[si].reset();
            return false; // no NGX creation/evaluation has been recorded
        }
        if (witness) {
            const DXGI_FORMAT wf = typed(frame->GetDesc().Format);
            uint32_t k[8] = {rw, rh, 0, 0, 0, 0, 0, 0};
            std::memcpy(&k[6], &wdx, 4); std::memcpy(&k[7], &wdy, 4);
            {
                ID3D12Resource* const srv[3] = {nullptr, nullptr, nullptr};
                const DXGI_FORMAT sf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
                ID3D12Resource* const uav[3] = {nullptr, nullptr, nullptr};
                const DXGI_FORMAT uf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
                hud_pass(l, 6, si, srv, sf, uav, uf, k, 1, 1);
            }
            b.push_back(uav_barrier(g_small.hud_stats.Get()));
            flush(l, b);
            {
                ID3D12Resource* const srv[3] = {frame, g_small.wprev.Get(), g.motion.Get()};
                const DXGI_FORMAT sf[3] = {wf, wf, DXGI_FORMAT_R32G32_FLOAT};
                ID3D12Resource* const uav[3] = {nullptr, nullptr, nullptr};
                const DXGI_FORMAT uf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
                hud_pass(l, 5, si, srv, sf, uav, uf, k, (rw + 7) / 8, (rh + 7) / 8);
            }
            b.push_back(uav_barrier(g_small.hud_stats.Get()));
            add(b, g_small.hud_stats.Get(), UAV, D3D12_RESOURCE_STATE_COPY_SOURCE);
            flush(l, b);
            l->CopyBufferRegion(g_small.wread[si].Get(), 0, g_small.hud_stats.Get(), 32, 16);
            add(b, g_small.hud_stats.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, UAV);
            flush(l, b);
            g_small.wread_valid[si] = true;
            g_small.wread_source[si] = g_small.final_jitter.Key();
            g_small.wread_frame[si] = d.frame;
            ++g.stats.witness_frames;
        }
        if (hud_want && g_small.prev_valid) {
            g_small.hud_parity ^= 1u;
            // The learned map survives camera cuts and gaps (a HUD does); only a new size clears it.
            const bool forget = g_small.hud_fresh;
            g_small.hud_fresh = false;
            const uint32_t k[8] = {rw, rh, ow, oh, ((d.jx != 0.f || d.jy != 0.f) ? 2u : 0u) | (forget ? 4u : 0u) | (g_small.hud_protect_off ? 8u : 0u),
                                   g_small.hud_parity, 0, 0};
            {
                ID3D12Resource* const srv[3] = {nullptr, nullptr, nullptr};
                const DXGI_FORMAT sf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
                ID3D12Resource* const uav[3] = {nullptr, nullptr, nullptr};
                const DXGI_FORMAT uf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
                hud_pass(l, 3, si, srv, sf, uav, uf, k, 1, 1);
            }
            b.push_back(uav_barrier(g_small.hud_stats.Get()));
            flush(l, b);
            {
                ID3D12Resource* const srv[3] = {frame, g_small.prev.Get(), g.motion.Get()};
                const DXGI_FORMAT sf[3] = {ff, ff, DXGI_FORMAT_R32G32_FLOAT};
                ID3D12Resource* const uav[3] = {nullptr, g_small.hud.Get(), nullptr};
                const DXGI_FORMAT uf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_UNKNOWN};
                hud_pass(l, 0, si, srv, sf, uav, uf, k, (rw + 7) / 8, (rh + 7) / 8);
            }
            b.push_back(uav_barrier(g_small.hud.Get()));
            b.push_back(uav_barrier(g_small.hud_stats.Get()));
            add(b, g.motion.Get(), NPSR, UAV);
            flush(l, b);
            {
                ID3D12Resource* const srv[3] = {nullptr, nullptr, nullptr};
                const DXGI_FORMAT sf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
                ID3D12Resource* const uav[3] = {g.motion.Get(), g_small.hud.Get(), g_small.mask.Get()};
                const DXGI_FORMAT uf[3] = {DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R16_FLOAT};
                hud_pass(l, 1, si, srv, sf, uav, uf, k, (rw + 7) / 8, (rh + 7) / 8);
            }
            b.push_back(uav_barrier(g.motion.Get()));
            b.push_back(uav_barrier(g_small.mask.Get()));
            b.push_back(uav_barrier(g_small.hud_stats.Get()));
            add(b, g.motion.Get(), UAV, NPSR);
            add(b, g_small.mask.Get(), UAV, NPSR);
            add(b, g_small.hud_stats.Get(), UAV, D3D12_RESOURCE_STATE_COPY_SOURCE);
            flush(l, b);
            l->CopyBufferRegion(g_small.hread[si].Get(), 0, g_small.hud_stats.Get(), 48 + 8 * g_small.hud_parity, 8);
            add(b, g_small.hud_stats.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, UAV);
            flush(l, b);
            g_small.hread_valid[si] = true;
            hud_ran = true;
            ++g.stats.hud_fb_frames;
            // Applied: zero motion (dilate), DLSS's current-colour bias and the NIS HUD pixels.
            hud_mask = !g_small.hud_protect_off;
            if (hud_mask) ++g.stats.hud_fb_applied; else ++g.stats.hud_fb_learn_only;
        }
        na::dlss::EvalDesc e{};
        e.color = separate_scene?layer.reconstruction->Scene():draw_picture?layer.picture->Input():unblended?unblended:use_live_hf?live_hf.Get():frame;
        const DXGI_FORMAT input_format=typed(e.color->GetDesc().Format);
        // Jitter shift: the declared offset moved into the colour, so the picture does not shake.
        if (!vpj_mode() && (colour_jitter.x != 0 || colour_jitter.y != 0) && na::settings::Get().j2_jitter_shift.load(std::memory_order_relaxed) != 0 &&
            jshift_target(g_small.jshift, rw, rh, input_format) &&
            jshift_dispatch(l, e.color, g_small.jshift.Get(), rw, rh, input_format, colour_jitter.x, colour_jitter.y, kRing + si)) {
            b.push_back(uav_barrier(g_small.jshift.Get()));
            add(b, g_small.jshift.Get(), UAV, NPSR);
            flush(l, b);
            e.color = g_small.jshift.Get();
            small_shifted = true;
        }
        e.depth = g.depth32.Get();
        e.motion = g.motion.Get();
        e.output = out;
        e.render_w = e.max_render_w = rw;
        e.render_h = e.max_render_h = rh;
        e.out_w = ow;
        e.out_h = oh;
        e.quality = small_quality;
        e.preset = small_preset;
        e.view_id = kSmallViewId;
        e.jitter_x = declared.x;
        e.jitter_y = declared.y;
        g_small.last_jx = d.jx; g_small.last_jy = d.jy;
        // History continues only from the previous frame's evaluation at the same sizes.
        e.reset = d.reset || neural_alias::JitterHistoryChanged(g.small_jitter_history, jitter_history) ||
                  g.small_last == 0 || d.frame != g.small_last + 1 ||
                  g.small_ow != ow || g.small_oh != oh || g.small_rw != rw || g.small_rh != rh ||
                  g_small.applied_jitter_epoch != g_small.final_jitter.Epoch();
        e.hdr = separate_scene?is_float_color(e.color->GetDesc().Format):hdr;
        e.depth_inverted = d.reversed;
        if (na::dlss::UsingFsr316() && d.camera_valid) na::fsr316::SetPerspective(e, d.vp_cur);
        e.auto_exposure = true;
        e.keep_scene_alpha = false; // the finished picture: no effect of the game reads it any more
        // HUD protection: DLSS trusts this frame's colour where the learned mask says HUD.
        e.bias_current_color = draw_picture&&!separate_scene?layer.picture->Mask():hud_mask?g_small.mask.Get():nullptr;
        evaluation_reset = e.reset;
        if (!probe_replay && !replay) na::level_change::BeforeFrame(queue, g_small.device.Get(), {e.view_id, static_cast<uint32_t>(e.quality), ow, oh}, "dx12");
        dlss = na::dlss::Evaluate(l, e, &evaluation_reset);
        // As after DLSS inside the frame: while a measured scene cut waits for its reset, the output still holds the old
        // scene, so those frames show the picture DLSS was given, enlarged. Decided on the GPU; nothing on other frames.
        if (dlss) {
            b.push_back(uav_barrier(out));
            flush(l, b);
            compute_flow::RecordCutShow(l, d.cut, e.color, out);
        }
        // Frame Generation on top of render-small: it works on the full-size picture after this upscale. Its depth and
        // motion are this frame's at render size (as the Fold gives them), with no game camera (the proven camera-free
        // configuration), published when this list is submitted (the forward goes through Frame Generation's Execute).
        if (dlss && !probe_replay && g_live_fg.load(std::memory_order_relaxed) && na::fg::WantsInputs()) {
            flush(l, b);
            na::fg::EvalInputs fin{};
            fin.engine_frame = d.frame;
            fin.depth = e.depth;
            fin.motion = e.motion;
            fin.render_w = rw; fin.render_h = rh;
            fin.out_w = ow; fin.out_h = oh;
            fin.jitter_x = e.jitter_x; fin.jitter_y = e.jitter_y;
            fin.mv_scale_x = e.mv_scale_x; fin.mv_scale_y = e.mv_scale_y;
            fin.mv_low_res = true;
            fin.depth_inverted = e.depth_inverted ? 1u : 0u;
            fin.reset = evaluation_reset ? 1u : 0u;
            fin.reset_reason = evaluation_reset ? (d.reset ? 1u : 2u) : 0u;
            fin.camera_near = e.camera_near; fin.camera_far = e.camera_far;
            fin.vertical_fov = e.vertical_fov; fin.infinite_depth = e.infinite_depth;
            fin.camera_free = true;
            fin.picture = {na::nr::FrameSource::Dx12, d.frame};
            na::fg::OnEvaluate(l, fin);
        }
        if (dlss && record_nr) {
            na::nr::EvalInputs guides{};
            guides.depth = e.depth;
            guides.motion = e.motion;
            guides.render_w = e.render_w;
            guides.render_h = e.render_h;
            guides.out_w = e.out_w;
            guides.out_h = e.out_h;
            guides.mv_scale_x = e.mv_scale_x;
            guides.mv_scale_y = e.mv_scale_y;
            guides.depth_inverted = e.depth_inverted ? 1u : 0u;
            guides.reset = evaluation_reset ? 1u : 0u;
            guides.frame = {na::nr::FrameSource::Dx12, d.frame};
            na::nr::OnEvaluate(l, guides);
        }
        if (small_shifted) { add(b, g_small.jshift.Get(), NPSR, UAV); flush(l, b); }
        // Debug view (the tester 2026-11-04: the views showed nothing in render-small, where DLSS runs
        // here and the in-frame path that drew them no longer evaluates): replace the picture with
        // the motion/depth view, then skip sharpening and the HUD so the view is what you see.
        const int dv = dlss ? g_debug_view.load(std::memory_order_relaxed) : 0;
        bool debug_shown = false;
        if (dv >= 1 && dv <= 3) {
            b.push_back(uav_barrier(out));
            flush(l, b);
            debug_shown = debug_record(l, dv, out, of, ow, oh, rw, rh, kRing + si);
            if (debug_shown) b.push_back(uav_barrier(out));
        }
        add(b, g.motion.Get(), NPSR, UAV);
        if (dlss) g_small.applied_jitter_epoch = g_small.final_jitter.Epoch();
        if (dlss && debug_shown) {
            g.small_last = d.frame;
            g.small_ow = ow; g.small_oh = oh; g.small_rw = rw; g.small_rh = rh;
            flush(l, b);
        } else if (dlss) {
            g.small_last = d.frame;
            g.small_ow = ow; g.small_oh = oh; g.small_rw = rw; g.small_rh = rh;
            // After DLSS: sharpening on the picture, then the HUD from
            // NIS over it where the mask says HUD. The picture moves between `out` and `sharp`
            // (`cur`); it ends in `out`, UNORDERED_ACCESS, as DLSS left it.
            const uint32_t pct = na::settings::SharpenStrength(na::settings::Get().j2_sharpness.load(std::memory_order_relaxed));
            const bool have_sharp = (pct || hud_mask || hud_layer) && small_sharp_target(ow, oh, of);
            ID3D12Resource* sharp = g_small.sharp.Get();
            ID3D12Resource* cur = out;
            UINT out_state = UAV;
            if (pct && have_sharp) {
                b.push_back(uav_barrier(out));
                add(b, out, UAV, NPSR);
                out_state = NPSR;
                flush(l, b);
                if (sharpen_dispatch(l, out, sharp, ow, oh, pct, of, kRing + si, sharpen::ValuesOf(of, hdr))) {
                    b.push_back(uav_barrier(sharp));
                    cur = sharp;
                    ++g.stats.small_sharpened;
                }
            }
            if (hud_mask && have_sharp) {
                if (g_hud_nis.Dispatch(g_small.device.Get(), l, frame, ff, rw, rh, g_small.hudup.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT,
                                       ow, oh, false, static_cast<float>(hud_nis) / 100.f, si)) {
                    b.push_back(uav_barrier(g_small.hudup.Get()));
                    add(b, g_small.hudup.Get(), UAV, NPSR);
                    ID3D12Resource* dst = cur == out ? sharp : out;
                    if (cur == out) { b.push_back(uav_barrier(out)); add(b, out, out_state, NPSR); out_state = NPSR; }
                    else { add(b, sharp, UAV, NPSR); add(b, out, out_state, UAV); out_state = UAV; }
                    flush(l, b);
                    const uint32_t k[8] = {rw, rh, ow, oh, g_hud_view.load(std::memory_order_relaxed) ? 1u : 0u, 0, 0, 0};
                    ID3D12Resource* const srv[3] = {cur, g_small.hudup.Get(), g_small.mask.Get()};
                    const DXGI_FORMAT sf[3] = {of, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16_FLOAT};
                    ID3D12Resource* const uav[3] = {dst, nullptr, nullptr};
                    const DXGI_FORMAT uf[3] = {of, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
                    hud_pass(l, 2, si, srv, sf, uav, uf, k, (ow + 7) / 8, (oh + 7) / 8);
                    b.push_back(uav_barrier(dst));
                    add(b, g_small.hudup.Get(), NPSR, UAV);
                    if (cur == sharp) add(b, sharp, NPSR, UAV);
                    cur = dst;
                    ++g.stats.small_hud;
                }
            }
            if (hud_layer && have_sharp) {
                // The native HUD layers kept the interface out of DLSS: this is the picture without it (they check
                // themselves; nothing for the copy point's judge).
                if (fg_hudfree) copy_hudfree(cur, cur == out ? out_state : UAV);
                cur = layer_composite(l, si, cur, out, &out_state, of, ow, oh, layer, b);
                ++g.stats.small_hud_layer;
            }
            if (cur == sharp) { // the picture is in `sharp`: back into `out`
                constexpr UINT SRC = D3D12_RESOURCE_STATE_COPY_SOURCE, DST = D3D12_RESOURCE_STATE_COPY_DEST;
                add(b, sharp, UAV, SRC);
                add(b, out, out_state, DST);
                flush(l, b);
                l->CopyResource(out, sharp);
                add(b, sharp, SRC, UAV);
                out_state = DST;
            }
            add(b, out, out_state, UAV);
            if (use_live_hf) {
                // DLSS was given the picture without the interface: that is Frame Generation's, then the interface is laid
                // back over the full-size result from the drawn picture.
                copy_hudfree(out, UAV);
                b.push_back(uav_barrier(out));
                flush(l, b);
                if (g_small.paste.RecordScaled(l, out, frame, live_hf.Get(), rw, rh, ow, oh, of, si, paste_encoding)) ++g.stats.small_hud_layer;
                else {
                    fg_written = false;
                    small_stretch(l, frame, out, ow, oh, si);
                    na::present::UpscaleCompositionFailed();
                    small_note("Render-small: interface paste failed; retained the complete game picture.");
                }
            }
        } else {
            ++g.stats.small_dlss_failed;
            char why[128];
            std::snprintf(why, sizeof why, "Render-small: DLSS refused the frame (%s); stretched.",
                          na::dlss::GetStats().reason[0] ? na::dlss::GetStats().reason : "no reason given");
            small_note(why);
        }
        g.def.valid = false; // used (or refused) once
    } else if(!probe_replay) {
        small_note(!d.valid ? "Render-small: no depth and motion yet for this frame; stretched."
                   : d.frame + 1 != g.frame ? "Render-small: this frame's scene was not captured; stretched."
                   : (d.w != rw || d.h != rh) ? "Render-small: the scene is not the picture's size; stretched."
                   : g.queue.Get() != queue ? "Render-small: the scene was drawn on another queue; stretched."
                   : "Render-small: DLSS is not ready; stretched.");
    }
    if (hud_ran) add(b, g_small.mask.Get(), NPSR, UAV);
    if (unblend_ran) add(b, g_small.ublend.Get(), NPSR, UAV);
    if (read_live_hf) {
        if (g_small.split.WantsSample()) {
            flush(l, b);
            hud_measured = g_small.paste.MeasureCoverage(l, frame, live_hf.Get(), rw, rh, frame->GetDesc().Format, paste_encoding);
        }
        add(b, live_hf.Get(), NPSR, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    if (!dlss) {
        flush(l, b);
        small_stretch(l, separate_scene?layer.reconstruction->Scene():probe_replay?layer.picture->Scene():replay&&draw_picture?layer.picture->Input():unblended?unblended:frame, out, ow, oh, si);
        if (!probe_replay) {
            const auto written = uav_barrier(out);
            l->ResourceBarrier(1, &written);
            sharpen::RecordPicture(g_small.device.Get(), g_sharpen_stretched, l, out, hdr, si, kRing);
        }
        if(!probe_replay)g.small_last = 0; // discovery never changes reconstruction history
        if (hud_layer) { // the native HUD over the stretched scene, then back into `out`
            UINT out_state = UAV;
            layer_composite(l, si, out, out, &out_state, of, ow, oh, layer, b);
            constexpr UINT SRC = D3D12_RESOURCE_STATE_COPY_SOURCE, DST = D3D12_RESOURCE_STATE_COPY_DEST;
            ID3D12Resource* sharp = g_small.sharp.Get();
            add(b, sharp, UAV, SRC);
            add(b, out, out_state, DST);
            flush(l, b);
            l->CopyResource(out, sharp);
            add(b, sharp, SRC, UAV);
            add(b, out, DST, UAV);
            ++g.stats.small_hud_layer;
        }
    }
    if(dlss&&draw_picture&&!replay){
        flush(l,b);
        // Prepare may have kept part or all of the interface in DLSS's input.
        // The same GPU proof that chose that input qualifies the effects copy.
        const bool candidate = layer.clean_allowed && native_proof;
        if (layer.picture->Composite(l, out, candidate ? fg_hudfree : nullptr, native_proof)) {
            ++g.stats.small_hud_layer;
            fg_written = candidate;
        } else {
            // Never show the intermediate picture with its interface removed.
            g_small.hud_ticket[si] = {};
            fg_written = false;
            const auto ordered = uav_barrier(out);
            l->ResourceBarrier(1, &ordered);
            small_stretch(l, frame, out, ow, oh, si);
            na::present::UpscaleCompositionFailed();
            small_note("Render-small: the native interface could not be restored; retained the complete game picture.");
        }
    }
    if(!dlss)g_small.hud_ticket[si]={};
    if(replay&&draw_picture){flush(l,b);(separate_scene?layer.reconstruction:layer.picture)->SeedNativeAlpha(l,out);}
    if(separate_scene&&layer.ui_output&&!layer.picture->SeedNativeScene(l,layer.ui_output,layer.ui_view)){
        close_list();++g.stats.small_failed;small_note("Native HUD background could not be seeded.");return false;
    }
    // The jitter witness compares the next frame with this one.
    if (dlss && g.jitter_on && !g.jitter_unseen && witness_targets(frame, rw, rh)) {
        constexpr UINT SRC = D3D12_RESOURCE_STATE_COPY_SOURCE, DST = D3D12_RESOURCE_STATE_COPY_DEST;
        add(b, frame, NPSR, SRC);
        add(b, g_small.wprev.Get(), NPSR, DST);
        flush(l, b);
        l->CopyResource(g_small.wprev.Get(), frame);
        add(b, frame, SRC, NPSR);
        add(b, g_small.wprev.Get(), DST, NPSR);
        g_small.wprev_valid = true;
        g_small.wprev_frame = g.small_last;
        g_small.wjx = g_small.last_jx; g_small.wjy = g_small.last_jy;
    } else g_small.wprev_valid = false;
    // The HUD passes compare with this frame next time.
    if (hud_want) {
        constexpr UINT SRC = D3D12_RESOURCE_STATE_COPY_SOURCE, DST = D3D12_RESOURCE_STATE_COPY_DEST;
        add(b, frame, NPSR, SRC);
        add(b, g_small.prev.Get(), NPSR, DST);
        flush(l, b);
        l->CopyResource(g_small.prev.Get(), frame);
        add(b, frame, SRC, NPSR);
        add(b, g_small.prev.Get(), DST, NPSR);
        g_small.prev_valid = true;
    } else if (!can_dlss || hud_nis == 0 || !g_hud_mask_on.load(std::memory_order_relaxed)) {
        g_small.prev_valid = false; // a gap: the next comparison would be against an old frame
        // The learned map is kept: the HUD is still where it was (it is cleared on a new size).
    }
    // Evidence capture (F8 / "Capture"): render-small had none, so a flicker in the upscaled
    // picture could not be measured. Colour = DLSS's
    // input (the proxy, scene only), output = the final picture with the native HUD on it.
    uint32_t capture = 0;
    if (!probe_replay&&(dlss||replay) && (na::capture::j2::Armed()||replay)) {
        b.push_back(uav_barrier(out));
        flush(l, b);
        na::capture::j2::Planes cp;
        cp.color = separate_scene?layer.reconstruction->Scene():draw_picture?layer.picture->Input():frame; // actual NGX input, NPSR
        cp.depth = g.depth32.Get();        // NPSR
        cp.motion = g.motion.Get();        cp.motion_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        cp.output = out;                   // UAV
        na::capture::j2::Identity ci;
        ci.present_ordinal = g.frame;
        ci.submission = g.stats.submissions;
        ci.view_id = static_cast<uint32_t>(kSmallViewId);
        ci.route = static_cast<uint32_t>(na::j2::Route::Between);
        ci.width = rw;
        ci.height = rh;
        ci.color_format = static_cast<uint32_t>(cp.color->GetDesc().Format);
        ci.jitter_x = declared.x;
        ci.jitter_y = declared.y;
        ci.raster_jitter_x = d.jx; ci.raster_jitter_y = d.jy;
        ci.jitter_convention = static_cast<uint32_t>(g_small.final_jitter.Get());
        ci.jitter_epoch = g_small.final_jitter.Epoch();
        ci.reset = evaluation_reset ? 1u : 0u;
        ci.preset = small_preset;
        ci.sharpness = na::settings::Get().j2_sharpness.load(std::memory_order_relaxed);
        // 2026-11-04: this evaluation's output IS the presented picture (no overlay pairing),
        // plus the camera the motion shader used and the planes behind each motion vector.
        ci.owns_present = true;
        ci.inputs_frame = d.frame;
        ci.camera_valid = d.camera_valid;
        for (int i = 0; i < 16; ++i) { ci.vp_cur[i] = d.vp_cur[i]; ci.vp_prev[i] = d.vp_prev[i]; ci.inv_vp_cur[i] = d.inv_cur[i]; }
        for (int i = 0; i < 3; ++i) ci.eye[i] = d.eye[i];
        ci.camera_source = d.camera_source; ci.camera_age = d.camera_age;
        ci.camera_offset = g.camera_offset; ci.camera_param = g.camera_param;
        ci.selection_version = d.selection_version;
        ci.tracker_restart = d.tracker_restart ? 1u : 0u; ci.cut_reason = d.cut_reason;
        ci.camera_cut = d.reset ? 1u : 0u;
        ci.depth_reversed = d.reversed ? 1u : 0u;
        ci.flow_ran = d.flow_ran ? 1u : 0u;
        ci.motion_origin = d.motion_origin;
        ci.flow_jitter_x=d.flow_jitter_x;ci.flow_jitter_y=d.flow_jitter_y;
        ci.flow_jitter_convention=d.flow_jitter_convention;ci.flow_jitter_epoch=d.flow_jitter_epoch;
        ci.flow_loosen = na::settings::kObjectFlowLoosen;
        uint64_t sel_d = 0, sel_c = 0;
        na::observe::GetLiveSelection(&sel_d, &sel_c);
        ci.view_depth = sel_d; ci.view_color = sel_c;
        auto extra = [&](const char* name, ID3D12Resource* r, D3D12_RESOURCE_STATES st) {
            if (r && cp.extra_count < na::capture::j2::kMaxExtra) cp.extra[cp.extra_count++] = {name, r, st};
        };
        extra("provenance", g.provenance.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        extra("scene_color", d.scene_color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (d.flow_ran) {
            extra("flow_residual", d.flow_residual, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            extra("flow_valid", d.flow_valid, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            extra("flow_mask", d.flow_mask, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        if (layer_frame) {
            extra("hud_n0", layer.n0, D3D12_RESOURCE_STATE_RENDER_TARGET);
            extra("hud_n1", layer.n1, D3D12_RESOURCE_STATE_RENDER_TARGET);
            // Un-blend evidence: the UI replayed over black / grey at render size (with the
            // back buffer, P = L0 + m*S can be checked offline pixel by pixel).
            if (layer.unblend) { extra("hud_l0", layer.l0, D3D12_RESOURCE_STATE_RENDER_TARGET); extra("hud_l1", layer.l1, D3D12_RESOURCE_STATE_RENDER_TARGET); }
            if(draw_picture){extra("hud_scene",layer.picture->Scene(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);extra("hud_full",layer.picture->Full(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                if(!separate_scene)extra("hud_draw_mask",layer.picture->Mask(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);}
        }
        if(layer.probe){extra("hud_probe_candidate",layer.probe->Full(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            ci.hud_probe_source=layer.probe_source;ci.hud_probe_generation=layer.probe_generation;}
        ci.evaluation_succeeded=dlss;
        if(replay&&layer.recording_identity)*layer.recording_identity=ci;
        if(!replay)capture = na::capture::j2::RecordEvaluation(l, cp, ci);
    }
    b.push_back(uav_barrier(out));
    add(b, frame, NPSR, PRESENT);
    add(b, out, UAV, PRESENT);
    flush(l, b);
    if (!close_list()) {
        na::capture::j2::Discard(capture, false);
        // The list may hold transitions already recorded: never submit it. The presenter
        // keeps its old picture; the frame/out states are unchanged because nothing ran.
        ++g.stats.small_failed;
        small_note("Render-small: its upscale list was rejected.");
        g.latched = true;
        note_retryable_latch("the render-small upscale list was rejected");
        return false;
    }
    ID3D12CommandList* lists[] = {l,replay};const UINT count=replay?2u:1u;
    if (dlss) na::dlss::BeforeExecute(queue, count, lists);
    if(!na::gpu::SubmitMixed(queue,count,lists,g_small.owned_recording?g_small.owned.get():nullptr,forward)){
        na::capture::j2::Discard(capture,false);++g.stats.small_failed;return false;
    } // native HUD stays before this frame's completion fence
    if (dlss) {
        na::dlss::OnExecuted(queue, count, lists);
        g.small_jitter_history = jitter_history;
    }
    if (capture) na::capture::j2::Submitted(capture, queue, g.stats.submissions);
    g_small.value[si] = g_small.next++;
    queue->Signal(g_small.fence.Get(), g_small.value[si]);
    g_small.slot = (si + 1) % kRing;
    g_small.keep_hudfree[si] = read_live_hf ? live_hf : nullptr;
    if (hud_measured) g_small.split.Submitted(g_small.value[si], live_hf.Get(), paste_encoding, hud_epoch);
    if (dlss && fg_written) na::present::UpscaleHudFreeWritten();
    if (dlss && !replay && (use_live_hf || hud_layer || draw_picture)) na::present::UpscaleHudFreeSeen();
    if (!dlss && !replay) na::present::UpscaleMissed(); // stretched: the presenter may show the last picture instead
    if(probe_replay)return true; // not a presented scene, capture gap, camera cut or history event
    {   // Every frame, cheap (CPU): the capture's frames.csv shows the frames around a stretch/reset.
        na::capture::j2::FrameNote fnote;
        fnote.frame = g.frame;
        fnote.dlss = dlss ? 1u : 0u;
        fnote.reset = dlss && evaluation_reset ? 1u : 0u;
        fnote.jitter_x = declared.x; fnote.jitter_y = declared.y;
        na::observe::GetLiveSelection(&fnote.selection_depth, &fnote.selection_color);
        fnote.selection_version = na::observe::LiveSelectionVersion();
        fnote.camera_source = d.camera_source; fnote.camera_age = d.camera_age;
        for (int i = 0; i < 3; ++i) fnote.eye[i] = d.eye[i];
        strncpy_s(fnote.why, dlss ? "" : g.stats.small_note, _TRUNCATE);
        na::capture::j2::NoteFrame(fnote);
        // Automatic captures (test packages, [j2] capture_auto): the first stretched frame of a
        // burst, a history reset, a fast camera turn, and otherwise periodically (cooldown).
        const bool was_stretching = g_small_stretch_streak.load(std::memory_order_relaxed) != 0;
        if (!dlss && !was_stretching) na::capture::j2::Trigger("stretch", 24);
        else if (fnote.reset && g.small_last != 0) na::capture::j2::Trigger("reset", 24);
        else if (dlss && g.def_prev_forward_ok) {
            double dot = 0;
            for (int i = 0; i < 3; ++i) dot += d.forward[i] * g.def_prev_forward[i];
            if (std::acos((std::max)(-1.0, (std::min)(1.0, dot))) > 0.02) na::capture::j2::Trigger("camera_turn", 24);
            else na::capture::j2::Trigger("periodic", 24);
        }
        g.def_prev_forward = d.forward; g.def_prev_forward_ok = dlss;
    }
    if (dlss) { ++g.stats.small_dlss; if (g.stats.small_note[0] && std::strstr(g.stats.small_note, "stretched")) g.stats.small_note[0] = 0; }
    else ++g.stats.small_stretched;
    g_small_stretch_streak.store(dlss ? 0u : g_small_stretch_streak.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
    return true;
}

bool PresentUpscale(ID3D12CommandQueue* queue,ID3D12Resource* frame,uint32_t rw,uint32_t rh,
                    ID3D12Resource* out,uint32_t ow,uint32_t oh,bool hdr,void*)
{return present_upscale(queue,frame,rw,rh,out,ow,oh,hdr,nullptr,nullptr);}
bool PreHudUpscale(ID3D12CommandQueue* queue,ID3D12Resource* frame,uint32_t rw,uint32_t rh,
                   ID3D12Resource* out,uint32_t ow,uint32_t oh,const native_hud::Layer& layer,ID3D12CommandList* replay)
{return present_upscale(queue,frame,rw,rh,out,ow,oh,is_float_color(frame->GetDesc().Format),&layer,replay);}

void InstallScreenDiscovery();

void SetEnabled(bool on)
{
    na::settings::ConfigureReferee(on, referee::gpu::Supported());
    g.enabled.store(on);
    g.configured.store(on);
    referee::route_a::SetAddedRouteOwns(on);
    if (on) {
        na::observe::SetTableBindCallback(&on_table_bind);
        if (native_discovery_enabled() && !g_screen_discovery_installed.load()) InstallScreenDiscovery();
    }
    na::observe::SetEntryCallback(on?&on_entry:nullptr);
}
void EnableRelativeSceneCamera(bool on) { g.wwii_scene_camera.store(on, std::memory_order_relaxed); }
bool Enabled() { return na::settings::EffectsReady() && g.enabled.load(); }
PhysicalReport::~PhysicalReport()
{
    if (!armed) return;
    if (result == PhysicalOutcome::Evaluated) ++g.stats.physical_evaluated;
    else if (result == PhysicalOutcome::Unavailable) ++g.stats.physical_unavailable;
    else ++g.stats.physical_failed;
    if (p.outcome) p.outcome(p.ctx, generation, result, why[0] ? why : "J2 could not evaluate this frame (see its status)");
}
void SetPhysicalInputProvider(const PhysicalInputProvider& p) { std::lock_guard<std::mutex> lk(g_up_m); g_phys = p; }
void SetUpscaleTarget(const UpscaleTarget& t) { std::lock_guard<std::mutex> lk(g_up_m); g_up = t; }
UpscaleTarget GetUpscaleTarget() { std::lock_guard<std::mutex> lk(g_up_m); return g_up; }
void InstallScreenDiscovery() {
    na::observe::SetOperationSnapshots(true);
    na::observe::SetRasterStateTracking(true);
    na::observe::SetTextureTraceListener(trace_texture);
    na::observe::SetShaderOperationHook(na::observe::ShaderLane::Reconstruction, std::make_shared<NativeScaleHook>());
    g_screen_discovery_installed.store(true, std::memory_order_release);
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
// One present's bookkeeping of the HUD-free picture: shown pictures, frames without HUD or final draw, relearning, and textures
// whose lists have long finished. Called at every present, with or without the screen discovery. True while a learned variant stays in use.
bool live_hud_frame(ID3D12Resource* frame)
{
    bool live_keep=frame&&live_fg_on()&&live_variant_active();
    if(live_keep){ // live Frame Generation: shown pictures, frames without HUD or final draw, relearning
        uint64_t copies=0;
        if(g_live_snapshot_k.load(std::memory_order_acquire)>=0){std::lock_guard<std::mutex> hud_lock(g_live_hud.m);copies=g_live_hud.snapshots;}
        else{std::lock_guard<std::mutex> sheet_lock(g_hud_sheet.m);copies=g_hud_sheet.grabs;}
        if(live_hud_present(frame?uint64_t(na::observe::IdOf(frame)):0,copies)){
            live_keep=false; // the stage-3 clean-up below forgets the sheet; the next present traces a frame again
            std::lock_guard<std::mutex> sheet_lock(g_hud_sheet.m);
            if(g_hud_sheet.refused&&g_hud_sheet.copy){ // a changed sheet: the old copy may still be read by lists in flight
                uint64_t now=0;{std::lock_guard<std::mutex> hud_lock(g_live_hud.m);now=g_live_hud.presents;}
                g_hud_sheet.retired.push_back({g_hud_sheet.copy,now+16});g_hud_sheet.copy.Reset();
            }
            g_hud_sheet.refused=false;g_hud_sheet.list_id=g_hud_sheet.recording=0;
        }
    }else{
        std::lock_guard<std::mutex> hud_lock(g_live_hud.m);++g_live_hud.presents;
        g_live_hud.retry.Observe(na::present::HudGameplayRequested(),g_live_hud.learn_after); // play begins: look at once
    }
    {   // replaced sheet copies whose lists have long finished
        uint64_t now=0;{std::lock_guard<std::mutex> hud_lock(g_live_hud.m);now=g_live_hud.presents;}
        std::lock_guard<std::mutex> sheet_lock(g_hud_sheet.m);
        for(size_t i=0;i<g_hud_sheet.retired.size();)if(g_hud_sheet.retired[i].second<=now)g_hud_sheet.retired.erase(g_hud_sheet.retired.begin()+std::ptrdiff_t(i));else ++i;
    }
    return live_keep;
}
// Finds the interface in the frame just traced (g_trace.frame, complete; caller holds g_trace.m) and takes a variant, or
// says why none fits and when it looks again. True when a sheet variant was taken; the caller then sets the sheet's id.
bool live_hud_learn(uint64_t shown, const NativeExtent& shown_size)
{
    bool live_found=false;
    na::fglive::Sheet learned;na::fglive::Snapshot snap;
    bool allow_sheet;
    { std::lock_guard<std::mutex> hud_lock(g_live_hud.m); allow_sheet = g_live_hud.cover_barred_until.Over(g_live_hud.presents, GetTickCount64()); }
    const auto variant=na::fglive::ChooseHudVariant(g_trace.frame,shown,shown_size.ow,shown_size.oh,&learned,&snap,allow_sheet);
    bool late=variant==na::fglive::HudVariant::SheetAfterScene; // the sheet also carries the scene
    const char* late_why=nullptr;
    if(late&&!learned.edge_visible){late=false;late_why="a copy or compute pass fills the picture right before its interface draws, after earlier interface-like draws in the same command list";}
    if(!allow_sheet)late_why="the sheet did not separate the interface on screen; looked for again later";
    live_found=variant==na::fglive::HudVariant::SheetRedraw||late;
    // The proof of the sheet's state at the final draw needs the HUD run and the final draw in
    // one recording (core/live_frame_gen.hpp ResolveSheetState): the shape must show it.
    const char* same_list_why=nullptr;
    if(live_found){
        const auto& fin=g_trace.frame[learned.final_op];
        for(size_t i=learned.final_op;i-->0;){
            const auto& op=g_trace.frame[i];
            if(op.out.empty()||op.out[0].id!=learned.sheet)continue;
            if(op.list!=fin.list||op.recording!=fin.recording)same_list_why="the HUD is drawn in another command list than the final draw (not supported: its state there cannot be proven)";
            break;
        }
        if(same_list_why){if(late)late_why=same_list_why;live_found=false;late=false;}
    }
    // hudfree/snapshot-before-interface when the frame has no separate sheet (or its sheet's state cannot be proven) but
    // draws its interface straight onto the shown picture.
    if(!live_found&&snap.verdict!=na::fglive::SnapshotVerdict::Found&&variant!=na::fglive::HudVariant::Snapshot)
        snap=na::fglive::LearnSnapshot(g_trace.frame,shown);
    const bool snapshot=!live_found&&snap.verdict==na::fglive::SnapshotVerdict::Found;
    std::lock_guard<std::mutex> hud_lock(g_live_hud.m);
    ++g_live_hud.learn_attempts;
    if(!live_found&&!snapshot&&(g_live_hud.learn_attempts<=3||g_live_hud.learn_attempts%10==0)){ // the shape that fitted no variant, in full (as native11/hud_free.cpp)
        char shape[300];
        na::fglive::ShapeSheet(g_trace.frame,learned,shown,shape,sizeof shape);
        char* order=std::strstr(shape," order{"); // two lines: the event log cuts long ones
        if(order)*order++=0;
        na::eventlog::Emit("hud_shape","attempt=%llu sheet_verdict=%d snapshot_verdict=%d %s",(unsigned long long)g_live_hud.learn_attempts,int(learned.verdict),int(snap.verdict),shape);
        if(order)na::eventlog::Emit("hud_shape","attempt=%llu %s",(unsigned long long)g_live_hud.learn_attempts,order);
        na::fglive::ShapeTail(g_trace.frame,shown,learned.sheet,9,shape,sizeof shape);
        na::eventlog::Emit("hud_shape","attempt=%llu shown=%ux%u last_writes: %s",(unsigned long long)g_live_hud.learn_attempts,shown_size.ow,shown_size.oh,shape);
    }
    g_live_hud.variant=static_cast<uint32_t>(live_found?(late?na::fglive::HudVariant::SheetAfterScene:na::fglive::HudVariant::SheetRedraw):snapshot?na::fglive::HudVariant::Snapshot:na::fglive::HudVariant::None);
    g_live_snapshot_k.store(snapshot?int64_t(snap.draws_before):-1,std::memory_order_release);
    if(snapshot){
        for(auto& c:g_live_hud.counts)c={};
        g_live_hud.retry.Reset(); na::present::NoteHudRelearn();
        g_live_hud.learned=1u;g_live_hud.sheet=0;g_live_hud.run=snap.run;
        g_live_hud.shown[0]=shown;g_live_hud.shown[1]=g_live_hud.shown[2]=0;
        snprintf(g_live_hud.verdict,sizeof g_live_hud.verdict,"%s (sheet: %s)",na::fglive::SnapshotWhy(snap.verdict),
                 same_list_why?same_list_why:na::fglive::SheetWhy(learned.verdict));
        snprintf(g_live_hud.method,sizeof g_live_hud.method,"%s",na::fglive::HudVariantName(na::fglive::HudVariant::Snapshot));
        na::eventlog::Emit("fg_hud","learn attempt %llu: variant hudfree/snapshot-before-interface, run=%u first_interface_op=%zu copy at draw %u into the shown picture of its recording; why not T2: %s",
            (unsigned long long)g_live_hud.learn_attempts,snap.run,snap.first_hud_op,snap.draws_before,
            same_list_why?same_list_why:na::fglive::SheetWhy(learned.verdict));
    }else{
    g_live_hud.learned=live_found?1u:0u;g_live_hud.sheet=learned.sheet;g_live_hud.run=learned.run;
    snprintf(g_live_hud.verdict,sizeof g_live_hud.verdict,"%s%s",live_found?"":"No generated pictures: the HUD could not be separated (",same_list_why?same_list_why:
             na::fglive::SheetWhy(learned.verdict));
    if(!live_found){
        const size_t n=strlen(g_live_hud.verdict);
        if(n+1<sizeof g_live_hud.verdict){g_live_hud.verdict[n]=')';g_live_hud.verdict[n+1]=0;}
        if (!g_live_hud.cover_barred_until.Over(g_live_hud.presents, GetTickCount64())) {
            g_live_hud.retry.Reset();
            g_live_hud.learn_after.Set(g_live_hud.presents, 600, GetTickCount64());
        } else g_live_hud.learn_after.Set(g_live_hud.presents, g_live_hud.retry.Next(), GetTickCount64());
        snprintf(g_live_hud.method,sizeof g_live_hud.method,"none: HUD not separable, real frames only");
    }else{
        g_live_hud.shown[0]=shown;g_live_hud.shown[1]=g_live_hud.shown[2]=0;
        snprintf(g_live_hud.method,sizeof g_live_hud.method,"%s",na::fglive::HudVariantName(late?na::fglive::HudVariant::SheetAfterScene:na::fglive::HudVariant::SheetRedraw));
        g_live_hud.retry.Reset(); na::present::NoteHudRelearn();
        const bool same=g_live_hud.known_run&&learned.run+4>=g_live_hud.known_run&&learned.run<=g_live_hud.known_run+4;
        na::referee_ledger::EndHudSearch(g_live_hud.split, true);
        g_live_hud.split.Start(learned.run,same?g_live_hud.known_skip:0,na::fglive::CoverLimit(.25f,na::referee::belief::InterfaceShare()));
        g_live_hud.researches=0;
        g_live_hud.cover.Reset();
        g_hud_sheet_skip.store(g_live_hud.split.skip,std::memory_order_release);
        if(late)snprintf(g_live_hud.verdict,sizeof g_live_hud.verdict,"%s (%u interface draws)",na::fglive::SheetAfterSceneWhy(learned),learned.run);
    }
    if(!live_found){ // every variant's reason in the verdict
        const size_t n=strlen(g_live_hud.verdict);
        snprintf(g_live_hud.verdict+n,sizeof g_live_hud.verdict-n,"; interface on the shown picture: %s; over the scene: %s",na::fglive::SnapshotWhy(snap.verdict),
                 late_why?late_why:na::fglive::SheetAfterSceneWhy(learned));
    }
    na::eventlog::Emit("fg_hud","learn attempt %llu: %s sheet=#%llu run=%u other=%u other_in_run=%u run_start=%zu final_op=%zu -> %s",
        (unsigned long long)g_live_hud.learn_attempts,live_found?(late?"variant hudfree/sheet-after-scene":"variant hudfree/sheet-redraw"):"no variant",(unsigned long long)learned.sheet,learned.run,learned.other,
        learned.other_after,learned.run_start,learned.final_op,g_live_hud.verdict);
    }
    return live_found;
}
void NativeTracePresent(ID3D12CommandQueue* queue, ID3D12Resource* frame, bool sdr_present, uint64_t ordinal, const void* source) {
    try{
        const bool reduced = g_native_reduced.load(std::memory_order_relaxed);
        bool native = false, submitted = false;
        uint64_t depth = 0, color = 0;
        NativeExtent picture{};
        if (!reduced && frame && ordinal && source && native_discovery_enabled()) {
            {
                std::lock_guard<std::mutex> state_lock(g.m);
                if (queue != g.queue.Get() || ordinal + 1 != g.frame) return;
                native = !g.latched && g.router.Current().route != na::j2::Route::Interceptor;
                submitted = g.submitted_frame == ordinal;
            }
            if (native) {
                bool requires_screen = false;
                na::observe::GetScreenSelection(&depth, &color, &requires_screen);
                const auto d = frame->GetDesc();
                picture = {uint32_t(d.Width), d.Height, uint32_t(d.Width), d.Height};
                native = color && depth && picture.ow && picture.oh;
                if (native && requires_screen) {
                    ComPtr<ID3D12Resource> input;
                    input.Attach(na::observe::AcquireResource(color));
                    const auto view = input ? input->GetDesc() : D3D12_RESOURCE_DESC{};
                    native = view.Width <= picture.ow &&
                        presentation::CenteredNativeRegion(uint32_t(view.Width), view.Height, picture.ow, picture.oh);
                    picture.rw = uint32_t(view.Width);
                    picture.rh = view.Height;
                }
            }
        }
        // Install before the first discovery window. A persisted setting also
        // starts observation at boot, before the game's early descriptors exist.
        if (native && !g_screen_discovery_installed.load(std::memory_order_acquire)) InstallScreenDiscovery();
        // A capture's frame record needs the same hooks for its few frames (below); installed here, outside the trace lock.
        // Live Frame Generation learns the HUD sheet the same way, from one traced frame, and keeps
        // copying it (and running the final draw again) every frame while it is on.
        bool live_learn = false;
        if (!reduced && frame && live_fg_on() && !live_variant_active()) {
            std::lock_guard<std::mutex> hud_lock(g_live_hud.m);
            live_learn = g_live_hud.learn_after.Over(g_live_hud.presents, GetTickCount64());
        }
        if (!reduced && !native && frame && !g_record_stage && ((!g_record_done && na::capture::j2::Armed()) || live_learn) &&
            !g_screen_discovery_installed.load(std::memory_order_acquire)) { InstallScreenDiscovery(); g_record_owns_hooks = true; }
        std::lock_guard<std::mutex> lock(g_trace.m);
        if (g_trace.native_resolution != native || (native &&
            (g_trace.discovery_color != color || g_trace.discovery_depth != depth ||
             g_trace.discovery_extent.ow != picture.ow || g_trace.discovery_extent.oh != picture.oh ||
             g_trace.discovery_extent.rw != picture.rw || g_trace.discovery_extent.rh != picture.rh ||
             g_trace.discovery_queue != queue || g_trace.discovery_source != source))) {
            if (g_trace.learned.screen_region())
                na::observe::SetScreenSelectionProven(g_trace.learned.native_depth, g_trace.learned.scene, false);
            g_trace.native_resolution = native;
            g_trace.discovery_color = color;
            g_trace.discovery_depth = depth;
            g_trace.discovery_extent = picture;
            g_trace.discovery_queue = native ? queue : nullptr;
            g_trace.discovery_source = native ? source : nullptr;
            g_trace.previous = {}; g_trace.learned = {}; g_trace.learned_inputs.clear(); g_trace.learned_pso.store(0);
            g_trace.ClearLighting();
            g_trace.provisional = {}; g_trace.provisional_pso.store(0); g_trace.refuted.clear();
            g_trace.armed.store(false);
            g_trace.presents = g_trace.armed_at = 0;
            g_trace.discovery_misses = 0;
            std::lock_guard<std::mutex> probe_lock(g_probe.m);
            if (g_probe.target.native_depth) {
                ++g_probe.sessions; // prior readbacks may still retire, but cannot vote here
                g_probe.verify = false;
                g_probe.remaining = 0;
                g_probe.outcome = 0;
                g_probe.target = {};
                g_probe.marks.clear();
                g_probe.seq.clear();
            }
        }
        if (native && g_trace.learned.pso) {
            g_trace.discovery_misses = submitted ? 0 : g_trace.discovery_misses + 1;
            if (g_trace.discovery_misses >= 16) {
                if (g_trace.learned.screen_region())
                    na::observe::SetScreenSelectionProven(g_trace.learned.native_depth, g_trace.learned.scene, false);
                g_trace.learned = {};
                g_trace.learned_pso.store(0, std::memory_order_release);
                g_trace.refuted.clear();
                g_trace.discovery_misses = 0;
            }
        }
        g_native_discovery.store(native, std::memory_order_relaxed);
        if(!reduced && !native){
            // One traced frame per armed capture (F8), written and never analysed: every op in
            // submission order with its targets, so the record shows what the game draws after
            // our point (its finishing passes, its HUD, the last copy to the screen). The hooks
            // it needs are on for those frames only.
            const bool capture_armed=frame&&na::capture::j2::Armed();
            const bool live_keep=live_hud_frame(frame);
            if(!capture_armed&&!g_record_stage&&!live_learn)g_record_done=false;
            if(g_record_stage==3){ // the record is written; the sheet is copied each frame until the capture ends
                g_hud_sheet_taken.store(false,std::memory_order_release);
                if(capture_armed||live_keep)return;
                g_hud_sheet_id.store(0,std::memory_order_release);
                g_live_snapshot_k.store(-1,std::memory_order_release);
                if(g_record_owns_hooks){
                    na::observe::SetOperationSnapshots(false);na::observe::SetRasterStateTracking(false);
                    g_screen_discovery_installed.store(false,std::memory_order_release);g_record_owns_hooks=false;
                }
                g_record_stage=0;
                return;
            }
            if(g_record_stage||(capture_armed&&!g_record_done)||live_learn){
                const uint64_t shown=frame?uint64_t(na::observe::IdOf(frame)):0;
                if(shown&&!trace_is_presented(shown)){
                    g_trace.presented_ids[2].store(g_trace.presented_ids[1].load());
                    g_trace.presented_ids[1].store(g_trace.presented_ids[0].load());
                    g_trace.presented_ids[0].store(shown);
                }
                if(!g_record_stage){
                    g_trace.recs.clear();g_trace.frame.clear();g_trace.frames=0;g_trace.untraced=g_trace.traced_lists=0;g_trace.ops=0;g_trace.untraced_lists.clear();
                    g_trace.late_ops=g_trace.late_tabled=0;
                    g_capture_frame_record.store(true,std::memory_order_release);g_trace.armed.store(true);
                    g_record_stage=1;g_record_done=true;
                    return;
                }
                if(g_record_stage==1){ // this frame holds lists recorded before the hooks were on: start over
                    g_trace.frame.clear();g_trace.untraced=g_trace.traced_lists=0;g_trace.untraced_lists.clear();g_trace.late_ops=g_trace.late_tabled=0;
                    g_record_stage=2;return;
                }
                NativeExtent shown_size{};
                if(frame){const auto d=frame->GetDesc();shown_size={uint32_t(d.Width),d.Height,uint32_t(d.Width),d.Height};}
                trace_dump_frame(queue,shown,shown_size,ordinal);
                // The HUD sheet: walking back from the one write to the shown buffer, the output-size
                // target of the blended, depth-less draws right before it, when it is not the shown
                // buffer itself and nothing but that run wrote it in the frame.
                uint64_t sheet=0;uint32_t run=0,other=0;
                {
                    const auto& ops=g_trace.frame;size_t last=ops.size();
                    for(size_t i=ops.size();i-->0;){
                        bool hit=false;for(const auto& o:ops[i].out)if(o.id==shown)hit=true;
                        if(hit){last=i;break;}
                    }
                    for(size_t i=last;i<ops.size()&&i-->0;){
                        const auto& op=ops[i];
                        if(op.compute||op.transfer||op.out.empty())continue;
                        const auto& o=op.out[0];
                        if(!sheet){
                            if(!op.blend||op.depth||o.id==shown||o.w!=shown_size.ow||o.h!=shown_size.oh)break;
                            sheet=o.id;run=1;continue;
                        }
                        if(o.id==sheet&&op.blend&&!op.depth){++run;continue;}
                        break;
                    }
                    if(sheet)for(const auto& op:ops)for(const auto& o:op.out)if(o.id==sheet&&!(op.blend&&!op.depth))++other;
                }
                na::eventlog::Emit("hud_sheet","frame=%llu sheet=#%llu run=%u other_writes=%u -> %s",(unsigned long long)ordinal,(unsigned long long)sheet,run,other,
                    !sheet?"no sheet: the write to the shown buffer is not preceded by blended draws into another output-size target":
                    run<4?"not taken: fewer than 4 draws in the run":"copied at its first draw of each frame while the capture runs (hud_sheet_before_prev)");
                // Live Frame Generation: the same frame, judged by the shape rule (core/live_frame_gen.hpp),
                // which also needs the write to the shown picture to be a draw that can be run again.
                bool live_found=false;
                if(live_fg_on())live_found=live_hud_learn(shown,shown_size);
                g_trace.armed.store(false);g_capture_frame_record.store(false,std::memory_order_release);
                g_trace.recs.clear();g_trace.frame.clear();
                g_hud_sheet_taken.store(false,std::memory_order_release);
                g_hud_sheet_search.store(live_found,std::memory_order_release);
                g_hud_sheet_id.store(live_found||(capture_armed&&sheet&&run>=4)?sheet:0,std::memory_order_release);
                g_record_stage=3;
                return;
            }
            if(g_trace.armed.load()){g_trace.armed.store(false);g_trace.recs.clear();g_trace.frame.clear();}
            g_trace.previous={};g_trace.learned={};g_trace.learned_inputs.clear();g_trace.learned_pso.store(0);
            if (g_trace.find_lighting || g_trace.lighting_pso.load(std::memory_order_relaxed)) g_trace.ClearLighting();
            g_trace.presents=g_trace.armed_at=0;
            g_trace.refresh_at=0;g_trace.refresh_requested.store(false,std::memory_order_relaxed);
            return;
        }
        if (native) {
            // The screen discovery traces frames of its own, so the interface search shares its hooks and its traced
            // frame. (It used to stop here: a game whose picture the discovery keeps looking for all through play
            // could never have its interface found, and Frame Generation never made a picture.)
            g_record_owns_hooks = false; // the discovery needs the hooks too
            if (g_record_stage == 1 || g_record_stage == 2) { // begun before the discovery came on; that trace is gone
                g_record_stage = 0;
                g_capture_frame_record.store(false, std::memory_order_release);
            }
            g_hud_sheet_taken.store(false, std::memory_order_release);
            if (!live_hud_frame(frame)) {
                g_hud_sheet_id.store(0, std::memory_order_release);
                g_live_snapshot_k.store(-1, std::memory_order_release);
                g_record_stage = 0;
            }
        }
        ++g_trace.presents;
        if (g_trace.find_lighting && g_trace.presents - g_trace.lighting_search_at > 480) {
            g_trace.find_lighting = false;
            if (g_trace.provisional.light_peer) {
                g_trace.provisional = {};
                g_trace.provisional_pso.store(0, std::memory_order_release);
            }
        }
        NativeExtent extent;
        { std::lock_guard<std::mutex> size_lock(g_up_m); extent=g_native_extent; }
        if (native) extent = picture;
        if (g_trace.learned.pso && (g_trace.learned.rw!=extent.rw || g_trace.learned.rh!=extent.rh ||
                                   g_trace.learned.ow!=extent.ow || g_trace.learned.oh!=extent.oh)) {
            // A live mode change invalidates image identities immediately. Do
            // not wait the 900-present maintenance interval with the old size.
            g_trace.previous={};g_trace.learned={};g_trace.learned_inputs.clear();g_trace.learned_pso.store(0);
            g_trace.ClearLighting();
            g_trace.provisional={};g_trace.provisional_pso.store(0);g_trace.refuted.clear();
            g_trace.armed.store(false);g_trace.armed_at=g_trace.presents>30?g_trace.presents-30:0;
        }
        if(const uint64_t id=frame?uint64_t(na::observe::IdOf(frame)):0;id&&!trace_is_presented(id)){
            g_trace.presented_ids[2].store(g_trace.presented_ids[1].load());
            g_trace.presented_ids[1].store(g_trace.presented_ids[0].load());
            g_trace.presented_ids[0].store(id);
        }
        const uint64_t taa_now = taa12_present();
        if (g_trace.taa_only && taa12_off()) { // DLAA was switched off in the middle of one
            g_trace.taa_only=false;g_trace.armed.store(false);g_trace.recs.clear();g_trace.frame.clear();
        }
        // A window of the TAA observer: armed like any trace, kept armed for its consecutive frames.
        const auto taa_arm = [&] {
            g_trace.taa_only=true;g_trace.hud_only=false;
            g_trace.taa_window.fetch_add(1,std::memory_order_relaxed);
            g_trace.recs.clear();g_trace.frame.clear();g_trace.frames=0;g_trace.untraced=g_trace.traced_lists=0;g_trace.ops=0;g_trace.untraced_lists.clear();
            g_trace.late_ops=g_trace.late_tabled=0;
            g_trace.armed.store(true); // armed_at is left: the discovery's own interval is not moved
        };
        if(!g_trace.armed.load()){
            g_trace.taa_only=false;
            const bool lighting_needed = g_trace.find_lighting && !g_trace.lighting_pso.load(std::memory_order_relaxed);
            const bool settled = native && g_trace.learned.pso && !lighting_needed;
            const bool taa_due = native && !live_learn && taa12_due(taa_now + 2);
            if (settled && !live_learn) {
                if (taa_due) taa_arm();
                return;
            }
            // First trace ~2 s after the scene is reduced, then every ~15 s.
            // Actual layout failures request one immediate observation. A
            // persistent unsupported layout gets at most one retry per120
            // presents, rather than tracing every failed frame.
            const bool refresh=g_trace.refresh_requested.load(std::memory_order_relaxed) &&
                (!g_trace.refresh_at || g_trace.presents-g_trace.refresh_at>=120u);
            const auto interval = lighting_needed ? 30u + (g_trace.traces & 1u) :
                g_trace.learned_pso.load() ? g_trace.learned_interval : 30u;
            if(live_learn || refresh || g_trace.presents-g_trace.armed_at>=interval){
                g_trace.taa_only=false;
                g_trace.hud_only=settled; // the picture is found: this frame is read for the interface alone
            if(refresh)g_trace.refresh_at=g_trace.presents;
                g_trace.refresh_requested.store(false,std::memory_order_relaxed);
                g_trace.recs.clear();g_trace.frame.clear();g_trace.frames=0;g_trace.untraced=g_trace.traced_lists=0;g_trace.ops=0;g_trace.untraced_lists.clear();
                g_trace.late_ops=g_trace.late_tabled=0;
                g_trace.armed_at=g_trace.presents;g_trace.armed.store(true);
            } else if (taa_due) {
                taa_arm();
            }
            return;
        }
        // The first frame after arming holds lists recorded before it: start over.
        if(++g_trace.frames==1){g_trace.frame.clear();g_trace.untraced=g_trace.traced_lists=0;g_trace.untraced_lists.clear();g_trace.late_ops=g_trace.late_tabled=0;return;}
        if(g_trace.taa_only){
            // A TAA observer frame: fed in submission order, then the next frame of the window (lists recorded
            // earlier and submitted again stay known: their records are kept until the window ends).
            const bool keep=taa12_feed(taa_now,frame?uint64_t(na::observe::IdOf(frame)):0,color,depth,picture.rw,picture.rh);
            g_trace.frame.clear();g_trace.untraced=g_trace.traced_lists=0;g_trace.untraced_lists.clear();g_trace.late_ops=g_trace.late_tabled=0;
            g_trace.ops=0; // the op cap is per frame
            if(!keep){g_trace.taa_only=false;g_trace.armed.store(false);g_trace.recs.clear();}
            return;
        }
        if(live_learn){
            const auto d=frame->GetDesc();
            uint64_t sheet=0;
            const uint64_t shown=uint64_t(na::observe::IdOf(frame));
            if(live_hud_learn(shown,{uint32_t(d.Width),d.Height,uint32_t(d.Width),d.Height})){
                std::lock_guard<std::mutex> hud_lock(g_live_hud.m);sheet=g_live_hud.sheet;
            }
            g_hud_sheet_search.store(sheet!=0,std::memory_order_release);
            g_hud_sheet_id.store(sheet,std::memory_order_release);
            g_record_stage=3; // kept if the discovery goes off again
        }
        if(g_trace.hud_only){g_trace.hud_only=false;g_trace.armed.store(false);g_trace.recs.clear();g_trace.frame.clear();return;}
        g_trace.result[0]=0;
        trace_analyze(queue,frame?uint64_t(na::observe::IdOf(frame)):0,sdr_present);
        g_trace.refresh_requested.store(false,std::memory_order_relaxed);
        ++g_trace.traces;g_trace.armed.store(false);g_trace.recs.clear();g_trace.frame.clear();
        na::eventlog::Emit("native_trace","%s",g_trace.result);
    }catch(...){g_trace.armed.store(false);}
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
static std::atomic<ComparisonPhase> comparison_phase{ComparisonPhase::Idle};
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
namespace {
struct GameSharpening {
    ComPtr<ID3D12Device> device;
    D3D12_RESOURCE_DESC desc{};
    sharpen::Pass pass;
    struct Slot {
        ComPtr<ID3D12Resource> scratch;
        na::nr::native::RecordingLease use;
    };
    std::array<Slot, 3> slots;
    enum class Status { Preparing, Ready, Unavailable };
    std::atomic<Status> status{Status::Preparing};
};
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
        auto use = na::nr::native::RetainRecording(list, current);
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

void OnPresent(ID3D12CommandQueue* queue, na::referee::gpu::Presentation* receipt)
{
    na::capture::scene_blend::PollDx12(queue != nullptr);
    na::eventlog::TickFrame(); // every game Present: the event log's frame number
    na::game_msaa::Allow(Enabled() && !Paused() && settings::Get().MsaaRequested());
    std::lock_guard<std::mutex> lock(g.m);
    if (queue && g.queue.Get() == queue) {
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
                receipt->eligible = o.scene;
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
                const uint64_t external = na::ngx::GetStats().evaluates_external + na::ffx::GetStats().upscale_dispatches +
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
        ++g.frame;
        g_taa12_frame.store(g.frame, std::memory_order_relaxed);
        g.wwii_submitted_camera = {};
        g.native_deferred = {};
        vpj_advance();
        update_draw_replay();
        update_depth_reads();
        g.jit.valid = false; // J1: the next camera block starts a new jitter sample
        g.inline_sample_locked = false;
        g.inline_camera_submitted = false;
        g.stats.inline_frame_rejects = g.frame_rejects;
        g.frame_rejects = 0;
        g.frame_reject_text[0] = 0;
        g.prev_owned_entries = g.frame_owned_entries;
        g.frame_owned_entries = 0;
        g.frame_handoff = 0;
        g.handoff_reader[0] = 0;
        g.frame_trace[0] = 0;
        g.frame_trace_used = 0;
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
    if (lists && count) { try { trace_submit(queue, count, lists); } catch (...) {} }
    if (lists && count) { try { live_hud_submitted(count, lists); } catch (...) {} } // live Frame Generation: queue order is certain here
    if (!na::settings::EffectsReady() || !g.enabled.load(std::memory_order_relaxed) || Paused() || !queue || !lists || !count) {
        forward(queue, count, lists);
        return;
    }
    const na::observe::HostWorkScope host; // our objects and our list are never observed as the game's
    std::unique_lock<std::mutex> lock(g.m);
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
        if (decision.writes) after_last_selected_write = i + 1;
        if (decision.writes && g.scene_w && g.scene_h) { // I1.1: this frame's scene was drawn at this size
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
        for (UINT i = 0; i < count; ++i) { // diagnostic only: was a reader in this batch refused under an earlier frame number?
            if (!lists[i]) continue;
            const uint64_t rec = na::observe::ListRecording(lists[i]);
            for (const auto& r : g.refused_readers)
                if (rec && r.list == lists[i] && r.rec == rec && r.frame != g.frame)
                    g.frame_handoff |= r.by_submitted ? kHoEarlyVsSubmit : kHoEarlyVsInline;
        }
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

void SetLiveFrameGeneration(bool on) { g_live_fg.store(on, std::memory_order_release); }

uint32_t LiveHudJudgeCover(uint64_t interface_px, uint64_t total_px, uint32_t frames)
{
    using na::fglive::SplitSearch;
    using na::fglive::kCoverShow; using na::fglive::kCoverDropped; using na::fglive::kCoverHold;
    std::lock_guard<std::mutex> lock(g_live_hud.m);
    // How much of the screen the Referee sees staying as it was while the picture under it changes: a game with
    // big panels may have that much separated as interface (core/live_frame_gen.hpp CoverLimit).
    const float screen_static = na::referee::belief::InterfaceShare();
    if (!g_live_hud.learned) return kCoverShow;
    if (!na::fglive::UsesSheet(static_cast<na::fglive::HudVariant>(g_live_hud.variant))) {
        // A direct backbuffer snapshot has no sheet copy point to move.
        auto& watch = g_live_hud.watch;
        watch.limit = na::fglive::CoverLimit(.5f, screen_static);
        if (watch.Feed(interface_px, total_px, frames) && watch.dropped % 20 == 1)
            na::eventlog::Emit("hud_cover", "variant=\"%s\" separated_pct=%.0f limit_pct=%.0f screen_static_pct=%.0f frames_in_a_row=%u times=%llu acted=0 "
                               "why=\"what is separated as interface covers more of the screen than the screen explains; only recorded for this variant\"",
                               g_live_hud.method, double(watch.last_share) * 100.0, double(watch.limit) * 100.0, double(screen_static) * 100.0, watch.need,
                               static_cast<unsigned long long>(watch.dropped));
        return kCoverShow;
    }
    if (g_live_hud.cover_drop) return kCoverDropped;
    g_live_hud.cover.limit = na::fglive::CoverLimit(.25f, screen_static);
    auto& split = g_live_hud.split;
    const auto measurement = split.ObserveMeasurement(g_live_hud.presents, total_px && frames);

    if (measurement == SplitSearch::Measurement::Lost) na::referee_ledger::EndHudSearch(split, true);
    if (measurement == SplitSearch::Measurement::Lost)
        na::eventlog::Emit("hud_split", "api=dx12 coverage measurements stopped; showing real pictures and retaining the copy point");
    if (measurement == SplitSearch::Measurement::Lost || measurement == SplitSearch::Measurement::Missing) return kCoverHold;
    if (measurement == SplitSearch::Measurement::Resumed) {
        na::eventlog::Emit("hud_split", "api=dx12 coverage measurements resumed");
        if (split.state == SplitSearch::State::Settled) g_live_hud.cover.clean_needed = 2;
    }
    if (split.state == SplitSearch::State::Trying) {
        if (!total_px || !frames || !na::referee_ledger::BeginHudSearch(split, true)) return kCoverHold;
        bool decided = false;
        const uint32_t tried = split.skip;
        const auto step = split.Feed(interface_px, total_px, frames, &decided, true);
        if (split.skip != tried) na::present::NoteHudRelearn();
        if (step != SplitSearch::Step::Hold) na::referee_ledger::EndHudSearch(split, true);
        g_hud_sheet_skip.store(split.skip, std::memory_order_release);
        if (decided)
            na::eventlog::Emit("hud_split", "trial %u: copy taken %u draws into the run of %u, separated as interface %.1f%% of the screen (limit %.0f%%) -> %s %u",
                               split.trials, tried, split.run, double(split.last_share) * 100.0, double(split.limit) * 100.0,
                               step == SplitSearch::Step::Show ? "settled at" : step == SplitSearch::Step::Fail ? "no split fits, run of" : "next try", split.skip);
        if (step == SplitSearch::Step::Fail) {
            ++g_live_hud.cover.dropped;
            g_live_hud.cover.last_share = split.last_share;
            g_live_hud.cover_drop = true;
            na::eventlog::Emit("fg_hud", "%s dropped by the picture: no copy point inside the run of %u draws leaves an interface over less than %.0f%% of the screen",
                               g_live_hud.method, split.run, double(split.limit) * 100.0);
            return kCoverDropped;
        }
        if (step == SplitSearch::Step::Show) { g_live_hud.known_skip = split.skip; g_live_hud.known_run = split.run; g_live_hud.cover.Reset(); }
        return kCoverHold; // also on the frame it settles: that frame's picture was taken at the last trial's point
    }
    if (!g_live_hud.cover.RecheckSplit(interface_px, total_px, frames)) {
        // Limit consecutive failures, not the number of HUD changes in a session.
        if (g_live_hud.cover.clean_run >= 24) g_live_hud.researches = 0;
        return g_live_hud.cover.clean_needed ? kCoverHold : kCoverShow;
    }
    if (split.HasOtherCopy() && g_live_hud.researches < 2) {
        if (!na::referee_ledger::BeginHudSearch(split, true)) return kCoverHold;
        ++g_live_hud.researches;
        na::eventlog::Emit("hud_split", "the settled copy point (%u draws into the run) now separates %.0f%% of the screen: searching again (%u)",
                           split.skip, double(g_live_hud.cover.last_share) * 100.0, g_live_hud.researches);
        split.RestartAfterLeak(na::fglive::CoverLimit(.25f, screen_static));
        na::present::NoteHudRelearn();
        split.holds_permit = true;
        g_hud_sheet_skip.store(split.skip, std::memory_order_release);
        return kCoverHold;
    }
    g_live_hud.cover_drop = true;
    na::eventlog::Emit("fg_hud", "%s dropped by the picture: the separated layer covered %.0f%% of the screen for %u frames in a row, after %u searches for a copy point "
                       "(an interface leaves most of the screen alone); judged %llu frames, dropped %llu times",
                       g_live_hud.method, double(g_live_hud.cover.last_share) * 100.0, g_live_hud.cover.need, g_live_hud.researches,
                       static_cast<unsigned long long>(g_live_hud.cover.judged),
                       static_cast<unsigned long long>(g_live_hud.cover.dropped));
    return kCoverDropped;
}

ID3D12Resource* LiveHudFree(const char** why)
{
    thread_local char t_why[112];
    std::lock_guard<std::mutex> lock(g_live_hud.m);
    const bool for_this_frame = g_live_hud.fresh && g_live_hud.fresh_present + 1 == g_live_hud.presents; // submitted before THIS Present
    g_live_hud.fresh = false;
    if (for_this_frame && g_live_hud.target) return g_live_hud.target.Get();
    if (!g_live_hud.learned) strncpy_s(t_why, g_live_hud.verdict, _TRUNCATE);
    else strncpy_s(t_why, g_live_hud.why, _TRUNCATE);
    if (why) *why = t_why;
    return nullptr;
}

LiveHudStats GetLiveHudStatsAnyApi()
{
    if (!na::on12::NativeRoute()) return GetLiveHudStats();
    const auto h = na::native11::hud_free::GetStats();
    LiveHudStats s;
    s.learned = h.learned;
    s.learn_attempts = h.learn_attempts;
    s.grabs = s.redraws = s.submitted = h.pictures;
    s.skipped = h.skipped;
    s.relearns = h.relearns;
    s.cover_judged = h.cover_judged; s.cover_dropped = h.cover_dropped; s.cover_share = h.cover_share;
    s.split_state = h.split_state; s.split_skip = h.split_skip; s.split_run = h.split_run; s.split_trials = h.split_trials;
    strncpy_s(s.verdict, h.verdict, _TRUNCATE);
    strncpy_s(s.last_skip, h.last_skip, _TRUNCATE);
    strncpy_s(s.method, h.method, _TRUNCATE);
    snprintf(s.skip_counts, sizeof s.skip_counts, "%llu skipped (DX11: last reason in last_skip)", static_cast<unsigned long long>(h.skipped));
    return s; // GPU ms of the DX11 copies are not measured separately (they are in the game's own D3D11 work)
}

LiveHudStats GetLiveHudStats()
{
    LiveHudStats s;
    {
        std::lock_guard<std::mutex> lock(g_live_hud.m);
        s.learned = g_live_hud.learned;
        s.sheet = g_live_hud.sheet;
        s.learn_attempts = g_live_hud.learn_attempts;
        s.run = g_live_hud.run;
        s.redraws = g_live_hud.redraws;
        s.skipped = g_live_hud.skipped;
        s.blended_backgrounds = g_live_hud.blended;
        strncpy_s(s.verdict, g_live_hud.verdict, _TRUNCATE);
        strncpy_s(s.last_skip, g_live_hud.why, _TRUNCATE);
        strncpy_s(s.method, g_live_hud.method, _TRUNCATE);
        s.submitted = g_live_hud.submitted;
        s.relearns = g_live_hud.relearns;
        s.cover_judged = g_live_hud.cover.judged; s.cover_dropped = g_live_hud.cover.dropped; s.cover_share = g_live_hud.cover.last_share;
        s.split_state = static_cast<uint32_t>(g_live_hud.split.state); s.split_skip = g_live_hud.split.skip; s.split_run = g_live_hud.split.run; s.split_trials = g_live_hud.split.trials;
        size_t used = 0;
        for (const auto& w : g_live_hud.whys) {
            if (!w.n || used + 140 >= sizeof s.skip_counts) break;
            const int k = snprintf(s.skip_counts + used, sizeof s.skip_counts - used, "%s%llu x %s", used ? "; " : "", static_cast<unsigned long long>(w.n), w.text);
            if (k > 0) used += size_t(k);
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_hud_sheet.m);
        s.grabs = g_hud_sheet.grabs;
    }
    const auto grab = na::gputime::GetStats(1), redraw = na::gputime::GetStats(2);
    s.grab_ms = grab.last_ms; s.grab_avg = grab.avg_ms;
    s.redraw_ms = redraw.last_ms; s.redraw_avg = redraw.avg_ms;
    return s;
}

void StartSmearTest() { g_smear.requested.store(true); }
bool SmearTestRunning() { std::lock_guard<std::mutex> lock(g.m); return g_smear.running || g_smear.requested.load(); }
void SmearTestStatus(char* text, size_t capacity)
{
    if (!text || !capacity) return;
    std::lock_guard<std::mutex> lock(g.m);
    std::snprintf(text, capacity, "%s", g_smear.requested.load() && !g_smear.running ? "Smear test starts with the next DLAA frame." : g_smear.status);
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

bool TaaRouteStatus(char* out, size_t n, bool* offered)
{
    na::taa::RouteStatus s;
    {
        std::lock_guard<std::mutex> l(g_taa12_status_m);
        s = g_taa12_status;
    }
    if (offered) *offered = s.offered;
    // Under the game's TAA, DLAA's picture is sharpened as always; in its place or over it, it is the game's history.
    return na::taa::RouteStatusText(out, n, s) && s.way >= na::taa::Way::Cover;
}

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
            !g.inline_mode ? "Waiting for inline DLAA." :
            g.replay_fed_frame && g.replay_fed_frame + 2 >= g.frame ? "Replay motion available to DLSS." :
            !d.built && d.build_failed ? "Could not prepare a replay pipeline." :
            "Waiting for matching scene draws.";
        std::snprintf(g.stats.draw_replay, sizeof g.stats.draw_replay, "%s", state);
    } else {
        g.stats.draw_replay[0] = '\0';
    }
    return g.stats;
}

void Shutdown()
{
    std::lock_guard<std::mutex> lock(g.m);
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

} // namespace na::j2
