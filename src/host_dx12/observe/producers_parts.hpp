// What the producers*.cpp files share: what is known about each DirectX 12 object and command list of the game.
// Nobody else includes this; everybody else uses producers.hpp.
#pragma once
#include "host_dx12/native_present/fullscreen_gate.hpp"
#include "host_dx12/nr/fg_states.hpp"
#include "host_dx12/game_msaa.hpp"
#include "host_dx12/background/efficiency.hpp"
#include "core/door.hpp"
#include "core/dxbc_centroid.hpp"
#include "core/screen_depth_reader.hpp"
#include "core/small_draw_cover.hpp"
#include "core/laid_over_census.hpp"
#include "host_dx12/observe/small_cover.hpp"
#include "core/submission_order.hpp"
#include "core/replay_budget.hpp"
#include "core/replay_copies.hpp"
#include "core/replay_match.hpp"
#include "core/replay_movers.hpp"
#include "core/anisotropic_auto.hpp"
#include "core/temporal_jitter.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/referee_ledger.hpp"
#include "host_dx12/diag/vram_ledger.hpp"
#include "host_dx12/observe/producers.hpp"

#include <optional>
#include <utility>
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "queue_occurrences.hpp"
#include "host_dx12/j2/insertion_trace.hpp"
#include "host_dx12/observe/texture_operation.hpp"
#include "host_dx12/observe/operation_snapshot.hpp"
#include "host_dx12/observe/shader_dimensions.hpp"
#include "host_dx12/observe/pipelines_ahead.hpp"
#include "host_dx12/observe/cpu_split.hpp"
#include "host_dx12/observe/reader_slots_lock.hpp"
#include <tuple>
#include <deque>
#include <functional>
#include <string>
#include <algorithm>
#include <array>
#include <system_error>
#include <chrono>
#include <condition_variable>
#include <thread>
#include <initializer_list>
#include <type_traits>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <memory>
#include <mutex>
#include <unordered_set>
#include "core/referee_coverage.hpp"
#include <shared_mutex>
#include <unordered_map>
#include <vector>

#include "host_dx12/hooking/nested_submission.hpp"
#include "host_dx12/hooking/variant_registry.hpp"
#include "host_dx12/hooking/vtable_hook.hpp"
#include "host_dx12/host_observe_internal.hpp"
#include "host_dx12/host_observe_samples.h"
#include "host_dx12/observe/d3d12_slots.hpp"
#include "core/replay_depth.hpp"
#include "core/replay_viewport.hpp"

#define NA_ORIG(name, ret, ...) using name##_fn = ret(STDMETHODCALLTYPE*)(__VA_ARGS__); name##_fn o_##name = nullptr
#define NA_ORIG_SHARED(name, ret, ...) using name##_fn = ret(STDMETHODCALLTYPE*)(__VA_ARGS__); extern name##_fn o_##name

