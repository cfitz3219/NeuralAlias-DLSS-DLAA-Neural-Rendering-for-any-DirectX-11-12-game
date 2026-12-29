// What the live_dlaa*.cpp files share: the state of DLAA for DirectX 12 games and the helpers more than one of them needs.
// Nobody else includes this; everybody else uses live_dlaa.hpp.
#pragma once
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
#include "core/source_follow.hpp"
#include "core/works_ahead.hpp"
#include "host_dx12/capture/scene_blend.hpp"
#include "host_dx12/j2/live_dlaa.hpp"
#include "host_dx12/j2/fold_shader.hpp"
#include "host_dx12/native11/input_provider.hpp"
#include "host_dx12/j2/camera_interloper.hpp"
#include "host_dx12/j2/game_motion.hpp"
#include "host_dx12/j2/sharpen_pipeline.hpp"
#include "host_dx12/j2/unseen_motion.hpp"
#include "host_dx12/j2/late_input.hpp"
#include "host_dx12/j2/replay_motion.hpp"
#include "host_dx12/j2/depth_reads.hpp"
#include <unordered_map>
#include <map>
#include <utility>
#include "host_dx12/capture/capture_session.hpp"
#include "host_dx12/j2/msaa_resolve.hpp"
#include "host_dx12/world_depth_pass.hpp"
#include "host_dx12/j2/nis_scaler.hpp"
#include "host_dx12/j2/native_hud.hpp"
#include "host_dx12/j2/hud_unblend.hpp"
#include "host_dx12/j2/hud_picture.hpp"
#include "core/jitter_domain.hpp"
#include "core/referee_camera_search.hpp"
#include "core/referee_jitter.hpp"
#include "host_dx12/j2/route_selector.hpp"
#include "host_dx12/j2/consumer_profile.hpp"
#include "host_dx12/j2/post_entry.hpp"
#include "host_dx12/j2/jitter_writes.hpp"
#include "host_dx12/j2/j2_flow.hpp"
#include "host_dx12/j2/compute_flow.hpp"
#include "host_dx12/diag/gpu_timing.hpp"
#include "host_dx12/fg/frame_gen.hpp"
#include "host_dx12/fg/hud_paste.hpp"
#include "host_dx12/fg/small_hud.hpp"
#include "host_dx12/color/color_space.hpp"
#include "host_dx12/overlay/presenter.hpp"
#include "host_dx12/nr/nr_pass.hpp"
#include "core/live_frame_gen.hpp"
#include "core/door.hpp"
#include "core/first_setup.hpp"
#include "host_dx12/nr/fg_states.hpp"
#include "host_dx12/native11/depth_direction.hpp"
#include "host_dx12/capture/j2_capture.hpp"
#include "host_dx12/capture/referee_gpu.hpp"
#include "host_dx12/history.hpp"
#include "core/referee_belief.hpp"
#include "host_dx12/capture/screen_marker.hpp"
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
#include "host_dx12/gpu/recordings.hpp"
#include "host_dx12/observe/producers.hpp"
#include "host_dx12/observe/texture_operation.hpp"
#include "host_dx12/native11/viewport_jitter.hpp"
#include "host_dx12/observe/operation_snapshot.hpp"
#include "host_dx12/settings.hpp"
#include "host_dx12/overlay/presenter.hpp"
#include "host_dx12/on12/d3d11_on12.hpp"
#include "host_dx12/native11/hud_free.hpp"
#include "host_dx12/scale/settings_read_hook.hpp"
#include "providers/camera/camera_admission.hpp"
#include "providers/camera/last_frame_copy.hpp"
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
#include "core/picture_stamp.hpp"
#include "core/temporal_aa_blocks.hpp"
#include "core/temporal_aa_pictures.hpp"
#include "core/temporal_aa_referee.hpp"
#include "core/taa_sharpness.hpp"
#include "host_dx12/sharpen_share.hpp"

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

namespace dlaa12 {
constexpr uint32_t kRing = 6;            // frames in flight before a slot is reused (never waited on)
extern uint32_t g_quality_warmup;
constexpr uint64_t kViewId = 0x4A32;     // DLSS view for this source ("J2")
extern LateInputCopy g_late_input_copy;

struct Slot {
    LateInputCopy::Buffer late_input_buffer;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    UINT64 fence_value = 0;
    na::recordings::RecordingLease native_scale_use;
    std::array<ComPtr<ID3D12Resource>, 4> native_scale_resources;
};

struct PendingHistory {
    bool folded = false;
    na::recordings::RecordingLease native_source;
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
    na::j2::InterloperFilter interlopers; // the rule after judging vp (when judged: a search ran, whether or not it gave a camera)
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
    na::recordings::RecordingLease native_origin;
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
    na::source_follow::Follow follow; // whether the game draws its scene on another queue or device now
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
    na::world_depth::Pass12 world_depth; // the depth as the world left it, before the game emptied it (core/world_depth.hpp)
    struct WorldKept { // this picture's clears of the scene's depth, in recording order, and the copy taken at the second
        uint64_t frame = 0, depth = 0; // of the copy; 0 none
        uint32_t sub = 0;
        uint64_t clears_frame = 0;
        uint32_t clears = 0;
        ComPtr<ID3D12GraphicsCommandList> list; // the recording of the clear before
        uint64_t recording = 0;
    } world_kept;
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
    uint64_t game_motion_frame = 0; // the last frame whose picture the check was given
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
    bool frame_handed_early = false;  // such a list was also submitted before the Present
    WorksAhead works_ahead;           // counted and logged only (core/works_ahead.hpp)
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
        na::recordings::RecordingLease producer;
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
    // A game that records its next picture before it shows this one (core/picture_stamp.hpp). `frame` is the picture being
    // DRAWN. While the next one has begun and this one is not shown yet, what belongs to the picture still to be shown is
    // kept here, and stands in its place again while its remaining lists and its Present are worked on (swap_picture).
    na::picture::Clock clock;
    na::picture::EarlyStart early;
    struct Before {
        bool waiting = false;     // the picture before `frame` has not been shown yet
        uint64_t frame = 0, submitted_frame = 0, inl_frame = 0;
        Jitter jit;
        bool inline_sample_locked = false, inline_camera_submitted = false, frame_handed_early = false;
        bool class_fired = false, fired_barrier_event = false;
        uint32_t fired_mode = 0;
        na::j2::ClassKey fired_class;
        uint64_t fired_producer = 0, fired_context = 0;
        uint32_t frame_rejects = 0, frame_handoff = 0, frame_owned_entries = 0, frame_trace_used = 0;
        char frame_reject_text[320] = {}, handoff_reader[320] = {}, frame_trace[1200] = {};
        uint32_t depth_clears = 0;
    } before;
    uint64_t next_cleared = 0;    // the scene depth was cleared again while this picture's DLSS was recorded and not yet submitted
    uint64_t early_at_clear = 0, early_at_reader = 0, early_given = 0; // for the log: numbers given early, and wrong ones
    bool jitter_on = true; // DLAA needs jitter (with the texture mip bias set at start-up)
    // Viewport jitter: the sample set for each recent frame (index frame % 8).
    struct VpjEntry {
        uint64_t frame = 0;
        float x = 0.f, y = 0.f;
        uint8_t amount = 0;
        bool fills = false;       // chosen to make up, with the game's own shift, the place DLSS's pattern names
        float game[2] = {0.f, 0.f}; // the game's shift it was chosen for
    };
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
        uint64_t count = 0;          // how many such inputs there have been: the motion goes back to the ones before
        float jx = 0.f, jy = 0.f;    // this frame's jitter, render pixels
        bool reset = false, reversed = false;
        na::referee::RestartWhy why = na::referee::RestartWhy::Unsaid; // of `reset`
        uint32_t w = 0, h = 0;       // depth / motion size (the scene's)
        // Evidence capture (2026-11-04): the camera actually passed to the motion shader.
        na::camera::Matrix vp_cur{}, vp_prev{}, inv_cur{};
        bool camera_valid = false; // false: this frame's motion was measured with no camera, the matrices are empty
        std::array<double, 3> eye{}, forward{};
        uint32_t camera_source = 0, cut_reason = 0;
        bool camera_jump = false;
        uint64_t camera_age = 0, selection_version = 0;
        bool tracker_restart = false, flow_ran = false;
        na::diag::MotionOrigin motion_origin{};
        compute_flow::CutShow cut; // a measured scene cut DLSS has not been reset for yet: the frame shows its own picture
        ID3D12Resource* scene_color = nullptr; // exact pre-flow/pre-post copy of this deferred input
        float flow_jitter_x=0,flow_jitter_y=0;uint32_t flow_jitter_convention=0;uint64_t flow_jitter_epoch=0;
        ID3D12Resource *flow_residual = nullptr, *flow_valid = nullptr, *flow_mask = nullptr; // this frame's tier 3 (NPSR)
        bool carried = false;        // `reset` stands here only because the inputs before these had not reached DLSS yet
    } def;
    // The inputs before `def`. A game records its next picture on one thread while another shows this one: the next one's
    // inputs then arrive before this picture was enlarged, and used to take the place of its own. Same textures: they are
    // this picture's until the next one's list is given to the graphics card (def_given, submitted_frame).
    Deferred def_before;
    uint64_t def_given = 0;          // the newest picture whose list went to the graphics card, noted before it goes
    uint64_t def_before_used = 0, def_before_late = 0; // enlarged with their own inputs after all; not possible any more
    std::array<double, 3> def_prev_forward{}; bool def_prev_forward_ok = false; // fast-turn capture trigger
    // I1.4: J1's applied camera of the frame that just closed (OnPresent resets g.jit), for the
    // Present-time source; and the selected depth's clears seen while that frame was recorded.
    struct PresentCamera { bool valid = false; uint64_t frame = 0; na::camera::Matrix vp{}; double px[2] = {0, 0}; } pcam;
    uint32_t depth_clears_closed = 0;
    uint32_t small_csub = 0, small_dsub = 0; uint64_t small_color = 0, small_depth = 0; // last in-frame deferred record's views
    uint64_t small_last = 0;         // J2 frame PresentUpscale's DLSS last evaluated (0: its history is over)
    uint64_t small_count = 0;        // Deferred::count of that frame: history continues only from the inputs before
    uint32_t small_ow = 0, small_oh = 0, small_rw = 0, small_rh = 0; // its last sizes
    Stats stats;
};

extern State& g;
void ft(const char* fmt, ...);
extern std::atomic<bool> g_render_small;
extern std::atomic<uint64_t> g_clear_watch;
extern std::atomic<uint32_t> g_depth_clears;
extern std::atomic<bool> g_early_open; // State::early, for the recording threads
void scene_starts_again();             // the scene depth is cleared while that is open
extern std::atomic<uint32_t> g_small_stretch_streak;
extern std::atomic<ExecuteFn> g_forward;
extern std::mutex g_up_m;
extern UpscaleTarget g_up;
extern std::atomic<bool> g_native_bridge,g_native_reduced,g_native_discovery;
extern std::atomic<bool> g_screen_discovery_installed;
extern std::atomic<bool> g_capture_frame_record;
extern std::atomic<uint8_t> g_taa12_way;
extern std::atomic<uint64_t> g_taa12_pass;
extern std::atomic<bool> g_taa12_met;
extern std::atomic<bool> g_taa12_early;
extern std::atomic<uint32_t> g_taa12_share;
extern std::atomic<bool> g_taa12_foretold;
extern std::atomic<bool> g_taa12_quiet;
extern std::atomic<uint64_t> g_taa12_frame;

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
};
extern HudSheetGrab g_hud_sheet;