namespace na::observe {

namespace producers12 {
namespace sl = na::observe::slots;
extern std::atomic<uint64_t> g_comparison_recording, g_comparison_next;

struct QueueState {
    std::atomic<uint32_t> comparison_work{0};
    std::atomic<uint64_t> comparison_epoch{0};
    QueueOccurrences occurrences;
    // C9B-R3: each observed submission on this queue holds this from ExecuteBegin to the end of the host copy that may
    // follow, unless it is nested in another one or has waited too long (core/submission_order.hpp).
    na::SubmissionOrder order;
};

struct DescHeap;
extern std::atomic<uint64_t> g_vpj_recordings;
extern std::atomic<bool> g_vpj_ever;
extern std::atomic<uint32_t> g_coarse;
extern std::atomic<bool> g_coarse_ever;
extern std::atomic<uint64_t> g_coarse_draws, g_coarse_sets, g_coarse_restores, g_coarse_unavailable;

// What the most recent recording pinned for its scene draws: the sample, the depth it drew into and
// whether its one full-size viewport was widened (that is part of where the picture landed).
struct VpjPinned { uint64_t depth = 0; SceneViewportSample viewport; };

extern std::atomic<float> g_vpj_border;
extern std::mutex g_vpj_pinned_m;
extern VpjPinned g_vpj_pinned;
extern ResolvedRaster g_vpj_submitted;
extern std::atomic<uint32_t> g_vpj_submitted_rev;
extern std::atomic<bool> g_de_on;

struct DepthWrites {
    uint64_t depth = 0;             // the scene depth these facts are about (0 = none yet)
    uint32_t less = 0, greater = 0, equal = 0, other = 0, clears = 0, clear_bits = 0;
    bool clear_mixed = false;
    void select(uint64_t d) { if (depth != d) { *this = DepthWrites{}; depth = d; } }
    void write(uint64_t d, uint32_t func, uint32_t draws = 1)
    {
        select(d);
        (func == D3D12_COMPARISON_FUNC_LESS || func == D3D12_COMPARISON_FUNC_LESS_EQUAL ? less
         : func == D3D12_COMPARISON_FUNC_GREATER || func == D3D12_COMPARISON_FUNC_GREATER_EQUAL ? greater
         : func == D3D12_COMPARISON_FUNC_EQUAL ? equal : other) += draws;
    }
    void clear(uint64_t d, float value)
    {
        select(d);
        uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof bits);
        if (clears && clear_bits != bits) clear_mixed = true;
        clear_bits = bits;
        ++clears;
    }
};

// Units of a packed viewport offset. 1/16384 px (was 1/65536, which stopped at half a pixel): the
// folded-shading modes move the scene by up to a whole pixel (core/fold_shading.hpp).
constexpr float kVpjUnits = kSceneViewportJitterUnits;

inline float vpj_axis(uint64_t v, unsigned shift) { return static_cast<float>(static_cast<int16_t>(static_cast<uint16_t>(v >> shift))) / kVpjUnits; }
enum ComparisonWork : uint32_t { SceneDraw = 1, Unqualified = 2 };

// VARIANT: referee/dx12-draw-runs ([diagnostics] dx12_draw_runs, on)
// The first locked instruction after the driver recorded a draw or a bind waits for the driver's own writes: 50-55 ns
// against 5-7 for the ones behind it (2026-12-24, 11,200 draws: 1.2 of 9.8 ms a picture on that one instruction).
// So calls that change no answer are written down here, without a lock, by the thread that records the list, and are
// filed many at a time, in their order, before anything else looks at the recording (list_state_locked).
//  - A bind of constants, an index or a vertex buffer: always, it asks nothing.
//  - A draw: only when the draw before it was looked at in full, nothing was set on the list since, and nothing the
//    answers depend on outside the list has moved (RunGlobals). Never compared with an earlier picture.
//    While object motion runs, also only when that would not replay it: refused for what is set on the list, as the draw
//    before it was, or, by the counts and the buffers read, left out by the budget (ReplayRun) or as one of several of
//    its kind in this picture (g_rp_settled).
struct RunGlobals {
    uint64_t depth = 0, color = 0, sample = 0, revision = 0, replay = 0;
    const void* hooks = nullptr;
    uint32_t derived = 0, submitted = 0, rate = 0, flags = 0, side = 0;
    bool Same(const RunGlobals& o) const
    {
        return depth == o.depth && color == o.color && sample == o.sample && revision == o.revision && replay == o.replay &&
               hooks == o.hooks && derived == o.derived && submitted == o.submitted && rate == o.rate && flags == o.flags && side == o.side;
    }
};

// What object motion (replay_after_draw) says of the draws that follow one it was asked about, as long as only constants
// and buffers are set between them.
enum class ReplayRun : uint8_t { Ask, Refused, FrameFull, Budget };

// What the full look at a draw found (this thread's last one).
struct RunNote {
    bool viewport = false, reads = false; // that part would find the same again
    bool mesh_only = false;               // ...for a mesh; a draw of two triangles or fewer asks other questions
    bool scene = false;                   // it counted as a draw on the scene's sample
    bool depth_write = false;             // it counted as depth-direction evidence, with this comparison
    bool filter_skip = false;             // the read filter answered for it
    uint32_t depth_func = 0;
    uint64_t pipeline = 0;
    ReplayRun replay = ReplayRun::Ask;
    std::atomic<uint64_t>* replay_refusal = nullptr; // Refused: where that is counted
    na::replay_budget::FrameRule replay_rule;        // Budget: this frame's
    const void* replay_pso = nullptr;
    bool replay_kinds = false; // its kind was looked up (g_rp_copies): that of the draws after it can be asked with these
    uint64_t replay_vs = 0;
    uint32_t replay_width = 0, replay_height = 0;
};

// The buffers draws read, as ListState holds them, with those bound by the calls written down since.
struct ReadBuffers {
    uint64_t vertex[32]{}, index = 0;
    uint32_t vertex_mask = 0;
    bool index_known = false;
};

struct RecordedRun {
    enum Kind : uint8_t { Draw, DrawIndexed, ConstantView, Constants, IndexBuffer, VertexBuffer };
    struct Call {
        Kind kind = Draw;
        uint8_t count = 0; // of constants; a draw: 1 when object motion left it out as one of several of its kind
        uint32_t param = 0, dest = 0;
        uint64_t a = 0, b = 0;
        uint32_t data[4]{};
    };
    static constexpr uint32_t kMax = 64;
    std::atomic<const void*> owner{nullptr}; // the thread whose calls these are
    uint32_t n = 0;
    bool same_draw = false; // a further draw finds what `globals` and `note` say
    RunGlobals globals;
    RunNote note;
    ReadBuffers reads; // good while note.replay is Budget or note.replay_kinds is set
    Call calls[kMax];
};

struct ListState {
    std::atomic<uint64_t> comparison_epoch{0};
    bool comparison_scene = false; // under bind_m
    uint32_t list_type=NA_UNKNOWN_U32; // immutable creation metadata
    std::atomic<uint8_t> centred_samples{0}; // referee/centred-samples: the sample count whose positions this recording holds at the centre
    // The scene depth this recording draws under those positions and has not settled yet (centred_settle), and the one
    // it moved out of its depth state itself.
    std::atomic<uint64_t> centred_unsettled{0}, centred_moved_out{0};
    std::atomic<uint64_t> centred_resume{0}; // settled when the positions were left for a moment; drawn again once they are back
    std::atomic<uint64_t> generation{0};
    std::atomic<bool> generation_known{false};
    std::atomic<uint64_t> op_index{0};
    static constexpr uint8_t kTailWatched = 1, kTailChanged = 2, kTerminalCopy = 4;
    std::atomic<uint8_t> work_tail{0};
    na_object_id copy_source = 0, copy_destination = 0; // under bind_m
    void NoteWork() {
        const auto tail = work_tail.load(std::memory_order_relaxed);
        if (tail & (kTailWatched | kTerminalCopy))
            work_tail.store((tail & (kTailWatched | kTailChanged)) ? kTailChanged : 0, std::memory_order_relaxed);
    }
    std::atomic<bool> recording_observed{false}; // this recording began under observation
    std::atomic<bool> coverage_complete{false};  // the list's current table is fully hooked
    // C9: constant-data bindings of the current recording, snapshotted at submission.
    struct Binding {
        uint32_t kind = 0, param = 0, compute = 0, size = 0;
        uint64_t op_index = 0, offset = 0;
        na_object_id resource = 0; // 0 = unresolved
        bool range_truncated = false; // the table range had more descriptors than were expanded
    };
    std::mutex bind_m;
    std::vector<Binding> bindings;
    const void* root_sig[2] = {nullptr, nullptr}; // graphics, compute (recording thread)
    // root_table: the bound root signature's registry entry, reused while the same signature stays
    // bound and no object retired (g_retire_gen); std::unordered_map nodes never move otherwise.
    const void* rs_key[2] = {nullptr, nullptr};
    const void* rs_obj[2] = {nullptr, nullptr};
    uint64_t rs_gen[2] = {0, 0};
    // The bound pipeline's registry entry, reused the same way (pso_obj_locked; under g_m + bind_m).
    const void* pso_key = nullptr;
    const void* pso_obj = nullptr;
    uint64_t pso_gen = 0;
    // C9b: explicit transitions recorded in this recording, in order (under bind_m).
    struct StateNote {
        na_object_id resource;
        uint32_t subresource; // D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES or one
        uint32_t state_after;
    };
    std::vector<StateNote> states;
    bool evidence_complete = true; // C9B-R4: no truncated batch / overflow in this recording (under bind_m)
    // G3-06 review: resources this recording references (render/depth targets,
    // clears, copies, resolves, barriers), under bind_m. A carried state is
    // only used for a resource the submitted work references (the application
    // must keep it alive until that work runs); copy-queue submissions decay
    // every resource they reference. Bounded; overflow clears uses_complete.
    std::vector<na_object_id> uses;
    bool uses_complete = true;
    bool uses_sorted = false; // compact once at capacity, then bounded membership/insertion
    // (render target, depth target or 0) per OMSetRenderTargets in this recording, in order (under bind_m).
    struct Target {
        na_object_id rt = 0, ds = 0;
        uint32_t rt_sub = 0; // the render-target view's first subresource (mip + slice); NA_UNKNOWN_U32 if not one slice
        uint32_t ds_sub = 0; // the depth view's first subresource, likewise
        bool same(na_object_id r, na_object_id d) const { return rt == r && ds == d; }
    };
    std::vector<Target> targets;
    na::j2::InsertionTrace insertion;
    // Explicit bounded SRV-table observations are a pass-order hint, not proof
    // of a particular AA shader or a requirement for DLAA eligibility.
    std::vector<na_object_id> sampled_textures;
    // This is historical membership, not the live binding state. A range which
    // was already recorded at the same descriptor revision adds no information.
    struct SampledRange { na_object_id heap=0; uint64_t first=0,revision=0; uint32_t count=0; };
    SampledRange sampled_ranges[16]{};
    uint32_t sampled_range_next=0;
    std::vector<na_object_id> cleared; // render targets this recording cleared (ClearRenderTargetView)
    // Inline insertion (J2): the game's pipeline state in this recording, so host
    // work recorded INTO the game's list can hand the list back exactly as the game
    // left it. Written by the recording thread's observers (host calls are not
    // observed), under bind_m.
    struct RootArg {
        uint8_t type = 0; // 0 unset, 1 table, 2 CBV, 3 SRV, 4 UAV, 5 constants
        uint64_t value = 0;
        std::vector<uint32_t> consts;
    };
    ID3D12PipelineState* pso = nullptr;
    ID3D12DescriptorHeap* heaps[2] = {nullptr, nullptr};
    DescHeap* heap_metadata[2]{}; // borrowed only under g_m, invalidated by heap_registry_revision
    uint64_t heap_metadata_revision=0;
    uint32_t nheaps = 0;
    uint64_t read_revision[2]{};
    struct ShaderReads {
        uint64_t state_revision=0,registry_revision=0,color=0;
        na_object_id srvs[16]{},uav=0;
        uint32_t count=0;uint8_t color_srvs=0;bool valid=false;
    } shader_reads[2];
    std::vector<RootArg> args[2]; // [graphics, compute], by root parameter
    na_object_id cur_rt = 0, cur_ds = 0; // currently bound first render target / depth
    na_object_id last_draw_rt = 0; // actual draw evidence survives OM unbinding
    na_object_id cur_rts[8] = {};
    uint32_t cur_nrt = 0;
    // VARIANT: jitter/shader-depth-readers
    // Per recording: the first target last examined as a possible depth-like layer, and the last
    // answer to "does this draw's shader read a layer".
    na_object_id vpj_layer_seen_rt = 0;
    uint32_t vpj_layer_seen_frame = 0;
    struct VpjLayerRead {
        uint64_t state_revision = 0, registry_revision = 0;
        uint32_t frame = 0, count = 0;
        std::array<na_object_id, 4> layers{};
        bool valid = false, reads = false;
    } vpj_layer_read;
    // VARIANT: jitter/small-scene-overlays: the last answer to "does this draw read a picture of the frame".
    struct FramePictures { uint64_t state_revision = 0, registry_revision = 0; na_object_id depth = 0; bool valid = false, read = false; } vpj_frame_pictures;
    uint32_t cur_ds_sub = NA_UNKNOWN_U32, cur_rt_sub = NA_UNKNOWN_U32;
    na_object_id pending_entry = 0; // selected colour whose handoff awaits its first actual operation
    uint32_t entry_barrier=0;
    bool restorable = true;              // false after work whose state effects we cannot replay
    bool game_stream_output = false;     // a stream-output target of the game is bound now (any slot)
    D3D12_GPU_VIRTUAL_ADDRESS game_so[D3D12_SO_BUFFER_SLOT_COUNT]{};
    bool in_render_pass = false;         // between BeginRenderPass and EndRenderPass (no host copy/dispatch allowed)
    bool pass_continues = false;         // that render pass resumes another, or is suspended at its end (hooks wanted only)
    D3D12_VIEWPORT raster_viewports[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    D3D12_RECT raster_scissors[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT raster_viewport_count = 0, raster_scissor_count = 0, raster_rt_count = 0;
    D3D12_PRIMITIVE_TOPOLOGY raster_topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    bool raster_viewports_known = false, raster_scissors_known = false, raster_topology_known = false;
    bool raster_targets_known = false, raster_has_depth = false;
    bool raster_tracking = false; // latched at Reset; an Off request cannot undo restoration mid-recording
    D3D12_VERTEX_BUFFER_VIEW vertex_buffers[32]{};
    uint32_t vertex_mask=0;
    D3D12_INDEX_BUFFER_VIEW index_buffer{};
    bool index_known=false;
    float blend_factor[4]{};UINT stencil_ref=0;
    ID3D12Resource* predicate=nullptr;UINT64 predicate_offset=0;D3D12_PREDICATION_OP predicate_op=D3D12_PREDICATION_OP_EQUAL_ZERO;
    float scene_corner[2]{};         // ListSceneCorner
    float scene_extent[2]{};         // ListSceneExtent
    uint64_t scene_corner_of = 0;    // the recording it was noted in
    uint32_t active_queries=0;
    uint32_t active_pixel_counts=0;      // of those, occlusion queries: they count the pixels drawn while open
    std::vector<std::shared_ptr<const DescriptorDetails>> native_colors;
    uint64_t scissor_serial=0;
    std::shared_ptr<const DescriptorDetails> native_depth;
    int8_t mip_level = -1;               // live sampler variant latched at Reset: mip level (-1 = the game's own objects)
    int8_t af_latched = 0;               // ...and its anisotropic index (0 off, 1 4x, 2 8x, 3 16x)
    // Binds of this recording (under bind_m; added to the totals at the next Reset): twin
    // passed to the driver / the game's own object kept (sampler-independent or identical twin).
    uint32_t mip_pso_twin = 0, mip_pso_game = 0, mip_rs_twin = 0, mip_rs_game = 0;
    // Viewport jitter: our offset copies of the game's viewports are bound now (vpj_value),
    // and the value the last scene draw of this recording was drawn with (vpj_scene, 0 = none).
    ResolvedRaster vpj_resolved;
    // A new depth image in this recording cannot inherit a previous resolve.
    uint64_t vpj_cleared_depth = 0;
    bool vpj_counted_local = false, vpj_counted_submitted = false;
    bool vpj_discarded = false;
    void NewDepthImage(uint64_t depth) {
        if (!g_vpj_ever.load(std::memory_order_relaxed)) return;
        uint64_t selected = 0, color = 0;
        GetLiveSelection(&selected, &color);
        if (selected == depth) vpj_cleared_depth = depth;
        if (depth && vpj_resolved.depth == depth) vpj_resolved = {};
    }
    bool vpj_applied = false;
    uint32_t coarse_rate = 0; // the shading rate we set on this recording (0: the default, nothing to hand back)
    uint64_t vpj_value = 0, vpj_scene = 0, vpj_depth = 0;
    uint32_t vpj_scene_draws = 0; // every pinned draw, including consecutive draws with unchanged state
    float vpj_scene_border = 0.f; // widest border of the pinned scene draws, including full views followed by insets
    bool vpj_scene_mixed = false; // not one shape
    RecordedRun run; // written by the recording thread only, without a lock
    DepthWrites de; // this recording's depth-writing draws and clears of the scene depth (bind_m)
    ~ListState() { if (vpj_scene) g_vpj_recordings.fetch_sub(1, std::memory_order_release); }
};

struct VariantRecipe; // live sampler variants: see the definition

struct Obj {
    na_object_id id = 0;
    uint32_t kind = 0;
    std::vector<uint8_t> created;          // creation event, replayed by the snapshot
    std::shared_ptr<QueueState> queue;     // queues
    std::unique_ptr<ListState> list;       // command lists
    std::vector<na_root_param> root_params; // root signatures (C9 table resolution)
    std::vector<na_root_range> root_ranges;
    uint64_t root_hash = 0;                 // structural layout hash (role classes; stable across sessions)
    std::vector<ShaderDimension> dimensions;
    std::vector<ShaderResource> shader_resources;
    bool reflection_complete=false;
    bool native_hud_affine=false;
    uint8_t blend_class=0; // BlendClass (producers.hpp)
    bool stencil_cuts=false; // its stencil test may refuse pixels (jitter/small-overlays-by-cover)
    bool stencil_marks=false; uint8_t stencil_func=0; // log scene_laid_over
    bool shader_readonly=false;
    uint32_t shader_rejection=ShaderUnknown;
    bool pixel_position=false;
    uint8_t indirect_draw_kind=0; // 1 DRAW, 2 DRAW_INDEXED; no root/IA state arguments
    // Live mip bias: per-level twins of a root signature / pipeline state (index = level).
    // same[i]: the game's own object is already correct for level i (nothing to swap).
    // Immutable once published; owns a reference on every twin. A twin is never one of
    // the game's own objects (see D_CreateRootSignature), so twins cannot form cycles.
    // Never destroyed inside another D3D12 object's destruction: see ReleaseTwinsLater.
    // built[i]: level i was prepared (same or obj, or it failed: then neither and lookups fall back).
    struct Twins {
        IUnknown* obj[7] = {}; bool same[7] = {}; bool built[7] = {}; // = kMipCount
        Twins() = default;
        Twins(const Twins& o) { for (int i = 0; i < 7; ++i) { obj[i] = o.obj[i]; same[i] = o.same[i]; built[i] = o.built[i]; if (obj[i]) obj[i]->AddRef(); } }
        Twins& operator=(const Twins&) = delete;
        ~Twins() { for (auto* o : obj) if (o) o->Release(); }
    };
    std::shared_ptr<Twins> twins;          // raster storage on command lists (not sampler variants)
    // Live sampler variants (mip bias x anisotropic filtering): af_sets[a] holds the twins at
    // anisotropic index a, per mip level. variant_kind: 0 = sampler-independent (the game's
    // object is right for every variant), 1 = has variants, 2 = cannot be twinned (a pipeline
    // with an embedded root signature): recordings fall back to the game's objects.
    std::shared_ptr<Twins> af_sets[4];
    std::shared_ptr<const VariantRecipe> recipe; // creation copy for background builds
    uint8_t variant_kind = 0;
    bool retirement_unobservable = false;   // the sentinel could not be attached
    uint64_t present_ordinal = 0;
};

struct DescHeap {
    const void* key = nullptr;
    na_object_id id = 0;
    uint64_t cpu_start = 0, gpu_start = 0;
    uint32_t increment = 0, count = 0, type = 0;
    std::vector<uint64_t> versions;
    // Sampler slots whose physical descriptor differs from the game's request. Allocated on first edit.
    std::vector<uint8_t> changed_samplers;
    uint32_t changed_sampler_count = 0;
    struct SlotInfo {
        uint32_t kind = NA_UNKNOWN_U32;
        na_object_id resource = NA_UNKNOWN_U64;
        uint32_t format = NA_UNKNOWN_U32;
        uint32_t first_sub = NA_UNKNOWN_U32;
        uint64_t cbv_offset = 0; // CBV: byte offset in `resource`
        uint32_t cbv_size = 0;   // CBV: SizeInBytes
        std::shared_ptr<const DescriptorDetails> details;
    };
    std::vector<SlotInfo> info; // last observed write per slot (record-time CPU view)
    // Slot stripes (64 slots each): descriptor copies, the game's most frequent call (10-20k
    // per frame in SE5), update versions/info under the SHARED g_m plus these, exclusive for
    // the destination slots and shared for the source slots. Every other reader of
    // versions/info under the shared g_m takes the covering stripe shared, one stripe at a
    // time. Writers under the exclusive g_m need none (no copy can be running then).
    std::unique_ptr<std::shared_mutex[]> stripes;
    uint32_t nstripes = 0;
    // Read filter (one bit per slot, one word per stripe): the slot holds an SRV of a resource in
    // g_hot_ids (the live scene colour or any resource ever seen as a copy of it). Written with
    // info, under the same locks; read under the shared g_m.
    std::unique_ptr<std::atomic<uint64_t>[]> hot;
};

constexpr uint32_t kStripeShift = 6;

// Shared lock of the stripe holding a slot. Holds at most one stripe: lock() moves to
// another stripe by releasing the current one first (never two at once, so readers cannot
// form a cycle with a copy, which takes its stripes in one global order).
struct SlotShared {
    std::shared_mutex* m = nullptr;
    SlotShared() = default;
    SlotShared(const DescHeap* h, uint64_t slot) { lock(h, slot); }
    SlotShared(const SlotShared&) = delete;
    SlotShared& operator=(const SlotShared&) = delete;
    void lock(const DescHeap* h, uint64_t slot)
    {
        std::shared_mutex* n = h && h->stripes && (slot >> kStripeShift) < h->nstripes ? &h->stripes[static_cast<size_t>(slot >> kStripeShift)] : nullptr;
        if (n == m) return;
        unlock();
        m = n;
        if (m) m->lock_shared();
    }
    void unlock() { if (m) { m->unlock_shared(); m = nullptr; } }
    ~SlotShared() { unlock(); }
};

// registry, heaps, VA table. Never held across a D3D12 call. Readers take per-thread slots
// instead of one shared lock word (reader_slots_lock.hpp: SE5 spun ~3.7 s/s on that word).
// Deferred descriptor view writes (see note_descriptor_write) of every thread are applied before
// any thread takes the registry lock for anything else, so no reader can see a slot older than
// its last write. The flush itself locks the base class.
void flush_deferred_writes();

struct RegistryLock : na::observe::ReaderSlotsLock {
    void lock_shared() { flush_deferred_writes(); ReaderSlotsLock::lock_shared(); }
    void lock() { flush_deferred_writes(); ReaderSlotsLock::lock(); }
};

extern RegistryLock g_m;
extern std::unordered_map<const void*, Obj>& g_objs;
extern std::atomic<bool> g_raster_tracking;
extern std::atomic<bool> g_operation_snapshots;
void ReleaseParkedTwins();
extern std::vector<std::unique_ptr<DescHeap>> g_heaps;

// ---- Read filter (WWII p31660, 2026-11-09: DLAA on, 10 fps, the bridge's single thread at 98%:
// before_shader_use walked every descriptor of every bound table on ~9,000 draws per frame,
// 2.6 us per draw, touching one 48-byte SlotInfo per descriptor of a ring heap that is new each
// draw, so its cache never hits). The walk only produces something when a table holds an SRV
// of the scene colour or of a copy of it. g_hot_ids is a superset of both (the selected colour
// plus every copy ever seen); each heap keeps one bit per slot for "SRV of a hot id". When no
// bound SRV range has a hot bit, the walk's result is known (no colour read, no derived read)
// and it is skipped; otherwise the original walk runs unchanged. The set grows only through RefreshReadFilter
// (called at Present with no lock held), which publishes the ids and then adds the bits heap by
// heap in chunks; until that scan is complete g_hot_ready is false and every draw takes the original walk.
constexpr uint32_t kHotMax = 64;

extern na_object_id g_hot_ids[kHotMax];
extern uint32_t g_hot_n;
extern na_object_id g_hot_color;
extern std::atomic<bool> g_hot_ready;
extern std::mutex g_hot_pending_m;
extern na_object_id g_hot_known[kHotMax];
extern uint32_t g_hot_known_n;
extern na_object_id g_hot_pending[kHotMax];
extern uint32_t g_hot_pending_n;
extern bool g_hot_overflow;
extern std::atomic<uint64_t> g_hot_rebuilds, g_hot_skipped, g_hot_walked;

inline bool hot_id_locked(na_object_id id)
{
    if (!id || id == NA_UNKNOWN_U64) return false;
    for (uint32_t i = 0; i < g_hot_n; ++i) if (g_hot_ids[i] == id) return true;
    return false;
}

extern std::vector<std::pair<uint64_t, DescHeap*>> g_heap_gpu_index;
extern std::atomic<uint64_t> g_operation_revision;
extern uint64_t g_heap_registry_revision;

struct BufferInfo {
    uint32_t heap_type = NA_UNKNOWN_U32;
    uint64_t width = 0;
    uint8_t* cpu = nullptr; // live CPU mapping of subresource 0 (Map/Unmap observed)
    uint32_t maps = 0;
    // G3-02: CPU-visible memory (UPLOAD, or CUSTOM with a CPU page property),
    // and whether the application has mapped it (or it predates observation).
    bool cpu_visible = false;
    bool ever_mapped = false;
};

extern std::unordered_map<na_object_id, BufferInfo> g_buffers;
extern std::unordered_map<na_object_id, const void*> g_res_keys;
extern std::unordered_map<uint64_t, std::vector<na_object_id>> g_tex2d_by_dims;
inline uint64_t tex2d_key(uint64_t w, uint32_t h) { return (w << 32) | h; }

struct Counters {
    std::atomic<uint64_t> nested_unlocked{0}, serialized{0}, order_late{0};
    std::atomic<uint64_t> snap_reread{0}, preexisting_resources{0}, preexisting_heaps{0}, sample_known_state{0}, known_clears{0};
    std::atomic<uint64_t> sample_missing_recording{0}, sample_partial_coverage{0}, sample_partial_states{0}, sample_no_transition{0};
    std::atomic<uint64_t> live{0}, created{0}, retired{0}, writes{0}, copies{0}, unresolved{0}, sentinel_fail{0},
        executes{0}, ambiguous{0};
    std::atomic<uint32_t> hooks{0}, missing{0};
};
extern Counters g_c;

extern std::atomic<uint64_t> g_unhooked_devices, g_unhooked_queues;
extern std::atomic<bool> g_known_disabled;

// ---------------------------------------------- G3-06: known resource states
// Explicit transition state carried across submissions, so a sample does not
// need a barrier in the very submission it follows. A wrong StateBefore in the
// host's copy barrier would be invalid GPU work, so a record is used only when
// it is provably current (Gate 3 review, PR40 items 1-4):
//  - Eligibility: committed, non-simultaneous-access textures registered at
//    creation. Placed/reserved (aliasable, so no wildcard aliasing barrier can
//    reach the store), buffers (implicit decay) and resources first met after
//    installation never get an entry. The store is capped; a texture that
//    does not fit is simply not eligible (fail-safe).
//  - Evidence is captured from the recordings BEFORE the submission is
//    forwarded (a list may be reset as soon as ExecuteCommandLists returns).
//  - While a submission is in flight (Begin..End), every resource it
//    transitions (and, on a copy queue, every resource it references) is
//    marked; a marked record is never read by another submission.
//  - Publication at End applies the captured transitions only when this
//    submission was the sole marker of that resource from its Begin to its
//    End, nothing order-ambiguous happened and no store clear intervened.
//    Otherwise the record becomes unknown. Copy-queue submissions decay every
//    resource they reference to COMMON (unknown).
//  - A submission whose recordings are incomplete may transition anything:
//    the store is reset at its Begin and nothing is readable or publishable
//    until it ends.
//  - Any unobservable submission path (an unhooked queue or device, a queue
//    that could not be registered) disables the store for the process.
//  - Records belong to the queue that last transitioned them; another queue
//    never reads them (cross-queue order needs fences we do not track). A
//    partial transition on a second queue makes the other subresources unknown.
// Pending split barriers (BEGIN_ONLY), aliased resources and COMMON are never usable.
constexpr uint32_t kStatePending = 0xFFFFFFFFu;

struct ResKnown {
    uint32_t in_flight = 0; // submissions between Begin and End that mark it
    uint64_t mark_seq = 0;  // incremented on every mark
    na_object_id queue = 0; // last queue that transitioned it; 0 = creation state only
    bool has_all = false;
    uint32_t all = kStatePending;
    std::unordered_map<uint32_t, uint32_t> subs;
    uint8_t reset_why = 0;  // diagnostics: why its states last became unknown (KnownReset)
};

// Why a carried state became unknown (diagnostics only; DescribeStateEvidence names it).
enum KnownReset : uint8_t { kResetNone, kResetStoreClear, kResetOverlap, kResetUnordered, kResetOtherQueue, kResetSubs, kResetPendingNote,
                            kResetAmbiguous, kResetTainted, kResetEpoch, kResetCopyQueue };

constexpr size_t kMaxKnown = 65536, kMaxKnownSubs = 64;
extern std::mutex g_known_m;
extern std::unordered_map<na_object_id, ResKnown> g_known;
extern uint32_t g_unknown_inflight;
bool known_state(na_object_id res, uint32_t sub, na_object_id qid, uint32_t self_marks, uint32_t* state);
inline thread_local uint64_t t_seq = 0;

// C9b: set while the host records/submits its OWN sample copies, so none of
// that self-generated work is reported as the game's.
inline thread_local bool t_host_work = false;

// The submission this thread is forwarding (ExecuteBegin..ExecuteEnd), for
// host work done inside that forward (J2) that asks for carried state.
struct SubmissionCapture;

inline thread_local const SubmissionCapture* t_cur_cap = nullptr;
inline thread_local na_object_id t_cur_qid = 0;

template <typename E>
void init_header(E& e, uint32_t kind, uint32_t flags)
{
    std::memset(&e, 0, sizeof(e));
    e.hdr.size_bytes = static_cast<uint32_t>(sizeof(E));
    e.hdr.kind = kind;
    e.hdr.thread_seq = ++t_seq;
    e.hdr.producer_thread = GetCurrentThreadId();
    e.hdr.flags = flags;
}

template <typename E>
void emit(const E& e, uint32_t group)
{
    static_assert(sizeof(E) % 8 == 0, "events are 8-byte multiples");
    na::observe_internal::Emit(&e, group);
}

// ---- Hook cost (2026-11-05: with us loaded SE5 ran 35 fps CPU-bound vs 165 without) ----------
// Wall time spent inside each outermost command-list hook (ours + the driver's call), per
// slot, plus ExecuteCommandLists and pipeline creation. Thread-local sums are folded into the
// shared totals every 512 calls, so the measurement itself adds no shared write per call.
constexpr uint32_t kCostSlots = 128, kCostExec = 125, kCostPso = 126;

// Pseudo slots (inside the hooks, inclusive, nested in the slot above): 100.. (printed by name).
constexpr uint32_t kCostPseudo = 100, kCostVpj = 100, kCostShaderUse = 101, kCostLaneBefore = 102, kCostLaneAfter = 103,
                   kCostDriver = 104, kCostRun = 105, kCostRootTable = 106, kCostSampled = 107, kCostEmit = 108,
                   kCostNoteDraw = 109, kCostCanonMiss = 110,
                   kCostDescCopy = 111, kCostDescCopyWait = 112, kCostDescWrite = 113, kCostDescWriteWait = 114, // descriptor copies/writes and their wait for the exclusive g_m
                   // WWII p28412 (2026-11-09): pso 37-81 ms per creation and shader_use 10 us per draw were the two
                   // costs; these split each into the driver's / the walk's share and ours.
                   kCostPsoDriver = 115, kCostPsoReflect = 116, kCostUseLookup = 117, kCostUseWalk = 118, kCostUseCallback = 119,
                   // WWII p7632: ResourceBarrier cost 15 ms per DLAA frame; the scene-read callback (inline DLAA) is timed alone.
                   kCostSceneReadCb = 120, kCostLast = 120;

extern std::atomic<bool> g_cost_enabled;
inline thread_local uint64_t t_cost_ticks[kCostSlots]{}, t_cost_calls[kCostSlots]{}, t_cost_timed[kCostSlots]{};
inline thread_local uint32_t t_cost_n = 0, t_cost_seq[kCostSlots]{};

// WWII p7632: ~7 million timed scopes per second (one per descriptor copy/write, its lock wait, every
// driver forward, root table and event emit) made the profiler a large share of what it measured: two
// clock reads per scope, nested inside the slot envelopes. These uniform, very frequent scopes are
// timed on one call in 16 (per thread) and every call is counted; the report scales the timed sum
// by calls/timed. All other slots (rare or heavy-tailed, such as ResourceBarrier) time every call.
constexpr uint32_t kCostSampleMask = 15;

constexpr bool cost_sampled(uint32_t s)
{
    return s == kCostDescCopy || s == kCostDescCopyWait || s == kCostDescWrite || s == kCostDescWriteWait ||
           s == kCostDriver || s == kCostRootTable || s == kCostEmit ||
           // WWII p31660: ~9,000 draws per frame, each opening up to five of these nested per-draw scopes.
           s == kCostVpj || s == kCostShaderUse || s == kCostUseLookup || s == kCostUseWalk || s == kCostUseCallback;
}

inline uint64_t cost_now() { LARGE_INTEGER c; QueryPerformanceCounter(&c); return static_cast<uint64_t>(c.QuadPart); }
void cost_flush();

struct CostScope {
    uint32_t slot = kCostSlots; uint64_t t0 = 0; bool counted = false; // counted: the call was counted at entry (sampled slot)
    explicit CostScope(uint32_t s, bool on = true)
    {
        if (!on || s >= kCostSlots || !g_cost_enabled.load(std::memory_order_relaxed)) return;
        if (cost_sampled(s)) {
            ++t_cost_calls[s];
            if (t_cost_seq[s]++ & kCostSampleMask) return; // counted, not timed
            counted = true;
        }
        slot = s; t0 = cost_now();
    }
    void Close()
    {
        if (slot >= kCostSlots) return;
        t_cost_ticks[slot] += cost_now() - t0; ++t_cost_timed[slot];
        if (!counted) ++t_cost_calls[slot];
        counted = false;
        if (++t_cost_n >= 512 || slot >= kCostExec) cost_flush();
        slot = kCostSlots;
    }
    // Account what ran so far to this scope's slot and continue under another one.
    // A sampled target is counted on every call and timed only when this scope was timed, so a
    // sampled chain (lookup -> walk) times whole calls and the report's calls/timed scaling holds.
    void Switch(uint32_t s)
    {
        const bool on = slot < kCostSlots;
        Close();
        if (s >= kCostSlots || !g_cost_enabled.load(std::memory_order_relaxed)) return;
        if (cost_sampled(s)) {
            ++t_cost_calls[s];
            if (!on) return;
            counted = true;
        } else if (!on) {
            return;
        }
        slot = s; t0 = cost_now();
    }
    ~CostScope() { Close(); }
    CostScope(const CostScope&) = delete;
    CostScope& operator=(const CostScope&) = delete;
};

extern std::atomic<uint64_t> g_retire_gen;
const void* canon(const void* p);
extern std::atomic<bool> g_process_exiting;
na_object_id ensure_registered(IUnknown* object, uint32_t kind, bool* created);

template <typename E>
void remember_creation(const void* object, E& e)
{
    const void* key = canon(object);
    const LockWorkScope work(LockWork::NewObject);
    std::unique_lock<RegistryLock> lock(g_m);
    auto it = g_objs.find(key);
    if (it == g_objs.end()) return;
    if (it->second.retirement_unobservable) e.hdr.flags |= NA_EVF_METHOD_UNOBSERVED;
    const auto* b = reinterpret_cast<const uint8_t*>(&e);
    it->second.created.assign(b, b + sizeof(E));
    if constexpr(std::is_same_v<E,na_ev_list_created>)if(it->second.list)it->second.list->list_type=e.list_type;
}

inline na_object_id id_locked(const void* object)
{
    auto it = g_objs.find(canon(object));
    return it == g_objs.end() ? 0 : it->second.id;
}

inline na_object_id lookup(const void* key)
{
    if (!key) return 0;
    std::shared_lock<RegistryLock> lock(g_m);
    return id_locked(key);
}

na_object_id ensure_resource_registered(ID3D12Resource* res);

// Resource id for a recorded op: registered lazily on first sight.
inline na_object_id resource_id(ID3D12Resource* r)
{
    if (!r) return 0;
    const na_object_id id = ensure_resource_registered(r);
    return id ? id : NA_UNKNOWN_U64;
}

bool resolve_va_locked(uint64_t va, na_object_id* resource, uint64_t* offset);
DescHeap* heap_for_cpu_locked(uint64_t ptr, uint32_t* slot);
extern std::atomic<uint32_t> g_dw_pending;
extern std::atomic<uint64_t> g_deferred_writes, g_deferred_flushes, g_deferred_cbvs;
extern std::atomic<uint64_t> g_copy_simple, g_copy_calls, g_copy_batched, g_copy_batched_runs;
extern std::atomic<uint32_t> g_increment[D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES];
NA_ORIG_SHARED(CreateShaderResourceView, void, ID3D12Device*, ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
NA_ORIG_SHARED(ExecuteCommandLists, void, ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
void register_heap(ID3D12Device* dev, IUnknown* obj, ID3D12DescriptorHeap* h, const D3D12_DESCRIPTOR_HEAP_DESC& d, na_object_id id, uint32_t flags);
extern std::atomic<ID3D12Resource*> g_dr_depth, g_dr_twin;
extern std::atomic<uint64_t> g_dr_created, g_dr_swept, g_dr_readable, g_dr_other;
extern std::atomic<DepthReadableListener> g_dr_listener;
extern std::atomic<DepthPendingListener> g_dr_pending_listener;
extern std::atomic<DepthPendingListener> g_dr_real_depth_listener;
inline thread_local ID3D12GraphicsCommandList* t_dr_pending = nullptr; // this thread's recording waiting for its next draw

inline bool depth_plane_view(uint32_t format)
{
    return format == DXGI_FORMAT_R32_FLOAT || format == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS ||
           format == DXGI_FORMAT_R24_UNORM_X8_TYPELESS || format == DXGI_FORMAT_R16_UNORM;
}

// A view of the depth picture, multisampled or not.
inline bool depth_picture_view(const D3D12_SHADER_RESOURCE_VIEW_DESC& d)
{
    return (d.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D || d.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMS) &&
           depth_plane_view(static_cast<uint32_t>(d.Format));
}

extern std::mutex g_depth_read_only_m;
extern std::unordered_set<SIZE_T> & g_depth_read_only;
extern std::atomic<float> g_mip_bias;

// Live sampler variants (the tester 2026-11-03: compare without restarting; 2026-11-05: no
// restarts at all, and the saved choice must work from the first frame). The game's static
// samplers are baked into its root signatures and pipelines at load. Saved effects are only
// activated once renderer recovery is known (971a7b3), which is AFTER the game builds them,
// so the game's own objects are left exactly as the game made them and every choice is a
// twin: variant (mip level, anisotropic index). Command lists bind the twins of the variant
// latched at their Reset. The saved choice (and the DLSS modes' automatic levels) get twins
// at creation; any other choice is built by a background worker from copies of the creation
// descriptions and goes live, for all lists at once, when complete.
// Render-small's DLSS modes: Quality -1.585 (NVIDIA's -1 + log2(1/1.5)),
// Balanced -2, Performance -2.25.
// Level 6 (+4) is the menu's visible check: if the
// surfaces do not turn obviously blurry at +4, the samplers we change are not the ones the
// game's materials use, whatever the counters say. Never saved.
constexpr int kMipCount = 7;

constexpr float kMipLevels[kMipCount] = {0.0f, -0.5f, -1.0f, -1.5849625f, -2.0f, -2.25f, 4.0f};
extern std::atomic<bool> g_mip_prewarm;
extern std::atomic<uint32_t> g_var_want;
extern std::atomic<bool> g_var_missing;
extern std::atomic<uint64_t> g_var_done, g_var_total;
extern std::condition_variable& g_var_cv;
extern std::atomic<bool> g_mip_switched;
extern std::atomic<bool> g_mip_live_enabled;
extern std::atomic<uint64_t> g_mip_twin_rs, g_mip_twin_pso, g_mip_untwinned, g_mip_fallbacks, g_mip_twin_fail;
inline int var_level(uint32_t v) { return static_cast<int>(v & 15u) < kMipCount ? static_cast<int>(v & 15u) : 0; }
inline int var_af(uint32_t v) { return static_cast<int>(v >> 4 & 3u); }
extern std::atomic<bool> g_edited_heap_sampler, g_untracked_sampler_edit;
extern std::mutex g_sampler_changes;
extern std::atomic<uint64_t> g_biased_samplers, g_biased_static;

// Share both eligibility checks with native DX11, including static samplers.
template <typename SD>
na::af::Facts af_facts(const SD& d)
{
    na::af::Facts f;
    f.filter = uint32_t(d.Filter);
    f.address_u = uint32_t(d.AddressU);
    f.address_v = uint32_t(d.AddressV);
    f.max_anisotropy = d.MaxAnisotropy;
    f.max_lod = d.MaxLOD;
    f.mip_lod_bias = d.MipLODBias;
    return f;
}

template <typename SD>
bool sampler_wants_bias(const SD& d) { return na::af::WantsMipBias(af_facts(d)); }

template <typename SD>
bool sampler_wants_aniso(const SD& d) { return na::af::IsWorld(af_facts(d)); }

// The anisotropic part of a variant (no counters): `action` (af::Action) on one sampler.
template <typename SD>
bool aniso_to(SD& d, uint32_t action)
{
    na::af::Facts f = af_facts(d);
    if (!na::af::Apply(f, action)) return false;
    d.Filter = D3D12_FILTER(f.filter);
    d.MaxAnisotropy = f.max_anisotropy;
    return true;
}

inline float clamp_lod(float v) { return v < -16.0f ? -16.0f : (v > 15.99f ? 15.99f : v); }
extern std::atomic<uint32_t> g_aniso_level;
extern std::atomic<uint64_t> g_aniso_samplers, g_aniso_static, g_aniso_already;
extern std::atomic<uint64_t> g_sampler_calls, g_sampler2_calls;

// The tester's total-bias rule: DLAA automatically targets exactly -1, including the
// native value. Native -1 needs no change; native 0 -> -1, native -0.5 -> -1,
// native -1.5 -> -1. Zero is the temporary comparison with the original sampler.
inline float biased(float native, float target)
{
    if (target == 0.0f) return native;
    return clamp_lod(target);
}

extern std::mutex g_native_m;
extern uint64_t g_native_neg, g_native_zero, g_native_pos;
extern uint64_t g_native_surface,g_native_af16;
extern float g_native_min, g_native_max;

// The game's own sampler table: every distinct sampler the game
// creates (heap, heap v2, static in a root signature) with how many times, so a log answers
// "are the materials already 16x / already biased?" without a capture.
struct SamplerRow { uint32_t kind, filter, aniso, u, v, w, cmp; float bias, min_lod, max_lod; uint64_t count; };

extern std::mutex g_sampler_table_m;
extern std::vector<SamplerRow> g_sampler_table;
extern std::atomic<uint64_t> g_sampler_table_total, g_sampler_table_overflow;
extern std::atomic<uint64_t> g_visible_sampler_uploads;
extern std::atomic<float> g_visible_sampler_bias;
std::shared_ptr<QueueState> queue_state(ID3D12CommandQueue* q, na_object_id* id);
bool snapshot();

// ======================================================================
// C8b / ABI 0.2: pipelines, root signatures, recorded list operations.
// ======================================================================
inline uint64_t fnv1a(const void* data, size_t n)
{
    uint64_t h = 1469598103934665603ull;
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

uint8_t blend_class(const D3D12_BLEND_DESC& blend);
NA_ORIG_SHARED(CreateRootSignature, HRESULT, ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);

inline uint8_t indirect_draw_kind(ID3D12CommandSignature* signature)
{
    std::shared_lock<RegistryLock> lock(g_m);
    const auto found=g_objs.find(canon(signature));return found==g_objs.end()?0:found->second.indirect_draw_kind;
}

NA_ORIG_SHARED(CreateGraphicsPipelineState, HRESULT, ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
NA_ORIG_SHARED(CreateComputePipelineState, HRESULT, ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
NA_ORIG_SHARED(CreatePipelineState, HRESULT, ID3D12Device2*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);

// Pipeline state stream: subobjects are pointer-aligned {type; payload}.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324) // padding to pointer alignment IS the stream layout
#endif
template <typename T>
struct alignas(void*) Sub {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
    T inner;
};
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

size_t sub_size(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t);

// ---- Live sampler variants: creation copies and twin building.
// A creation copy owns everything its description pointed at (shader bytecode, shared
// between pipelines that use the same shader; input layouts; stream-output declarations;
// view-instancing locations), so the background worker can build more twins long after
// the game's call returned. The cached-PSO blob is never copied: it belongs to the game's
// variant. A device reference is held for as long as the entry exists.
constexpr GUID kReplayRootBlob = {0x12adf671, 0xa84c, 0x43e0, {0xa7, 0x39, 0x11, 0x80, 0x43, 0xbc, 0xf8, 0x3e}};

inline void remember_replay_root(ID3D12RootSignature* root, const void* blob, SIZE_T size)
{
    if (!root || !blob || !size || size > UINT_MAX) return;
    UINT known = 0; // the runtime gives equal signatures one object: what it was first made from still describes it
    if (SUCCEEDED(root->GetPrivateData(kReplayRootBlob, &known, nullptr)) && known) return;
    root->SetPrivateData(kReplayRootBlob, static_cast<UINT>(size), blob);
}

void ahead_device(ID3D12Device* dev, bool made_a_pipeline);

template <typename Desc>
void ahead_asked(ID3D12Device* dev, ID3D12RootSignature* rs, const Desc& d, int64_t began)
{
    if (!na::pipelines::Enabled()) return;
    if (!t_host_work) ahead_device(dev, true);
    static thread_local std::vector<uint8_t> root;
    root.clear();
    if (rs) {
        UINT size = 0;
        if (FAILED(rs->GetPrivateData(kReplayRootBlob, &size, nullptr)) || !size) return; // made before we were there
        root.resize(size);
        if (FAILED(rs->GetPrivateData(kReplayRootBlob, &size, root.data()))) return;
    }
    na::pipelines::Asked(root, d, began);
}

struct VariantRecipe {
    enum Kind : uint8_t { RootSignature, Graphics, Compute, Stream } kind = RootSignature;
    Microsoft::WRL::ComPtr<ID3D12Device> dev;
    UINT node_mask = 0;               // root signatures
    std::vector<uint8_t> blob;
    const void* rs_key = nullptr;     // pipelines: the root signature they were built with
    na_object_id rs_id = 0;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC g{};
    D3D12_COMPUTE_PIPELINE_STATE_DESC c{};
    std::vector<uint8_t> stream;
    size_t rs_offset = SIZE_MAX;
    std::vector<std::shared_ptr<const std::vector<uint8_t>>> code;
    std::vector<D3D12_INPUT_ELEMENT_DESC> elems;
    std::vector<D3D12_SO_DECLARATION_ENTRY> so;
    std::vector<UINT> strides;
    std::vector<D3D12_VIEW_INSTANCE_LOCATION> vil;
    std::deque<std::string> names;    // stable addresses for semantic names
    VariantRecipe() = default;
    VariantRecipe(const VariantRecipe&) = delete;
    VariantRecipe& operator=(const VariantRecipe&) = delete;
    IUnknown* make(ID3D12RootSignature* rs) const;
};

std::shared_ptr<const VariantRecipe> recipe_of(ID3D12Device* dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d);
std::shared_ptr<const VariantRecipe> recipe_of(ID3D12Device* dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC& d);
std::shared_ptr<const VariantRecipe> recipe_of(ID3D12Device* dev, const D3D12_PIPELINE_STATE_STREAM_DESC& d);
std::shared_ptr<Obj::Twins> build_rs_set(const VariantRecipe& r, int af, uint32_t levels, const Obj::Twins* base);

// Pipeline twins matching a root-signature set: one per level that set prepared and `base`
// has not. Same root signature -> the game's pipeline is right; no root twin -> none.
template <typename Make>
std::shared_ptr<Obj::Twins> build_pso_set(Make&& make, const Obj::Twins& rs_set, const Obj::Twins* base,uint32_t levels)
{
    auto set = base ? std::make_shared<Obj::Twins>(*base) : std::make_shared<Obj::Twins>();
    bool added = false;
    for (int level = 0; level < kMipCount; ++level) {
        if (!(levels>>level&1u) || !rs_set.built[level] || set->built[level]) continue;
        set->built[level] = true;
        added = true;
        if (rs_set.same[level]) { set->same[level] = true; continue; }
        if (!rs_set.obj[level]) continue; // the root twin failed: recordings at this level fall back
        IUnknown* t = make(static_cast<ID3D12RootSignature*>(rs_set.obj[level]));
        if (t) { set->obj[level] = t; g_mip_twin_pso.fetch_add(1, std::memory_order_relaxed); }
        else g_mip_twin_fail.fetch_add(1, std::memory_order_relaxed);
    }
    return added ? set : nullptr;
}

uint32_t creation_levels(int af);

// Live sampler variants: a pipeline's twins follow its root signature's. A pipeline on a
// sampler-dependent root signature keeps a creation copy (`recipe`, null when its stream
// cannot be copied) and gets twins for every set its root signature has now; later sets
// are built by the background worker. A pipeline with an embedded root signature cannot
// be twinned: recordings that bind it fall back to the game's objects.
template <typename Make, typename RecipeFn>
void make_pso_twins(IUnknown* pso, const void* rs, Make make, RecipeFn&& recipe_fn)
{
    if (!pso || !g_mip_live_enabled.load(std::memory_order_relaxed)) return;
    ReleaseParkedTwins();
    uint8_t kind = 0;
    na_object_id rs_id = 0;
    std::shared_ptr<Obj::Twins> rs_sets[4], sets[4];
    if (!rs) {
        kind = 2;
        g_mip_untwinned.fetch_add(1, std::memory_order_relaxed);
    } else {
        std::shared_lock<RegistryLock> lock(g_m);
        const auto it = g_objs.find(canon(rs));
        if (it != g_objs.end() && it->second.variant_kind == 1) {
            kind = 1;
            rs_id = it->second.id;
            for (int af = 0; af < 4; ++af) rs_sets[af] = it->second.af_sets[af];
        }
    }
    if (!kind) return; // root signature needs no twins: the pipeline needs none either
    std::shared_ptr<const VariantRecipe> recipe;
    if (kind == 1) {
        recipe = recipe_fn();
        // No pipeline twin is compiled here: this is the game's own creation call, often on the
        // thread that pumps its window, and compiling a twin per level doubled or tripled the
        // load (c3853df hung SE5's start-up for 40 s+ with AF 16x saved). The background worker
        // builds the chosen variant; until then lookups use the game's pipeline and wake it.
        (void)make;
        for (int af = 0; af < 4; ++af) (void)rs_sets[af];
        if (recipe) {
            auto r = std::const_pointer_cast<VariantRecipe>(recipe);
            r->rs_key = canon(rs);
            r->rs_id = rs_id;
        }
    }
    bool published_recipe = false;
    {
        std::unique_lock<RegistryLock> lock(g_m);
        const auto it = g_objs.find(canon(pso));
        if (it != g_objs.end()) {
            it->second.variant_kind = kind;
            for (int af = 0; af < 4; ++af) sets[af].swap(it->second.af_sets[af]);
            recipe.swap(it->second.recipe);
            published_recipe = it->second.recipe != nullptr;
        }
    }
    // Wake only after publication: a worker woken before the swap could miss this recipe.
    if (published_recipe && (g_var_want.load(std::memory_order_relaxed) || g_mip_prewarm.load(std::memory_order_relaxed)) &&
        !g_var_missing.exchange(true, std::memory_order_relaxed)) g_var_cv.notify_one();
    // replaced sets (if any) are released outside g_m
}

extern std::atomic<uint64_t> g_ps_on_surface, g_ps_on_surface_same, g_ps_on_surface_refused, g_ps_on_surface_new_style, g_ps_on_surface_partly;
void replay_note_pipeline(ID3D12Device* dev, IUnknown* pso, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, const na_ev_pipeline_created& e); // Draw replay (below)
void late_note_pipeline(ID3D12Device* dev, IUnknown* pso, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d); // observe/late_pipelines.hpp
void late_scene_read(ID3D12GraphicsCommandList* l); // the coming operation reads the scene colour (no locks held)
bool late_reads_locked(ListState& ls, na_object_id id); // the coming draw's tables show this picture
void late_no_blocks(ID3D12GraphicsCommandList* l);

// ---------------------------------------------------- command-list ops
struct Rec {
    na_object_id list = 0;
    uint64_t gen = NA_UNKNOWN_U64;
    uint64_t op_index = 0;
    uint32_t flags = 0;
};

// Per-thread cache of the last few lists (WWII: every hook of every translated draw looked its list
// up in g_objs, ~1 M entries under D3D11On12, three to four times per draw). Keyed by the caller's
// pointer; valid while no object retired or was replaced (g_retire_gen, bumped under the exclusive
// g_m whenever an entry is erased or replaced), and the caller holds the shared g_m, so the entry
// cannot go away while it is used.
struct ListCacheEntry { const void* key = nullptr; ListState* ls = nullptr; na_object_id id = 0; };

constexpr uint32_t kListCache = 4;
inline thread_local ListCacheEntry t_list_cache[kListCache];
inline thread_local uint64_t t_list_cache_gen = 0;
ListState* find_list_state_locked(const void* l, na_object_id* id);

// referee/dx12-draw-runs: this thread, as the owner of the calls written down in a recording.
inline thread_local char t_run_self = 0;

void file_run_locked(ListState& ls, na_object_id id); // under the shared g_m, not under bind_m

inline void end_run_locked(ListState& ls, na_object_id id)
{
    if (ls.run.n) file_run_locked(ls, id);
    ls.run.same_draw = false;
}

// Every reader and writer of a recording comes through here, so none can miss a call still written down. Another
// thread than the recording one leaves them alone: it reads a list that is closed (nothing is left) or one that is
// being recorded this moment, whose latest calls it could never count on.
inline ListState* list_state_locked(const void* l, na_object_id* id)
{
    ListState* const ls = find_list_state_locked(l, id);
    if (ls && ls->run.owner.load(std::memory_order_relaxed) == &t_run_self) end_run_locked(*ls, *id);
    return ls;
}

// For the calls that record: a game may hand an open list to another thread, which then files what the first one left.
inline ListState* recording_state_locked(const void* l, na_object_id* id)
{
    ListState* const ls = find_list_state_locked(l, id);
    if (ls) end_run_locked(*ls, *id);
    return ls;
}

const Obj* pso_obj_locked(ListState& ls);

inline const na_ev_pipeline_created* pso_created_locked(ListState& ls)
{
    const Obj* o = pso_obj_locked(ls);
    if (!o || o->created.size() < sizeof(na_ev_pipeline_created)) return nullptr;
    return reinterpret_cast<const na_ev_pipeline_created*>(o->created.data());
}

template <typename F>
void with_list_state(const void* l, F&& f)
{
    std::shared_lock<RegistryLock> lock(g_m);
    na_object_id id = 0;
    if (ListState* ls = recording_state_locked(l, &id)) f(*ls);
}

bool begin_op(ID3D12GraphicsCommandList* l, Rec* r, bool work = true);

void emit_op(const Rec& r, uint32_t op, std::initializer_list<uint64_t> a, const void* payload = nullptr, uint32_t bytes = 0,
             uint32_t stride = 0, uint32_t extra_flags = 0, uint32_t group = NA_GROUP_PASS);

inline na_object_id id_or_unknown(const void* obj)
{
    if (!obj) return 0;
    const na_object_id id = lookup(obj);
    return id ? id : NA_UNKNOWN_U64;
}

DescHeap* heap_for_gpu_locked(uint64_t ptr, uint32_t* slot);

// g_m and the list's bind_m are held. Registry changes invalidate the raw
// pointers BEFORE they may be inspected; game-owned heaps retain their native
// lifetime rules. A table lookup examines at most the two currently bound heaps.
inline void bound_heaps_locked(ListState& ls){
    if(ls.heap_metadata_revision==g_heap_registry_revision)return;
    ls.heap_metadata[0]=ls.heap_metadata[1]=nullptr;
    for(uint32_t i=0;i<ls.nheaps;++i){const auto* key=canon(ls.heaps[i]);
        for(const auto& h:g_heaps)if(h->key==ls.heaps[i]||h->key==key){ls.heap_metadata[i]=h.get();break;}}
    ls.heap_metadata_revision=g_heap_registry_revision;
}

inline DescHeap* bound_heap_for_gpu_locked(ListState& ls,uint64_t ptr,uint32_t* slot){
    bound_heaps_locked(ls);
    for(uint32_t i=0;i<ls.nheaps;++i){auto* h=ls.heap_metadata[i];if(!h||!h->gpu_start||!h->increment||ptr<h->gpu_start)continue;
        const auto offset=ptr-h->gpu_start;if(offset%h->increment||offset/h->increment>=h->count)continue;
        *slot=static_cast<uint32_t>(offset/h->increment);return h;}
    return nullptr;
}

na_view_ref view_ref_locked(DescHeap* h, uint32_t slot);
using GL = ID3D12GraphicsCommandList;
void vpj_note_still_copy(na_object_id dst, na_object_id src); // VARIANT: jitter/stationary-source-readers
extern std::atomic<RasterStateListener> g_raster_listener;

template <uint32_t Compute>
void root_sig(GL* l, ID3D12RootSignature* rs)
{
    Rec r;
    if (!begin_op(l, &r)) return;
    emit_op(r, NA_OP_SET_ROOT_SIGNATURE, {id_or_unknown(rs), Compute});
    with_list_state(l, [&](ListState& ls) {
        std::lock_guard<std::mutex> bl(ls.bind_m);
        const bool changed = ls.root_sig[Compute] != rs;ls.root_sig[Compute] = rs;
        if(changed)++ls.read_revision[Compute];
        if (changed) ls.args[Compute].clear(); // a different root signature invalidates every root argument
    });
}

const Obj* root_sig_obj_locked(ListState& ls, uint32_t compute);
extern std::atomic<TableBindCallback> g_table_cb;
extern std::atomic<EntryCallback> g_entry_cb;
extern std::atomic<TextureTraceListener> g_texture_trace_listener;
bool resource_dims_locked(na_object_id id, uint32_t* w, uint32_t* h, uint32_t* fmt);
extern std::mutex g_derived_m;
extern std::atomic<uint32_t> g_derived_n;
inline thread_local RunNote t_run_note; // referee/dx12-draw-runs: what the look at this thread's current draw found

// ---- Live mip bias: bind the twins of the level latched at this recording's Reset.
// A pipeline without a twin for that level (pipeline-library loads, embedded root
// signatures) switches the recording back to the game's own objects: the state shadow
// re-binds the game's root signatures and arguments first, so pipeline and root
// signature always match.
template <typename T>
T* mip_swap_locked(int level, int af, T* obj, bool pso, bool* untwinned)
{
    if (level < 0 || !obj) return obj;
    const auto it = g_objs.find(canon(obj));
    if (it == g_objs.end()) {
        // Unknown pipeline: ours (host work, e.g. DLAA's own passes) is left alone; the
        // game's (a pipeline-library load) has no twin.
        if (pso && !t_host_work) *untwinned = true;
        return obj;
    }
    const Obj& o = it->second;
    if (o.variant_kind == 0) return obj; // sampler-independent: the game's object is right
    if (o.variant_kind == 2) { *untwinned = true; return obj; }
    const auto& t = o.af_sets[af & 3];
    if (!t || !t->built[level]) {
        // Created while the variant was being prepared: the worker fills it in (it also
        // re-checks every second, so a wake-up lost here only delays it).
        *untwinned = true;
        if (o.recipe && !g_var_missing.exchange(true, std::memory_order_relaxed)) g_var_cv.notify_one();
        return obj;
    }
    if (t->same[level]) return obj;
    if (t->obj[level]) return static_cast<T*>(t->obj[level]);
    *untwinned = true;
    return obj;
}

void mip_on_pso(GL* l, ID3D12PipelineState*& p);
void mip_on_rs(GL* l, ID3D12RootSignature*& r);
void mip_on_reset(GL* l, ID3D12PipelineState*& p);

// Thunk pools (variant registry, A48/A49): one detour per implementation variant.
constexpr uint32_t kThunks = 4;

extern std::atomic<void (*)(ID3D12GraphicsCommandList*)> g_reset_listener;
extern bool g_reset_registered;
extern bool g_barriers_registered;
extern std::atomic<void (*)(ID3D12GraphicsCommandList*,UINT,const D3D12_RESOURCE_BARRIER*)> g_barrier_listener;
extern std::atomic<bool> g_full_list_tracking;
struct ShaderHooks { std::shared_ptr<ShaderOperationHook> lane[2]; };
extern std::shared_ptr<const ShaderHooks> & g_shader_hooks;
extern std::atomic<bool> g_shader_hooks_enabled;
extern std::atomic<const ShaderHooks*> g_shader_hooks_plain;
struct TextureHooks { std::shared_ptr<TextureOperationHook> lane[2]; };
extern std::shared_ptr<const TextureHooks> & g_texture_hooks;
extern std::atomic<DepthClearListener> g_depth_clear_listener;
extern std::atomic<uint64_t> g_vpj;
extern std::atomic<uint64_t> g_vpj_local_layers, g_vpj_submitted_layers;
extern std::atomic<uint64_t> g_vpj_sets, g_vpj_restores, g_vpj_draws, g_vpj_unknown;
extern std::atomic<uint64_t> g_vpj_left_stationary;
extern std::atomic<uint64_t> g_vpj_shader_depth;
extern std::atomic<uint64_t> g_vpj_shader_depth_refused[static_cast<size_t>(neural_alias::ShaderDepthRefusal::Count)];

// Counted over all its instances, as on DX11: a cloud of sprites or a field of grass is a mesh, however small one piece is.
constexpr uint64_t drawn_vertices(uint64_t each, uint64_t instances) { return each * (instances ? instances : 1); }

constexpr uint64_t kVpjFullScreenVertices = 6; // two triangles: more than this is a mesh
extern std::atomic<bool> g_vpj_still_meshes;
extern std::atomic<uint64_t> g_vpj_still_moved, g_vpj_still_asks;
extern std::atomic<bool> g_vpj_overlays;
extern std::atomic<uint64_t> g_vpj_overlay_moved, g_vpj_small_overlays;
extern std::atomic<uint64_t> g_vpj_small_by_cover, g_vpj_small_unmeasured, g_vpj_small_whole, g_vpj_small_stationary, g_vpj_small_other_place, g_vpj_small_cut;
extern std::atomic<uint64_t> g_vpj_left_other_target, g_vpj_left_own_viewport, g_vpj_left_rule_off, g_vpj_left_after_handover, g_vpj_left_full_screen;
extern std::atomic<uint64_t> g_vpj_left_total;
extern std::atomic<bool> g_vpj_screen_pass_rule;
extern std::atomic<uint64_t> g_vpj_screen_pass_still;
extern std::atomic<uint32_t> g_cov_mask;
extern std::atomic<int> g_cov_trial;
extern std::mutex g_cov_m;
extern std::unordered_set<uint64_t> g_cov_trial_sigs, g_cov_still_sigs;
extern uint64_t g_cov_decisions;
extern std::atomic<uint64_t> g_cov_moved, g_cov_kept_still;
extern uint64_t g_cov_last_left[na::referee::kLeftClasses];
extern std::atomic<uint64_t> g_side_left, g_side_readers, g_side_copy_backs, g_side_real_depth, g_side_on_sample;
extern std::atomic<uint32_t> g_side_added_frame;

// The recording whose next draw (this one) reads the game's own depth at the Referee's ask (depth_reads gets the call).
inline thread_local GL* t_side_real_depth = nullptr;

void vpj_viewports_replaced(GL* l, bool reset);
extern std::atomic<bool> g_scene_corner_wanted;
void vpj_before_draw(GL* l, uint64_t vertices = 0);
// VARIANT: jitter/small-overlays-by-cover: stands around the driver's draw call alone. Begins the pixel count
// vpj_before_draw asked for and ends it at once, so that neither our own work on the list nor the end of a render pass
// falls inside it.
struct CoverCount {
    explicit CoverCount(GL* l);
    ~CoverCount();
    CoverCount(const CoverCount&) = delete;
    CoverCount& operator=(const CoverCount&) = delete;
    GL* list = nullptr;
};
extern std::atomic<uint64_t> g_rp_frame;

enum : uint32_t { kRpReplayed, kRpVerts, kRpNoTwin, kRpBuilding, kRpFailedTwin, kRpOverflow, kRpTopology, kRpStages, kRpUntwinned,
                  kRpNoRecipe, kRpNotReady, kRpBuilt, kRpBuildFailed, kRpNoted, kRpHashMismatch, kRpOtherList,
                  kRpTakeUnclaimed, kRpTakeOtherList, kRpTakeSealed, kRpTaken, kRpSegments, kRpPendingSegs,
                  kRpPendingStamped, kRpStamps, kRpReuseUnretired, kRpSlotsMade,
                  kRpNotSampled, kRpDrawTooLarge, kRpFrameFull, kRpMoverDraws, kRpMoverVerts, kRpMoverLeftOut, kRpProbeVerts, kRpCopies, kRpStatCount };

static_assert(kRpStatCount <= 40, "g_rp_stat size");

// The draw before it was looked at in full: would replay_after_draw do nothing for this one either?
enum class PassOver : uint8_t { No, Yes, Copy }; // Copy: as one of several of its kind

PassOver replay_passes_over(const RecordedRun& run, uint64_t frame, bool indexed, UINT count, UINT instances, UINT a2, INT a3, UINT a4);
void replay_note_run(const RunNote& note, uint32_t draws, uint32_t copies, uint64_t vertices);
void replay_on_close(GL* l);
void replay_after_draw(GL* l, bool indexed, UINT count, UINT instances, UINT a2, INT a3, UINT a4);
UINT centred_wanted_locked(na_object_id id);
int centred_need_locked(na_object_id id);

inline int centred_need(ID3D12Resource* resource)
{
    if (!resource || !na::game_msaa::Working()) return -1;
    const na_object_id id = lookup(resource);
    std::shared_lock<RegistryLock> lock(g_m);
    return centred_need_locked(id);
}

inline int centred_need(const D3D12_CPU_DESCRIPTOR_HANDLE* view)
{
    if (!view || !na::game_msaa::Working()) return -1;
    std::shared_lock<RegistryLock> lock(g_m);
    uint32_t slot = 0;
    DescHeap* heap = heap_for_cpu_locked(view->ptr, &slot);
    return centred_need_locked(view_ref_locked(heap, slot).resource);
}

inline UINT centred_wanted(const D3D12_CPU_DESCRIPTOR_HANDLE* view)
{
    if (!view || !na::game_msaa::Working()) return 0;
    std::shared_lock<RegistryLock> lock(g_m);
    uint32_t slot = 0;
    DescHeap* heap = heap_for_cpu_locked(view->ptr, &slot);
    return centred_wanted_locked(view_ref_locked(heap, slot).resource);
}

void centred_settle(GL* l);
void centred_moved(GL* l, na_object_id id, bool into_write);
void centred_drawn(GL* l, const D3D12_CPU_DESCRIPTOR_HANDLE* view, bool cleared);
UINT centred_hold(GL* l, UINT samples);
void centred_forget(GL* l);

// Targets bound from here on.
inline void centred_targets(GL* l, const D3D12_CPU_DESCRIPTOR_HANDLE* color, const D3D12_CPU_DESCRIPTOR_HANDLE* depth)
{
    UINT samples = centred_wanted(color);
    if (!samples) samples = centred_wanted(depth);
    centred_hold(l, samples);
    if (samples && !t_host_work && na::game_msaa::Working()) na::game_msaa::NoteCentred(samples);
    if (samples) centred_drawn(l, depth, false);
}

// One call on a depth picture (clear, copy, resolve) under the positions it was drawn with: `need` as centred_need
// gives it. A depth that is not the scene's runs under the standard ones, also while the list holds the scene's.
struct CentredCall {
    GL* list = nullptr;
    UINT before = 0;
    void Begin(GL* l, int need)
    {
        if (need < 0 || list) return;
        list = l;
        before = centred_hold(l, static_cast<UINT>(need));
    }
    ~CentredCall() { if (list) centred_hold(list, before); }
};

// Barriers. Direct3D 12 wants every transition of a depth picture issued under the positions it was drawn with: the one
// that leaves its depth state and each one after it, back into a depth state included. One call can hold depth
// pictures of different kinds (the scene's, a shadow map with its own samples), and a list holds one set of positions:
// such a call is issued in parts, in the game's order, each under its own.
template <typename Native>
void centred_barriers(bool look, Native native, GL* l, UINT count, const D3D12_RESOURCE_BARRIER* barriers)
{
    if (!look || !barriers || !count || !na::game_msaa::Working()) { native(l, count, barriers); return; }
    constexpr UINT kOnStack = 32;
    int stack[kOnStack];
    std::vector<int> heap;
    int* need = stack;
    if (count > kOnStack) { heap.resize(count); need = heap.data(); }
    int first = -1;
    bool mixed = false;
    na_object_id moved = 0;
    bool moved_into_write = false;
    {
        na_object_id ids_stack[kOnStack];
        std::vector<na_object_id> ids_heap;
        na_object_id* ids = ids_stack;
        if (count > kOnStack) { ids_heap.resize(count); ids = ids_heap.data(); }
        for (UINT i = 0; i < count; ++i)
            ids[i] = barriers[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && barriers[i].Transition.pResource ?
                         lookup(barriers[i].Transition.pResource) : na_object_id{0};
        std::shared_lock<RegistryLock> lock(g_m);
        for (UINT i = 0; i < count; ++i) {
            need[i] = ids[i] ? centred_need_locked(ids[i]) : -1;
            if (need[i] < 0) continue;
            if (need[i] > 0 && !(barriers[i].Flags & D3D12_RESOURCE_BARRIER_FLAG_END_ONLY)) {
                moved = ids[i];
                moved_into_write = barriers[i].Transition.StateAfter == D3D12_RESOURCE_STATE_DEPTH_WRITE &&
                                   !(barriers[i].Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY);
            }
            if (first < 0) first = need[i];
            else if (need[i] != first) mixed = true;
        }
    }
    if (first < 0) { native(l, count, barriers); return; }
    const UINT before = centred_hold(l, static_cast<UINT>(first));
    centred_moved(l, moved, moved_into_write);
    if (!mixed) native(l, count, barriers);
    else {
        UINT start = 0;
        int now = first;
        for (UINT i = 0; i < count; ++i) {
            if (need[i] < 0 || need[i] == now) continue;
            native(l, i - start, barriers + start);
            start = i;
            now = need[i];
            centred_hold(l, static_cast<UINT>(now));
        }
        native(l, count - start, barriers + start);
    }
    centred_hold(l, before);
}

void centred_enhanced(ID3D12GraphicsCommandList7* l, UINT count, const D3D12_BARRIER_GROUP* groups, na::nr::states::EnhancedNative native);
extern std::atomic<BeginSceneBlend> g_scene_blend_begin;
extern std::atomic<EndSceneBlend> g_scene_blend_end;
extern std::atomic<bool> g_runs_on;
extern std::atomic<uint64_t> g_run_draws, g_run_binds, g_run_files;

// Draws looked at in full, by why the next one must be too (Ready: it need not).
enum class RunStop : uint32_t { Ready, Outside, Viewport, Reads, Lanes, Count };

extern std::atomic<uint64_t> g_run_full[size_t(RunStop::Count)];

// A draw that could have been written down (Ready before it, nothing set since) and was not, by what stood in the way.
enum class RunMoved : uint32_t { Object, FullScreen, Busy, Selection, Sample, Descriptors, Copies, Resolve, Setup, Lanes, Replay, Count };

extern std::atomic<uint64_t> g_run_moved[size_t(RunMoved::Count)];
bool register_list_slots();
bool register_list4_slots();
void note_list4(ID3D12CommandList* list);
bool guarded_copy(void* dst, const void* src, size_t n);

// ---------------------------------------------------------- C9b: samples
using ExecFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);

extern std::atomic<ExecFn> g_exec_forward;

struct Sample {
    uint64_t token = 0;
    na_sample_request req{};
    uint32_t status = NA_SAMPLE_ARMED, reason = NA_SAMPLE_OK;
    uint64_t armed_at = 0, ready_at = 0;
    na_session_id session = 0;
    na_epoch epoch = 0;
    ID3D12Resource* source = nullptr; // held until the host fence completes (C9B-R2)
    ID3D12Resource* readback = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    uint64_t fence_value = 1;
    bool signaled = false;            // the host fence signal was submitted
    std::vector<uint8_t> data;        // READY: owned host copy (C9B-R5)
    uint32_t row_pitch = 0, x = 0, y = 0, w = 0, h = 0, format = 0, state_before = 0;
    uint64_t bytes = 0;
    na_object_id queue = 0;
    uint64_t ticket = 0;
    bool released = false;            // consumer released; freed once the GPU is done
    bool buffer = false;              // C10: upload-heap buffer range (execution-time constant data)
    uint64_t offset = 0;              // buffer byte offset (x | y << 32)
    bool planar = false;              // packed depth-stencil: plane 0 (depth) copied
    bool order_ambiguous = false;     // another operation began on the queue before the copy was submitted
    bool gpu_objects() const { return readback || alloc || list || fence || source; }
};

extern std::mutex& g_samples_m;
extern std::vector<std::unique_ptr<Sample>>& g_samples;
extern std::atomic<uint32_t> g_armed;
extern std::atomic<uint32_t> g_workers_started;
extern std::atomic<bool> g_worker_paused;
extern std::atomic<bool> g_fail_worker_start;
extern std::atomic<bool> g_fail_sample_signal;
extern void (*g_acquire_probe)();

inline void recount_armed_locked()
{
    uint32_t n = 0;
    for (auto& s : g_samples) n += s->status == NA_SAMPLE_ARMED ? 1u : 0u;
    g_armed.store(n, std::memory_order_release);
}

inline void fail(Sample& s, uint32_t status, uint32_t reason)
{
    s.status = status;
    s.reason = reason;
    s.data.clear();
    s.data.shrink_to_fit();
}

// C9B-REVIEW-2 #3: scope is checked at every operation's linearization point
// (service, poll, read, worker), not only on the maintenance tick. Under
// g_samples_m. Returns whether the entry is still in its session/epoch; an
// out-of-scope live entry is failed on the spot.
inline bool scope_check_locked(Sample& s, na_session_id session, na_epoch epoch)
{
    const bool in_scope = session && session == s.session && epoch == s.epoch;
    if (!in_scope && (s.status == NA_SAMPLE_ARMED || s.status == NA_SAMPLE_READY || s.status == NA_SAMPLE_IN_FLIGHT))
        fail(s, NA_SAMPLE_FAILED, NA_SAMPLE_E_SESSION_ENDED);
    return in_scope;
}

inline bool scope_check_locked(Sample& s)
{
    na_session_id session = 0;
    na_epoch epoch = 0;
    na::observe_internal::CurrentScope(&session, &epoch);
    return scope_check_locked(s, session, epoch);
}

// A submission's evidence, captured from its recordings BEFORE it is forwarded
// (Gate 3 review PR40 #2: a list may be reset as soon as ExecuteCommandLists
// returns, so nothing is reread afterwards). Shared by sampling (Begin/End)
// and the known-state store. Every accumulation is bounded before allocation.
struct SubmissionCapture {
    bool lists = false;    // the submission carried command lists
    bool notes_ok = false; // C9B-R4: every list observed, fully covered, evidence complete
    bool uses_ok = false;  // every referenced resource recorded
    uint32_t reject = 0;   // first reason notes_ok is false: 1 missing recording, 2 partial coverage, 3 partial states
    std::vector<ListState::StateNote> notes;
    std::vector<ListState::Binding> binds;
    std::vector<na_object_id> uses; // sorted, unique
    struct Mark {
        na_object_id id;
        uint64_t seq;
        bool alone; // no other submission held a mark when this one was taken
    };
    std::vector<Mark> marks; // under g_known_m
    uint64_t epoch = 0;
    bool in_store = false, tainted = false, unknown_marked = false, copy_queue = false;
    uint32_t SelfMarks(na_object_id id) const
    {
        uint32_t n = 0;
        for (const auto& m : marks) n += m.id == id;
        return n;
    }
};

void capture_submission(uint32_t count, ID3D12CommandList* const* lists, SubmissionCapture& c, bool sampling);
void known_mark(SubmissionCapture& c, bool copy_queue);
void known_publish(SubmissionCapture& c, na_object_id qid, bool ambiguous);

// Source references acquired before the game's submission is forwarded
// (C9B-REVIEW-2 #2), owned by the submitting thread until ExecuteEnd.
struct PreRef {
    uint64_t token;
    ID3D12Resource* res;
};

inline thread_local std::vector<PreRef> t_prerefs;

inline void drop_prerefs()
{
    for (auto& p : t_prerefs) p.res->Release();
    t_prerefs.clear();
}

void acquire_sample_sources(ID3D12CommandQueue* q, na_object_id qid, D3D12_COMMAND_LIST_TYPE type, const SubmissionCapture& cap);
void service_samples(ID3D12CommandQueue* q, QueueState* qs, na_object_id qid, uint64_t ticket, D3D12_COMMAND_LIST_TYPE type, const SubmissionCapture& cap);
extern std::once_flag g_install_once;
extern bool g_install_ok;
extern std::vector<void*> g_targets;
extern char g_shared_report[256];

// Vtable-ENTRY patching (not function patching): the device and queue
// vtables are static tables in the runtime, shared by every object of the
// implementation. Replacing the entry leaves the runtime's code untouched
// (WARP crashed in an unhooked method after prologue patching of its
// neighbours) and keeps the runtime's internal direct calls unobserved,
// which is exactly the game-facing surface H1 describes.
struct Patched {
    void** entry;
    void* original;
};

extern std::vector<Patched> g_patched;
bool write_entry(void** entry, void* value);
bool patch_entry(void** entry, void* detour, void** orig);
bool hook(void* object, uint32_t slot, void* detour, void** orig, bool required);

template <typename F>
void* fn(F f) { return reinterpret_cast<void*>(f); }

// ---- Live sampler variants: the background worker. A chosen variant that some objects
// lack is built here (root signatures first, then the pipelines on them), outside g_m,
// and published per object; recordings switch to it (g_var_live, latched at Reset) only
// once every object that can have it has it, so a frame never mixes old and new.
struct FillItem {
    const void* key = nullptr;
    na_object_id id = 0;
    std::shared_ptr<const VariantRecipe> recipe;
    std::shared_ptr<Obj::Twins> base;
};

extern std::atomic<BackgroundSubmit> g_bg_submit;
void publish_variant(const FillItem& it, int af, std::shared_ptr<Obj::Twins> built);
void fill_pso_item(const FillItem& it, int level, int af);

inline bool shader_uses(const Obj& pipeline,const na_root_param& param,const na_root_range& range,uint32_t index){
    if(!pipeline.reflection_complete)return true;
    for(const auto& used:pipeline.shader_resources){
        if(param.visibility!=D3D12_SHADER_VISIBILITY_ALL&&used.visibility!=D3D12_SHADER_VISIBILITY_ALL&&param.visibility!=used.visibility)continue;
        if(used.type==range.range_type&&used.space==range.register_space&&index>=used.first&&
            (used.count==UINT_MAX||index-used.first<used.count))return true;}
    return false;
}

extern std::mutex g_live_m;
extern uint64_t g_live_version;
} // namespace producers12
using namespace producers12;

} // namespace na::observe