extern std::atomic<uint64_t> g_hud_sheet_id;
extern std::atomic<bool> g_hud_sheet_taken;
extern std::atomic<bool> g_hud_sheet_search;
void hud_sheet_grab(ID3D12GraphicsCommandList* l,uint64_t sheet) noexcept;
extern std::atomic<bool> g_live_fg;

// Presents left for which the smaller window wants the picture without the interface: filled up by every picture it
// upscales without native HUD layers, so a game that has the layers most of the time does not start and stop the search.
extern std::atomic<int> g_small_hud_wanted;
constexpr int kSmallHudHold = 120;

// The HUD-free picture is wanted: by Frame Generation (its back buffer), by Neural Rendering (it works on the
// picture without the interface, which is then put back exactly), or by the smaller window (DLSS is given the picture
// without the interface, which is laid over the full-size result; the DX11 route asks the same way, overlay.cpp dx11_served).
inline bool live_fg_on()
{
    const auto& st = na::settings::Get();
    return g_live_fg.load(std::memory_order_relaxed) &&
           (st.fg_enabled.load(std::memory_order_relaxed) != 0 || st.nr_enabled.load(std::memory_order_relaxed) != 0 ||
            na::present::FrameGenLooking() || // failed for want of this picture: the menu unlocks once it is made
            (g_small_hud_wanted.load(std::memory_order_relaxed) > 0 && g_render_small.load(std::memory_order_relaxed) && na::present::Scaling()));
}

struct LiveHud {
    std::mutex m;
    ComPtr<ID3D12Resource> save;   // the sheet as the game's HUD left it (COPY_DEST at rest)
    // The HUD-free pictures, each kept under its name: the image of the swap chain it was drawn into. A game that shows a
    // picture before it starts the next one uses the first place only; one that works ahead gets another for each picture
    // on its way, so the next picture never replaces the one about to be shown. The presenter may use a picture only once
    // the recording that drew it has been SUBMITTED.
    struct Kept {
        ComPtr<ID3D12Resource> target; // RENDER_TARGET at rest
        ComPtr<ID3D12DescriptorHeap> rtv;
        DXGI_FORMAT rtv_format = DXGI_FORMAT_UNKNOWN;
        uint64_t shown = 0;            // the image it belongs to; 0: free
        uint64_t list = 0, recording = 0;
        bool submitted = false;
        uint64_t at = 0;               // the present count when it was drawn
        void Free() { shown = list = recording = 0; submitted = false; }
    };
    Kept kept[na::picture::Clock::kMostAhead + 1];
    uint64_t presenting = 0;       // the image of the Present being handled
    std::vector<std::pair<ComPtr<ID3D12Resource>, uint64_t>> retired; // replaced textures live until this present count
    na::door::Door door;           // a resource could not be made: tried again after a wait (core/door.hpp), or when relearned
    bool restore_failed = false;   // the game's render target could not be put back once: off for this session
    uint64_t tried_list = 0, tried_recording = 0; // one attempt per recording, whatever the outcome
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
    na::fglive::SplitMemory known;   // the points found before, tried first when their shape of frame is back
    uint32_t researches = 0;
    uint64_t carrier = 0;            // the picture the game finishes and then copies to the shown one (0: it draws on the shown one)
    DXGI_FORMAT frame_format = DXGI_FORMAT_UNKNOWN; // the shown picture's, which the HUD-free one has then too
    uint32_t snap_base = 0;          // the copy point as learned; `split.skip` is counted from it
    na::fglive::ComputePass pass;    // hudfree/before-compute-interface
    // The copy point on the shown picture is judged like a sheet's: always when it is `unsure`, and for one search when
    // a sure one goes on separating most of the screen (`judging`; `searched`: once per learning).
    bool unsure = false, judging = false, searched = false;
};
extern LiveHud g_live_hud;

extern std::atomic<int64_t> g_live_snapshot_k;
// hudfree/before-compute-interface active: the pipeline of the compute step that lays the interface on (0 = off).
extern std::atomic<uint64_t> g_live_pass;
inline bool live_direct_on() { return g_live_snapshot_k.load(std::memory_order_acquire) >= 0 || g_live_pass.load(std::memory_order_acquire) != 0; }
inline void live_direct_off() { g_live_snapshot_k.store(-1, std::memory_order_release); g_live_pass.store(0, std::memory_order_release); }
bool live_variant_active();

inline bool live_hud_is_shown(uint64_t id)
{
    if (g_live_hud.carrier) return id == g_live_hud.carrier;
    for (const uint64_t s : g_live_hud.shown) if (s && s == id) return true;
    return false;
}

void live_hud_redraw(ID3D12GraphicsCommandList* l, const na::observe::ShaderCall& call, uint64_t sheet_id, uint64_t shown_id) noexcept;
void live_hud_before_pass(ID3D12GraphicsCommandList* l) noexcept;
void live_hud_count_draw(ID3D12GraphicsCommandList* l, const na::observe::ShaderCall& call, uint64_t rt, int64_t k) noexcept;
inline bool live_variant_active() { return g_hud_sheet_id.load(std::memory_order_acquire) != 0 || live_direct_on(); }
void live_hud_submitted(UINT count, ID3D12CommandList* const* lists);

inline bool native_discovery_enabled() {
    const auto& s = na::settings::Get();
    return na::settings::EffectsReady() && g.enabled.load(std::memory_order_relaxed) &&
        !Paused() && s.referee_enabled.load(std::memory_order_relaxed) &&
        !s.j2_scale_mode.load(std::memory_order_relaxed) && !s.j2_route.load(std::memory_order_relaxed) &&
        !s.j2_inline.load(std::memory_order_relaxed);
}

struct NativeExtent{uint32_t rw=0,rh=0,ow=0,oh=0;};
extern NativeExtent g_native_extent;

inline thread_local ID3D12GraphicsCommandList* t_native_hint=nullptr;
inline thread_local uint64_t t_native_color=0,t_native_depth=0;

// Audit 2026-11-06: the hint survives non-qualifying operations (bloom,
// luminance, SSR reading the same colour) for a bounded number of operations
// in the SAME recording, instead of being spent on the first draw after the
// bind. Each examined operation must itself read the scene colour.
inline thread_local uint64_t t_native_recording=0;

inline thread_local uint32_t t_native_budget=0;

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

extern NativeBridgeCounters& g_nb;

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
    // VARIANT: trace/search-backs-off. Reading a frame costs time on every draw of two frames: with 11,200 draws both took
    // about 13 ms instead of 2, a visible stutter every 30 presents for as long as nothing was found. Each search that finds
    // no pass worth trying doubles the wait for the next one, up to the learned interval. A new scene, size, queue or window
    // starts over at 30, and a pass that was set aside for a while is looked at again as soon as its time is up.
    uint32_t empty_searches=0;
    uint64_t searched_tick=0;
    uint32_t SearchInterval(uint64_t now) const {
        const bool retry_due=std::any_of(refuted.begin(),refuted.end(),[&](const RetryCrossing& entry){
            return entry.after>searched_tick && now>=entry.after;
        });
        return retry_due ? 30u : (std::min)(30u<<(std::min)(empty_searches,5u),(std::max)(learned_interval,30u));
    }
    void NoteSearch(uint64_t now) {
        searched_tick=now;
        if(learned.pso||provisional.pso||previous.pso)empty_searches=0;
        // A frame of few draws (a menu, a loading screen) is cheap to read and says little about the game that follows it.
        else empty_searches=(std::min)(empty_searches+1,ops<1000?2u:5u);
    }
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

extern NativeTrace& g_trace;

inline bool verified_native_reader() {
    return g_native_discovery.load(std::memory_order_relaxed) && native_discovery_enabled() &&
           g_trace.learned_pso.load(std::memory_order_acquire);
}

inline TraceIo trace_view(ID3D12Resource* resource, uint64_t id, uint32_t view, bool whole, char binding=0)
{
    const auto d = resource->GetDesc();
    return {id, uint32_t(d.Width), d.Height, uint32_t(d.Format), view,
            whole && d.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
            d.DepthOrArraySize==1 && d.MipLevels==1 && d.SampleDesc.Count==1,binding};
}

inline bool trace_is_presented(uint64_t id)
{
    if (!id) return false;
    for (const auto& p : g_trace.presented_ids) if (p.load(std::memory_order_relaxed)==id) return true;
    return false;
}

void trace_texture(ID3D12GraphicsCommandList* l, const na::observe::TextureCall& call) noexcept;
void trace_fill_io(const na::observe::NativeOperation& op, TraceOp& t);
void trace_op(ID3D12GraphicsCommandList* l,const na::observe::ShaderCall& call,bool cache=false);

// Outside a trace window: snapshot only draws whose bound target is a presented buffer.
inline void trace_present_writer(ID3D12GraphicsCommandList* l,const na::observe::ShaderCall& call){
    if(call.kind==na::observe::ShaderKind::Dispatch||l->GetType()!=D3D12_COMMAND_LIST_TYPE_DIRECT)return;
    if(!g_trace.presented_ids[0].load(std::memory_order_relaxed))return;
    na_object_id rt=0,ds=0;
    if(!na::observe::ListCurrentTargets(l,&rt,&ds)||!trace_is_presented(rt))return;
    trace_op(l,call,true);
}

void trace_submit(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists);

// One rule for discovery (trace_analyze) and delivery (stretch), the team 6a48746:
// the unique whole render-size colour input, bound through one view format;
// every other 2D input is auxiliary unless it has the output size (p51016: SE5's upscale
// step pso 315 also reads 2048x1024 and 256x1536 lookup textures).
struct SceneInputPick { bool ok=false, found=false; size_t at=0, aux=0; const char* why=""; };

SceneInputPick pick_scene_input(const std::vector<TraceIo>& in, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh);

inline void native_refusal_locked(const char* why){
    if(!why||!*why)return;
    for(uint32_t i=0;i<g_nb.refusal_kinds;++i)if(std::strncmp(g_nb.refusals[i].why,why,sizeof g_nb.refusals[i].why-1)==0){++g_nb.refusals[i].n;return;}
    if(g_nb.refusal_kinds<24){auto& r=g_nb.refusals[g_nb.refusal_kinds++];std::snprintf(r.why,sizeof r.why,"%s",why);r.n=1;}
}

inline void native_reject(std::atomic<uint64_t>& counter,const char* why){
    counter.fetch_add(1,std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_nb.m);std::snprintf(g_nb.reason,sizeof g_nb.reason,"%s",why);
    native_refusal_locked(why);
}

void native_delivery_submitted(bool producer_order,const char* refusal,uint32_t later_writes,uint64_t frame);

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
    std::array<na::recordings::RecordingLease, 16> descriptor_uses;
    struct Mark{uint64_t frame=0;uint32_t value=0;bool submitted=false;na::recordings::RecordingLease lease;};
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

extern DeliveryProbe& g_probe;
bool probe_mark(ID3D12GraphicsCommandList* l,ID3D12Resource* dest,uint32_t view_format,uint64_t frame);
bool probe_verify_mark(ID3D12GraphicsCommandList* l,ID3D12Resource* dest,uint32_t view_format,uint64_t frame,const NativeCrossing& c,bool render_target=false);

inline void probe_submitted(uint64_t frame,bool ok){
    std::lock_guard<std::mutex> lock(g_probe.m);
    for(auto& x:g_probe.marks)if(x.frame==frame){x.submitted=ok;}
}

void probe_stats(char* out,size_t n);
void reason(const char* r);
extern uint64_t g_last_fold_frame;
extern std::atomic<uint64_t> g_folded_nvidia_pairs;
extern std::atomic<uint64_t> g_fold_delivered_frames;

// Our anti-aliased picture for this frame has gone to the graphics card. Every hand-over path says so here,
// so none can leave out telling the game's-own-MSAA guard (game_msaa.hpp) that a replacement arrives.
inline void picture_submitted(uint64_t frame)
{
    g.submitted_frame = frame;
    if (frame == g.clock.Drawing()) g.clock.HandedOver();
    na::observe::DrawReplayDelivered(frame);
    na::game_msaa::Delivered();
}

int camera_setting(); // below
extern uint64_t g_full_scan_frame;
extern uint64_t g_camera_ticks;
void committed_sources(const PendingHistory& p);
D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, UINT before, UINT after);

inline D3D12_RESOURCE_BARRIER uav_barrier(ID3D12Resource* r)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = r;
    return b;
}

// Appends a transition unless the states are equal.
inline void add(std::vector<D3D12_RESOURCE_BARRIER>& v, ID3D12Resource* r, UINT before, UINT after)
{
    if (before != after) v.push_back(transition(r, before, after));
}

// One subresource only (the scene's mip / slice; the rest of the texture is never touched).
inline void addsub(std::vector<D3D12_RESOURCE_BARRIER>& v, ID3D12Resource* r, UINT sub, UINT before, UINT after)
{
    if (before == after) return;
    D3D12_RESOURCE_BARRIER b = transition(r, before, after);
    b.Transition.Subresource = sub;
    v.push_back(b);
}

inline void flush(ID3D12GraphicsCommandList* l, std::vector<D3D12_RESOURCE_BARRIER>& v)
{
    if (!v.empty()) l->ResourceBarrier(static_cast<UINT>(v.size()), v.data());
    v.clear();
}

bool texture(UINT w, UINT h, DXGI_FORMAT fmt, bool uav, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out);
DXGI_FORMAT typed(DXGI_FORMAT f);

inline bool uav_store(DXGI_FORMAT fmt)
{
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{};
    fs.Format = fmt;
    return SUCCEEDED(g.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) &&
           (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;
}

inline bool is_float_color(DXGI_FORMAT f)
{
    return na::color::IsFloatScene(f);
}

extern std::atomic<int> g_debug_view;

bool debug_record(ID3D12GraphicsCommandList* l, int mode, ID3D12Resource* out, DXGI_FORMAT out_format, uint32_t ow, uint32_t oh,
                  uint32_t rw, uint32_t rh, uint32_t slot);

extern sharpen::Pass g_sharpen;

inline bool sharpen_dispatch(ID3D12GraphicsCommandList* list, ID3D12Resource* input,
                      ID3D12Resource* output, uint32_t w, uint32_t h, uint32_t strength,
                      DXGI_FORMAT format, UINT slot, sharpen::Values values = sharpen::Values::AsStored, bool keep_alpha = false,
                      uint32_t color_strength = UINT32_MAX)
{
    return sharpen::Record(g.device.Get(), g_sharpen, list, input, output, w, h,
                           strength, format, slot, 2 * kRing, values, keep_alpha, color_strength);
}

extern sharpen::Picture g_sharpen_stretched;
bool jshift_target(ComPtr<ID3D12Resource>& tex, uint32_t w, uint32_t h, DXGI_FORMAT f);

bool jshift_dispatch(ID3D12GraphicsCommandList* l, ID3D12Resource* in, ID3D12Resource* out, uint32_t w, uint32_t h, DXGI_FORMAT f,
                     float jx, float jy, UINT slot);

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
};
extern FoldPass g_fold;

na::taa::SampleAsk taa12_ask();

// Whether the coming frame's picture gets any sample of ours.
inline bool taa12_ours()
{
    if (g_taa12_quiet.load(std::memory_order_relaxed)) return false; // the game's own shift is being measured without ours
    if (!(g_taa12_share.load(std::memory_order_relaxed) & 0xff)) return true; // no TAA of the game in use: all of ours
    const auto a = taa12_ask();
    return na::taa::OurShare(a, 0) > 0 || na::taa::OurShare(a, 1) > 0 || (a.CouldFill() && g_taa12_foretold.load(std::memory_order_relaxed));
}

na::taa::OwnSample taa12_own(uint64_t frame, double qx, double qy); // ours for `frame`, in pixels
inline na::fold::Mode fold_frame_mode() { return g_fold.frame_mode; }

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
inline neural_alias::JitterSample jitter_sample(uint32_t phase, uint32_t period)
{
    return neural_alias::scene_jitter(phase, period,
        na::settings::Get().j2_jitter_r2.load(std::memory_order_relaxed) != 0, na::dlss::UsingFsr316(),
        na::settings::Get().j2_preset.load(std::memory_order_relaxed));
}

inline uint32_t jitter_phases()
{
    // A previous Present's output width survives a switch back to Fold. Only
    // the active presenter can own this cycle, including the first scaled frame.
    if (const auto level = SmallWindowLevel()) return na::fold::JitterCycle(level);
    const uint32_t phases = g.ow && g.rw ? JitterPhasesFor(g.rw, g.ow) : kDlaaJitterPhases;
    return na::fold::JitterPhases(g_fold.spacing, phases);
}

// VARIANT: camera/optional
// [j2] camera: 1 = a found scene camera is used and a frame without one is no longer left alone,
// 0 = never look for one, 2 = a camera is required (the behaviour before 2026-11-16).
// camera/endless-search-stops: 0 too once the Referee has stopped a search that never settled.
inline int camera_setting()
{
    return na::referee::EffectiveCamera(na::settings::Get().j2_camera.load(std::memory_order_relaxed));
}

// Viewport jitter ([j2] viewport_jitter): real samples through the game's own viewports. Without a
// camera there is no matrix to carry a sample, so the viewports carry it: always with the camera
// never looked for, and otherwise from the frame after one delivered with no camera until the
// frame a camera is delivered with again (DLAA without a sample is hardly DLAA).
inline bool vpj_mode()
{
    return na::settings::Get().j2_viewport_jitter.load(std::memory_order_relaxed) != 0 || camera_setting() == 0 || g.no_camera_last;
}

void depth_evidence_want(bool on);

inline na::native11::DepthEvidence depth_facts(const na::observe::DepthWriteEvidence& seen)
{
    na::native11::DepthEvidence de{};
    de.less = seen.less; de.greater = seen.greater; de.equal = seen.equal; de.other = seen.other;
    de.clears = seen.clears; de.clear = seen.clear; de.clear_mixed = seen.clear_mixed;
    return de;
}

inline bool window_now()
{
    return g.win.engaged && g.frame >= g.win.engage_frame && g.win.ew && g.win.eh;
}

// This frame's scene was drawn into the corner (J1 wrote the windowed camera this frame).
inline bool window_frame_now()
{
    return g.jit.windowed && g.jit.frame == g.frame && g.win.last_frame == g.frame && g.jit.ew && g.jit.eh;
}

extern std::mutex g_cam_pub_m;
extern uint64_t g_cam_pub[64];
extern size_t g_cam_pub_n;
extern int64_t g_cam_pub_param;
extern bool g_cam_pub_table;
extern int64_t g_cam_pub_offset;
extern bool g_cam_pub_geo_valid;
extern na::camera::VpGeometry g_cam_pub_geo;

// A camera block's bytes hold a VP + inverse at the learned offset: start this frame's jitter.
// Last main camera the jitter started from (a block outside the learned camera
// slot may start a frame only if it shows that same camera, not a light's).
struct JitterCamera { bool valid = false; na::camera::VpGeometry geo{}; int hand = 0; };
extern JitterCamera g_jit_cam;

// Winding of a ViewProjection: the sign of the determinant of its x, y and w rows (3x3 part).
// A mirrored camera (a planar water / mirror reflection) has the opposite winding of the main
// camera in every engine, whatever its own convention (left- or right-handed): a universal
// tell, used once the main camera is known.
inline int handedness(const na::camera::Matrix& m)
{
    const double a = m[0], b = m[1], c = m[2], d = m[4], e = m[5], f = m[6], g3 = m[12], h = m[13], i = m[14];
    const double det = a * (e * i - f * h) - b * (d * i - f * g3) + c * (d * h - e * g3);
    return det > 0 ? 1 : det < 0 ? -1 : 0;
}

inline void remember_main_camera(const na::camera::Matrix& m)
{
    g_jit_cam.valid = na::camera::DecomposeViewProjection(m, g_jit_cam.geo);
    g_jit_cam.hand = handedness(m);
    std::lock_guard<std::mutex> lock(g_cam_pub_m);
    g_cam_pub_geo_valid = g_jit_cam.valid;
    g_cam_pub_geo = g_jit_cam.geo;
}

void jitter_batch(ID3D12CommandList* const* lists, UINT count);
void count_post_dlaa(ID3D12CommandList* const* lists, UINT first, UINT count, na_object_id depth_id);

// This frame's camera: a constant buffer holding a perspective ViewProjection
// together with its inverse, bound in this batch up to the scene list. Root CBVs
// and CBVs reached through descriptor tables both count (Anno binds its camera
// through a table). Lists that use the scene depth are searched first, then the
// rest; within that, the binding slot that held the camera last time leads, then the block
// that stayed bound longest (observe/bind_time.hpp). full: lists that bound more than is kept.
struct CamDiag {
    size_t lists=0,full=0,binds=0,blocks=0,read=0,vp=0,cands=0;
    size_t learned_seen=0,learned_bounds=0,learned_shape=0,learned_inverse=0;
};
extern CamDiag g_cd;

extern std::atomic<bool> g_camera_input_diagnostic;

na::wwii::SceneCameraReceipt wwii_scene_camera(ID3D12CommandList* list, uint64_t color,
                                              uint64_t depth, uint32_t writes);

extern bool g_injected;

// VARIANT: camera/scene-pair-ranking
struct SceneBallot {
    na::camera::scene::Selector selector;
    uint64_t frame = 0, source = 0;
    na::camera::Matrix winner{};
    bool withhold = false, contested = false;
    std::array<na::camera::scene::Key,4> bindings{};
    unsigned count = 0;
};
extern SceneBallot g_ballot;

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

extern SmearTest g_smear;
inline int smear_mode() { return g_smear.running ? g_smear.mode : -1; }
void smear_step();
bool smear_ones(ID3D12GraphicsCommandList* l, uint32_t rw, uint32_t rh);

bool find_camera(ID3D12CommandList* const* lists, UINT scene, na_object_id depth_id, na::camera::Matrix* vp, bool* reversed,
                 na::j2::InterloperFilter* judged);

inline na::motion::Mat4 to_mat4(const na::camera::Matrix& m)
{
    na::motion::Mat4 r{};
    for (int i = 0; i < 16; ++i) r.m[i] = static_cast<float>(m[i]);
    return r;
}

void note_late_writer(ID3D12CommandList* list, uint64_t color, uint32_t skip_writes, uint32_t where, uint32_t writes);
extern std::mutex g_latch_retry_m;
extern na::door::Door g_latch_retry;
extern bool g_latch_retryable;

inline void note_retryable_latch(const char* what)
{
    std::lock_guard<std::mutex> lock(g_latch_retry_m);
    g_latch_retry.Fail(GetTickCount64());
    g_latch_retryable = true;
    na::eventlog::Emit("j2_session", "stopped what=\"%s\" failures_in_a_row=%u next=\"%s\"", what, g_latch_retry.Failures(), g_latch_retry.Next());
}

// WWII p7632 (2026-11-09): once inline DLAA engaged, the ResourceBarrier hook that calls this
// went from 2 us to ~100 us per call (250-620 ms/s of the translator thread; fps 105 -> 25-37).
// Per-phase wall time of this callback, windowed per status line (j2_inline_cost), so the
// expensive phase is named instead of inferred. A few calls per frame; two clock reads each phase.
enum InlineCostPhase : uint32_t { kIcPre = 0, kIcLock, kIcQuery, kIcMatch, kIcRecord, kIcAfter, kIcCamera, kIcEvaluate, kIcSetup, kIcCopies, kIcFlow, kIcTextures, kIcGameMotion, kIcMotion, kIcAO, kIcFinish, kIcCount };

extern std::atomic<uint64_t> g_ic_ticks[kIcCount], g_ic_calls, g_ic_deep, g_ic_max;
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

inline thread_local InlineCost* t_ic = nullptr; // record()'s camera search and DLSS evaluate split out of "record"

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
    uint64_t doubt = 0; // sharpness: Doubt before it was taken
    na::recordings::RecordingLease lease; // the recording that copies them; it keeps the buffers and pictures alive:
    std::shared_ptr<std::vector<ComPtr<ID3D12Resource>>> keep; // these
    TaaBoxes12 input, scene, out[na::taa::PictureCheck::kMaxSlots];
};

struct TaaObserver12 {
    std::mutex m;
    na::taa::FrameRecord rec;
    na::taa::TemporalPasses passes;
    na::taa::GameShift shift;
    na::taa::ShiftForecast forecast; // of that shift, for our own sample
    na::taa::FillReport fill;        // what the log says of it
    na::taa::Schedule schedule{4};
    na::taa::SceneSize scene_size;
    uint32_t drawn[2] = {0, 0}; // the part of the scene picture drawn on camera_frame (dynamic resolution)
    bool resized = false;      // it changed on this frame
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
    TaaShot12 sharp;              // apart: how sharp the pass's picture is
    na::taa::SharpnessWatch watch;
    struct Motion { uint64_t id = 0; uint32_t view_format = 0; };
    Motion motion[na::j2::game_motion::kCandidates]; // the pictures of a motion format the pass last read, as it read them,
    uint64_t motion_frame = 0;  // on this frame
    bool motion_turns = false;  // not the same ones on every frame: before the pass, which one is next is not known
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
    uint64_t finished_by = 0;     // the pass whose own output DLAA was given (SampleAsk::finished), until another is found
};

extern TaaObserver12& g_taa12;
inline na::taa::Way taa12_way() { return na::taa::Way(g_taa12_way.load(std::memory_order_relaxed)); }

// The scene is handed over only at the game's temporal pass: every other hand-over waits. A frame whose pass never comes
// gets no DLAA, and after a few of those DLAA goes back to the ordinary hand-over.
inline bool taa12_holds() { return taa12_way() >= na::taa::Way::Cover; }

void taa12_camera(ID3D12CommandList* const* lists, UINT scene, na_object_id color_id);

// A picture was drawn with a sample chosen for the game's next shift: how far off the place it landed, in pixels.
inline void taa12_landed(double x, double y)
{
    std::lock_guard<std::mutex> l(g_taa12.m);
    g_taa12.forecast.Landed(g.frame, (std::max)(std::fabs(x), std::fabs(y)));
}

// DLAA is switched off (in the menu, or for the Loupe's picture without it): the game runs as it is, and nothing here is
// searched, traced or left out. What was learned stays for when it is on again.
inline bool taa12_off() { return !na::settings::EffectsReady() || !g.enabled.load(std::memory_order_relaxed) || Paused(); }

uint64_t taa12_present();

// g_trace.m held: whether `frame` falls in a window (the trace is armed two presents ahead: the first armed
// frame holds lists recorded before arming and is dropped).
inline bool taa12_due(uint64_t frame)
{
    std::lock_guard<std::mutex> l(g_taa12.m);
    return g_taa12.schedule.Trace(frame);
}

bool taa12_feed(uint64_t now, uint64_t presented, uint64_t color, uint64_t depth, uint32_t w, uint32_t h);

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
        uint32_t view_format = 0; // as the pass writes it
    };
    Out out[na::taa::PictureCheck::kMaxSlots]; // DLAA's picture goes into each
    uint32_t outs = 0, w = 0, h = 0, format = 0;
    ComPtr<ID3D12Resource> input;              // the picture it blends, when that is not the scene picture
    uint64_t input_id = 0;
    bool input_is_scene = true, cover = false;
    bool whole = false;                        // the pass writes all of its picture
    bool listen = false;                       // the pass keeps the screen, DLAA's picture is only looked at (core/taa_sharpness.hpp)
};

inline thread_local const TaaPlace12* t_taa12_place = nullptr; // this record() is at the game's temporal pass

// DLAA's picture is in the target of a render pass about to begin: that pass's first draw must be the game's temporal
// pass, and is left out.
struct TaaPending12 { uint64_t list = 0, recording = 0, target = 0, frame = 0; };

inline thread_local TaaPending12 t_taa12_pending;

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

inline thread_local TaaPassNow12 t_taa12_now;

// g.m held: the tables DLAA's place was read from at recording, checked when the list is submitted: the GPU reads them
// then, not when the operation was recorded (taa12_submitted).
struct TaaCommit12 {
    uint64_t list = 0, recording = 0, frame = 0;
    std::shared_ptr<na::observe::NativeOperation> op;
    struct Out { uint32_t descriptor; uint64_t id; };
    std::vector<Out> outs;
};
extern TaaCommit12 g_taa12_commit;

DXGI_FORMAT taa12_copy_family(DXGI_FORMAT f);

// The format DLAA writes its picture in for the pass's output, given that output's view: the stored values are the same
// ones, so an encoded (sRGB) view's picture is written as stored.
inline DXGI_FORMAT taa12_store_format(uint32_t view)
{
    const DXGI_FORMAT f = typed(DXGI_FORMAT(view));
    return f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? DXGI_FORMAT_R8G8B8A8_UNORM : f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ? DXGI_FORMAT_B8G8R8A8_UNORM : f;
}

// g_taa12.m held: a refusal at the hand-over on an engaged frame, for the window line.
inline void taa12_refused(const char* why) { g_taa12.ledger.Refused(g.frame, why); }

void taa12_scene_boxes(ID3D12GraphicsCommandList* l, const double ours[2]);
void taa12_submitted();
void taa12_frame_end(uint64_t frame);
void taa12_reset();

// record() (g.m held): the game's sample shift on this frame and what is told of it.
struct TaaTold12 {
    na::taa::Way way = na::taa::Way::None;
    bool read = false;        // the game's shift on this frame is known
    bool in_constants = false; // read in the game's constants (else foretold, or from the camera)
    bool unread = false;      // it shifts, but the shift on this frame is not known
    bool in_camera = false;   // the camera the motion path reads holds it
    bool other_camera = false; // that camera is another picture's, or it is not known yet whether it holds the shift: this one is measured (core/temporal_aa.hpp MotionCamera)
    bool by_viewport = false; // the game moves its viewport, not its positions
    bool resolved = false;    // the scene picture comes out of the game's own pass: no shift is left in it
    double game[2] = {0, 0};  // pixels
    double held[2] = {0, 0};  // the part of it in that camera's matrix (another one where it came from another picture's block)
    // The part of it the picture given to DLAA still has.
    double told(int k) const { return way != na::taa::Way::None && read && !resolved ? game[k] : 0.0; }
};

const char* taa12_told(TaaTold12& t, uint64_t color_id, const na::camera::Matrix* camera, const double ours[2], uint32_t w, uint32_t h, bool place);
void taa12_deliver(ID3D12GraphicsCommandList* l, std::vector<D3D12_RESOURCE_BARRIER>& b, const TaaPlace12& place, ID3D12Resource* picture, UINT state);

// DLAA was recorded with the game's TAA in use (`ok`), or DLSS refused the frame: for the frame's end.
inline void taa12_ran(const TaaTold12& told, const TaaPlace12* place, bool ok)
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
            na::j2::flow::Ticket* flow_ticket = nullptr, bool flow_pair_ok = false, bool repeat_only = false);

const SceneInput* pick_producer_locked(uint64_t color,uint64_t depth,ID3D12CommandQueue* queue,
                                       ID3D12CommandList* const* lists,UINT count,UINT at,bool allow_unsubmitted=false);

void handover_before_pass(ID3D12GraphicsCommandList* l, na::observe::ShaderOperationHook::RenderPassStart& p) noexcept;
bool taa12_before_pass(ID3D12GraphicsCommandList* l, const na::observe::ShaderCall& call) noexcept;
void taa12_after_pass(ID3D12GraphicsCommandList* l) noexcept;

int record_deferred_native(ID3D12CommandQueue* queue, ID3D12CommandList* const* lists, UINT count,
                           ID3D12GraphicsCommandList** ours, PendingHistory& pending);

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

int record_between_consumer(ID3D12CommandList* const* lists, UINT count,
                            uint64_t color, uint64_t depth,
                            ID3D12GraphicsCommandList** ours, PendingHistory& pending,
                            bool trial, UINT after_last_write);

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
    na::door::Door init_door, hud_door, paste_door; // a set-up that failed is tried again (core/door.hpp)
    bool ok = false;
    ComPtr<ID3D12Resource> sharp; // sharpening target at output size (UNORDERED_ACCESS between uses)
    uint32_t sharp_w = 0, sharp_h = 0;
    DXGI_FORMAT sharp_f = DXGI_FORMAT_UNKNOWN;
    // HUD separation (render-small): which pixels are the game's HUD, kept out of DLSS and
    // upscaled by NIS instead. prev = last presented small frame (NON_PIXEL_SHADER_RESOURCE),
    // hud = per-pixel evidence 0..1 (R32F, UAV), mask = its 3x3 dilation (R16F, UAV between
    // uses), hudup = NIS-upscaled frame at output size (RGBA16F, UAV between uses).
    bool hud_ok = false;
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
    na::fg::SmallHud split; // measures the split and asks the shared search about it
    ComPtr<ID3D12Resource> keep_hudfree[kRing];
};
extern SmallRing g_small;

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

bool hud_init();

void hud_pass(ID3D12GraphicsCommandList* l, int pass, uint32_t slot, ID3D12Resource* const srv[3], const DXGI_FORMAT sf[3],
              ID3D12Resource* const uav[3], const DXGI_FORMAT uf[3], const uint32_t k[8], uint32_t gx, uint32_t gy);

bool small_init(ID3D12CommandQueue* q);
bool small_idle(); // the graphics card has finished every upscale given at Present
void InstallScreenDiscovery();
bool live_hud_frame(ID3D12Resource* frame);
bool live_hud_learn(uint64_t shown, const NativeExtent& shown_size);
} // namespace dlaa12
using namespace dlaa12;

} // namespace na::j2
